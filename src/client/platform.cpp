#include "platform.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <link.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <cerrno>
#include <climits>
#endif

namespace svkt::detail::os {

#if defined(_WIN32)

namespace {
std::string wide_to_utf8(const wchar_t* w, int wlen) {
    if (!w || wlen == 0) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, wlen, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, wlen, s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring utf8_to_wide(const char* s) {
    if (!s) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    if (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}
}  // namespace

uint64_t thread_id() noexcept { return GetCurrentThreadId(); }
uint32_t process_id() noexcept { return GetCurrentProcessId(); }

std::string executable_name() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0) return "process";
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos) p = p.substr(slash + 1);
    size_t dot = p.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) p = p.substr(0, dot);
    return wide_to_utf8(p.data(), static_cast<int>(p.size()));
}

std::string host_name() {
    wchar_t buf[256];
    DWORD n = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
    if (GetComputerNameExW(ComputerNameDnsHostname, buf, &n) && n > 0) return wide_to_utf8(buf, static_cast<int>(n));
    n = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
    if (GetComputerNameW(buf, &n) && n > 0) return wide_to_utf8(buf, static_cast<int>(n));
    return "localhost";
}

std::vector<std::pair<std::string, std::string>> system_info() {
    std::vector<std::pair<std::string, std::string>> out;
    // RtlGetVersion: GetVersionEx reports the version the executable's manifest declares, not the real one.
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const auto rtl_get_version = reinterpret_cast<RtlGetVersionFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")));
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof vi;
    if (rtl_get_version && rtl_get_version(&vi) == 0) {
        char buf[96];
        const unsigned long mj = vi.dwMajorVersion, mn = vi.dwMinorVersion, build = vi.dwBuildNumber;
        if (mj == 10) {
            // Windows 11 kept major version 10; its builds start at 22000.
            std::snprintf(buf, sizeof buf, "Windows %s (%lu.%lu.%lu)", build >= 22000 ? "11" : "10", mj, mn, build);
        } else {
            std::snprintf(buf, sizeof buf, "Windows %lu.%lu (%lu.%lu.%lu)", mj, mn, mj, mn, build);
        }
        out.emplace_back("os", buf);
    }
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_AMD64: out.emplace_back("arch", "x86_64"); break;
        case PROCESSOR_ARCHITECTURE_ARM64: out.emplace_back("arch", "aarch64"); break;
        case PROCESSOR_ARCHITECTURE_INTEL: out.emplace_back("arch", "x86"); break;
        default: break;
    }
    wchar_t cpu[128];
    DWORD bytes = sizeof(cpu);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString",
                     RRF_RT_REG_SZ, nullptr, cpu, &bytes) == ERROR_SUCCESS) {
        std::string s = wide_to_utf8(cpu, static_cast<int>(wcsnlen(cpu, sizeof(cpu) / sizeof(cpu[0]))));
        const size_t b = s.find_first_not_of(" \t"), e = s.find_last_not_of(" \t");
        if (b != std::string::npos) out.emplace_back("cpu", s.substr(b, e - b + 1));
    }
    const DWORD cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (cpus > 0) out.emplace_back("logical_cpus", std::to_string(cpus));
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0)
        out.emplace_back("ram_bytes", std::to_string(ms.ullTotalPhys));
    if (si.dwPageSize > 0) out.emplace_back("page_size", std::to_string(si.dwPageSize));
    return out;
}

std::string clock_domain_id(uint64_t realtime_ns, uint64_t monotonic_ns) {
    wchar_t guid[128];
    DWORD bytes = sizeof(guid);
    LSTATUS st = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid",
                              RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, guid, &bytes);
    if (st != ERROR_SUCCESS) return {};
    size_t wlen = wcsnlen(guid, sizeof(guid) / sizeof(guid[0]));
    std::string g = wide_to_utf8(guid, static_cast<int>(wlen));
    if (g.empty()) return {};
    int64_t boot_ns = static_cast<int64_t>(realtime_ns) - static_cast<int64_t>(monotonic_ns);
    // round to the nearest second (boot_ns is positive for any sane clock)
    int64_t boot_s = (boot_ns + 500000000) / 1000000000;
    char tail[32];
    std::snprintf(tail, sizeof tail, "-%lld", static_cast<long long>(boot_s));
    return g + tail;
}

namespace {
// UTF-16 -> UTF-8 into out (NUL-terminated, truncated at a code-point boundary to cap - 1 bytes),
// without heap allocation.
void wide_to_utf8_buf(const wchar_t* w, int wlen, char* out, size_t cap) noexcept {
    out[0] = '\0';
    if (!w || wlen <= 0) return;
    if (wlen > 256) wlen = 256;
    char tmp[256 * 3 + 1];
    int n = WideCharToMultiByte(CP_UTF8, 0, w, wlen, tmp, static_cast<int>(sizeof tmp - 1), nullptr, nullptr);
    if (n <= 0) return;
    size_t len = static_cast<size_t>(n);
    if (len > cap - 1) {
        len = cap - 1;
        while (len > 0 && (static_cast<unsigned char>(tmp[len]) & 0xC0) == 0x80) --len;  // tmp[len]: first byte cut off
    }
    std::memcpy(out, tmp, len);
    out[len] = '\0';
}
}  // namespace

void current_thread_name(char* out, size_t cap) noexcept {
    if (!out || cap == 0) return;
    out[0] = '\0';
    // Called when a thread attaches (its first event, on the application thread): read the
    // description with NtQueryInformationThread(ThreadNameInformation) into a stack buffer, which
    // is what GetThreadDescription does internally minus its heap allocation (LocalAlloc).
    // Windows 10 1607+; resolved dynamically so older systems still load the binary.
    using NtQit = LONG(WINAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const NtQit nt = reinterpret_cast<NtQit>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
    struct NameInfo {   // THREAD_NAME_INFORMATION { UNICODE_STRING ThreadName; }, then the string
        USHORT length;  // bytes
        USHORT max_length;
        PWSTR buffer;
    };
    constexpr ULONG kThreadNameInformation = 38;
    alignas(8) unsigned char buf[sizeof(NameInfo) + 128 * sizeof(wchar_t)];
    ULONG ret = 0;
    if (nt && nt(GetCurrentThread(), kThreadNameInformation, buf, sizeof buf, &ret) >= 0) {
        NameInfo ni;
        std::memcpy(&ni, buf, sizeof ni);
        wide_to_utf8_buf(ni.buffer, ni.length / static_cast<int>(sizeof(wchar_t)), out, cap);
        return;
    }
    // Description longer than the buffer (rare), or NtQueryInformationThread unavailable:
    // GetThreadDescription (allocates; absent where the information class is unsupported).
    using Fn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static const Fn fn = reinterpret_cast<Fn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
    if (!fn) return;
    PWSTR desc = nullptr;
    if (SUCCEEDED(fn(GetCurrentThread(), &desc)) && desc) {
        wide_to_utf8_buf(desc, static_cast<int>(wcsnlen(desc, 256)), out, cap);
        LocalFree(desc);
    }
}

void set_current_thread_name(const char* name) noexcept {
    using Fn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static Fn fn = reinterpret_cast<Fn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription")));
    if (!fn || !name) return;
    wchar_t w[64];
    int n = MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 63);
    if (n <= 0) return;
    w[63] = 0;
    fn(GetCurrentThread(), w);
}

void* alloc_pages(size_t bytes) noexcept {
    return VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
}

void free_pages(void* p, size_t) noexcept {
    if (p) VirtualFree(p, 0, MEM_RELEASE);
}

bool lock_pages(void* p, size_t bytes) noexcept {
    // VirtualLock needs the pages to fit in the minimum working set: raise the minimum by the
    // pool size, and the maximum only if it is a soft limit (default). A hard maximum
    // (QUOTA_LIMITS_HARDWS_MAX_ENABLE, set by the application or an administrator) is left as it
    // is; locking then fails if the pool does not fit. On failure the previous sizes and flags are
    // restored.
    SIZE_T mn = 0, mx = 0;
    DWORD flags = 0;
    HANDLE proc = GetCurrentProcess();
    if (!GetProcessWorkingSetSizeEx(proc, &mn, &mx, &flags)) return false;
    const SIZE_T extra = static_cast<SIZE_T>(bytes) + (1u << 20);
    const bool hard_max = (flags & QUOTA_LIMITS_HARDWS_MAX_ENABLE) != 0;
    SIZE_T new_mn = mn + extra;
    SIZE_T new_mx = hard_max ? mx : mx + extra;
    if (new_mn > new_mx) return false;  // the pool cannot fit under the hard maximum
    // flags 0: keep the current minimum/maximum enable state
    if (!SetProcessWorkingSetSizeEx(proc, new_mn, new_mx, 0)) return false;
    if (VirtualLock(p, bytes)) return true;
    SetProcessWorkingSetSizeEx(proc, mn, mx, 0);
    return false;
}

FILE* fopen_utf8(const char* path, const char* mode) noexcept {
    try {
        std::wstring wp = utf8_to_wide(path);
        std::wstring wm = utf8_to_wide(mode);
        FILE* f = nullptr;
        if (_wfopen_s(&f, wp.c_str(), wm.c_str()) != 0) return nullptr;
        return f;
    } catch (...) {
        return nullptr;
    }
}

namespace {
std::atomic<ThreadExitFn> g_exit_fn{nullptr};
std::atomic<DWORD> g_fls{FLS_OUT_OF_INDEXES};
// Win32 fiber whose FLS holds this thread's value (nullptr: armed while not running as a fiber).
// FLS values are per fiber, this variable is per thread.
constinit thread_local void* t_armed_fiber = nullptr;
// Backstop for the FLS hook. FLS values belong to a fiber, so the FLS callback misses a thread that
// exits while running another fiber than the one holding its value (a job system: first event in
// a job fiber, exit on the scheduler fiber or after ConvertFiberToThread), and a fiber that
// migrates to another thread may have its value overwritten there. A thread_local destructor runs
// at every thread exit whatever fiber is running (DLL_THREAD_DETACH / the exe's TLS callback), and
// never for DeleteFiber. It calls the hook with the value armed last on this thread; the core
// ignores the call if the FLS callback already retired the thread.
constinit thread_local void* t_armed_value = nullptr;
constinit thread_local bool t_in_exit_guard = false;
struct ExitGuard {
    bool armed = false;
    ~ExitGuard() {
        void* v = t_armed_value;
        t_armed_value = nullptr;
        if (!armed || !v) return;
        // nullptr once the hook was removed (module unload): never call into a freed tracer
        ThreadExitFn fn = g_exit_fn.load(std::memory_order_acquire);
        if (!fn) return;
        t_in_exit_guard = true;
        fn(v);
        t_in_exit_guard = false;
    }
};
// Its destructor is registered on first use (arm_thread_exit_hook, a slow path), not by the
// hot-path TLS accesses of the core.
thread_local ExitGuard t_exit_guard;
void* current_fiber() noexcept { return IsThreadAFiber() ? GetCurrentFiber() : nullptr; }
VOID NTAPI fls_callback(PVOID v) {
    ThreadExitFn fn = g_exit_fn.load(std::memory_order_acquire);
    if (v && fn) fn(v);
}
}  // namespace

bool install_thread_exit_hook(ThreadExitFn fn) noexcept {
    if (g_fls.load(std::memory_order_acquire) != FLS_OUT_OF_INDEXES) return true;
    g_exit_fn.store(fn, std::memory_order_release);
    const DWORD idx = FlsAlloc(&fls_callback);
    g_fls.store(idx, std::memory_order_release);
    return idx != FLS_OUT_OF_INDEXES;
}

void remove_thread_exit_hook() noexcept {
    const DWORD idx = g_fls.exchange(FLS_OUT_OF_INDEXES, std::memory_order_acq_rel);
    if (idx == FLS_OUT_OF_INDEXES) return;
    // FlsFree runs the callback for every fiber that still holds a value, on this thread (the core
    // treats all but this thread's own slot as "hook lost"); afterwards the OS never calls into
    // this module again for the index.
    FlsFree(idx);
    g_exit_fn.store(nullptr, std::memory_order_release);
}

void arm_thread_exit_hook(void* value) noexcept {
    const DWORD idx = g_fls.load(std::memory_order_acquire);
    if (idx == FLS_OUT_OF_INDEXES) return;
    if (FlsSetValue(idx, value)) t_armed_fiber = current_fiber();
    t_armed_value = value;
    t_exit_guard.armed = true;
}

bool in_shared_module() noexcept {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&fls_callback), &self))
        return false;
    return self != GetModuleHandleW(nullptr);
}

void raise_current_thread_priority() noexcept { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); }

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
ServiceTimer::ServiceTimer() noexcept {
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);  // before Windows 10 1803
    stop_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);                                 // auto-reset
}
ServiceTimer::~ServiceTimer() {
    if (timer_) CloseHandle(static_cast<HANDLE>(timer_));
    if (stop_) CloseHandle(static_cast<HANDLE>(stop_));
}
bool ServiceTimer::wait_us(uint32_t us) noexcept {
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>(us) * 10;  // relative, 100 ns units
    if (timer_ && stop_ && SetWaitableTimer(static_cast<HANDLE>(timer_), &due, 0, nullptr, nullptr, FALSE)) {
        HANDLE hs[2] = {static_cast<HANDLE>(stop_), static_cast<HANDLE>(timer_)};
        return WaitForMultipleObjects(2, hs, FALSE, INFINITE) != WAIT_OBJECT_0;
    }
    if (stop_) return WaitForSingleObject(static_cast<HANDLE>(stop_), (us + 999) / 1000) != WAIT_OBJECT_0;
    Sleep((us + 999) / 1000);
    return true;
}
void ServiceTimer::sleep_us(uint32_t us) noexcept {
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>(us) * 10;
    if (timer_ && SetWaitableTimer(static_cast<HANDLE>(timer_), &due, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(static_cast<HANDLE>(timer_), INFINITE);
    else Sleep((us + 999) / 1000);
}
void ServiceTimer::interrupt() noexcept {
    if (stop_) SetEvent(static_cast<HANDLE>(stop_));
}
void ServiceTimer::reset() noexcept {
    if (stop_) ResetEvent(static_cast<HANDLE>(stop_));
}

bool thread_terminated(std::thread& t) noexcept {
    return t.joinable() && WaitForSingleObject(static_cast<HANDLE>(t.native_handle()), 0) == WAIT_OBJECT_0;
}

bool thread_exit_hook_is_exit() noexcept {
    // At thread exit the callback runs for the fiber that is running, which is the one holding
    // the value. Another running fiber means the holder was deleted (DeleteFiber) while this
    // thread continues. (Armed as a plain thread and later converted: indistinguishable, treated
    // as an exit.) The thread_local backstop only runs at a real thread exit.
    return t_in_exit_guard || t_armed_fiber == nullptr || current_fiber() == t_armed_fiber;
}

#else  // Linux / POSIX

uint64_t thread_id() noexcept { return static_cast<uint64_t>(::syscall(SYS_gettid)); }
uint32_t process_id() noexcept { return static_cast<uint32_t>(::getpid()); }

std::string executable_name() {
    char buf[PATH_MAX];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        const char* base = std::strrchr(buf, '/');
        return base ? std::string(base + 1) : std::string(buf);
    }
    FILE* f = std::fopen("/proc/self/comm", "r");
    if (f) {
        char c[64] = {};
        if (std::fgets(c, sizeof c, f)) {
            std::fclose(f);
            std::string s(c);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            return s;
        }
        std::fclose(f);
    }
    return "process";
}

std::string host_name() {
    char buf[256] = {};
    if (::gethostname(buf, sizeof(buf) - 1) == 0 && buf[0]) return buf;
    return "localhost";
}

namespace {
// The value of the first line "key<sep>value" of a text file (sep: '=' or ':' with optional blanks), trimmed,
// with one matching pair of surrounding quotes (" or ', as os-release allows) removed. Empty if absent;
// *exists (if given) tells whether the file could be opened.
std::string text_file_value(const char* path, const char* key, char sep, bool* exists = nullptr) {
    FILE* f = std::fopen(path, "r");
    if (exists) *exists = f != nullptr;
    if (!f) return {};
    char line[512];
    std::string v;
    const size_t klen = std::strlen(key);
    while (std::fgets(line, sizeof line, f)) {
        if (std::strncmp(line, key, klen) != 0) continue;
        const char* p = line + klen;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p != sep) continue;  // a longer key with the same prefix
        ++p;
        v = p;
        break;
    }
    std::fclose(f);
    const size_t b = v.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    v = v.substr(b, v.find_last_not_of(" \t\r\n") - b + 1);
    if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) {
        v = v.substr(1, v.size() - 2);
        const size_t qb = v.find_first_not_of(" \t");
        v = qb == std::string::npos ? std::string() : v.substr(qb, v.find_last_not_of(" \t") - qb + 1);
    }
    return v;
}
}  // namespace

std::vector<std::pair<std::string, std::string>> system_info() {
    std::vector<std::pair<std::string, std::string>> out;
    struct utsname u{};
    const bool have_uname = ::uname(&u) == 0;
    // os-release(5): /etc/os-release, else /usr/lib/os-release.
    bool etc_exists = false;
    std::string os = text_file_value("/etc/os-release", "PRETTY_NAME", '=', &etc_exists);
    if (!etc_exists) os = text_file_value("/usr/lib/os-release", "PRETTY_NAME", '=');
    if (have_uname) os = os.empty() ? std::string("Linux ") + u.release : os + " (Linux " + u.release + ")";
    if (!os.empty()) out.emplace_back("os", os);
    if (have_uname && u.machine[0]) out.emplace_back("arch", u.machine);
    std::string cpu = text_file_value("/proc/cpuinfo", "model name", ':');
    if (!cpu.empty()) out.emplace_back("cpu", cpu);
    const long cpus = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus > 0) out.emplace_back("logical_cpus", std::to_string(cpus));
    const std::string mem_kb = text_file_value("/proc/meminfo", "MemTotal", ':');  // "16318480 kB"
    const unsigned long long kb = std::strtoull(mem_kb.c_str(), nullptr, 10);
    if (kb > 0) out.emplace_back("ram_bytes", std::to_string(kb * 1024));
    const long page = ::sysconf(_SC_PAGESIZE);
    if (page > 0) out.emplace_back("page_size", std::to_string(page));
    return out;
}

std::string clock_domain_id(uint64_t, uint64_t) {
    FILE* f = std::fopen("/proc/sys/kernel/random/boot_id", "r");
    if (!f) return {};
    char buf[128] = {};
    std::string s;
    if (std::fgets(buf, sizeof buf, f)) s = buf;
    std::fclose(f);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

void current_thread_name(char* out, size_t cap) noexcept {
    if (!out || cap == 0) return;
    out[0] = '\0';
    char buf[64] = {};
    if (pthread_getname_np(pthread_self(), buf, sizeof buf) == 0) {
        std::strncpy(out, buf, cap - 1);
        out[cap - 1] = '\0';
    }
}

void set_current_thread_name(const char* name) noexcept {
    if (!name) return;
    char buf[16];
    std::strncpy(buf, name, 15);
    buf[15] = '\0';
    pthread_setname_np(pthread_self(), buf);
}

void* alloc_pages(size_t bytes) noexcept {
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

void free_pages(void* p, size_t bytes) noexcept {
    if (p) ::munmap(p, bytes);
}

bool lock_pages(void* p, size_t bytes) noexcept { return ::mlock(p, bytes) == 0; }

FILE* fopen_utf8(const char* path, const char* mode) noexcept { return std::fopen(path, mode); }

namespace {
std::atomic<ThreadExitFn> g_exit_fn{nullptr};
pthread_key_t g_key;
std::atomic<bool> g_key_ok{false};
void key_destructor(void* v) {
    ThreadExitFn fn = g_exit_fn.load(std::memory_order_acquire);
    if (v && fn) fn(v);
}
int phdr_find(struct dl_phdr_info* info, size_t, void* data) {
    // the first object reported is the main program
    const uintptr_t a = *static_cast<uintptr_t*>(data);
    bool in_main = false;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) & ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) continue;
        const uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
        if (a >= lo && a < lo + ph.p_memsz) in_main = true;
    }
    *static_cast<uintptr_t*>(data) = in_main ? 1 : 2;
    return 1;  // stop after the main program
}
}  // namespace

bool install_thread_exit_hook(ThreadExitFn fn) noexcept {
    if (g_key_ok.load(std::memory_order_acquire)) return true;
    g_exit_fn.store(fn, std::memory_order_release);
    const bool ok = pthread_key_create(&g_key, &key_destructor) == 0;
    g_key_ok.store(ok, std::memory_order_release);
    return ok;
}

void remove_thread_exit_hook() noexcept {
    // pthread_key_delete runs no destructors; afterwards exiting threads never call into this
    // module (a dlclose()d shared object) for the key.
    if (!g_key_ok.exchange(false, std::memory_order_acq_rel)) return;
    pthread_key_delete(g_key);
    g_exit_fn.store(nullptr, std::memory_order_release);
}

void arm_thread_exit_hook(void* value) noexcept {
    if (g_key_ok.load(std::memory_order_acquire)) pthread_setspecific(g_key, value);
}

bool thread_terminated(std::thread&) noexcept { return false; }

bool in_shared_module() noexcept {
    uintptr_t a = reinterpret_cast<uintptr_t>(&key_destructor);
    dl_iterate_phdr(&phdr_find, &a);
    return a == 2;
}

void raise_current_thread_priority() noexcept {
    // Best effort (needs CAP_SYS_NICE; otherwise a no-op): a slightly better nice value.
    errno = 0;
    const int cur = ::getpriority(PRIO_PROCESS, static_cast<id_t>(thread_id()));
    if (errno == 0 && cur > -5) (void)::setpriority(PRIO_PROCESS, static_cast<id_t>(thread_id()), -5);
}

bool thread_exit_hook_is_exit() noexcept { return true; }

ServiceTimer::ServiceTimer() noexcept = default;
ServiceTimer::~ServiceTimer() = default;
bool ServiceTimer::wait_us(uint32_t us) noexcept {
    std::unique_lock<std::mutex> lk(mu_);
    const bool stopped = cv_.wait_for(lk, std::chrono::microseconds(us), [this] { return stop_; });
    stop_ = false;  // consumed (auto-reset, like the Windows event)
    return !stopped;
}
void ServiceTimer::sleep_us(uint32_t us) noexcept { std::this_thread::sleep_for(std::chrono::microseconds(us)); }
void ServiceTimer::interrupt() noexcept {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
}
void ServiceTimer::reset() noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    stop_ = false;
}

#endif

uint64_t random_u64() noexcept {
    uint64_t x = 0;
    try {
        std::random_device rd;
        x = (static_cast<uint64_t>(rd()) << 32) ^ rd();
    } catch (...) {
    }
    x ^= static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count());
    x ^= static_cast<uint64_t>(process_id()) << 17;
    int local = 0;
    x ^= reinterpret_cast<uintptr_t>(&local);
    // splitmix finalizer
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

}  // namespace svkt::detail::os
