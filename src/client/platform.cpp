#include "platform.hpp"

#include <chrono>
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
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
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
    struct NameInfo {  // THREAD_NAME_INFORMATION { UNICODE_STRING ThreadName; }, then the string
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

bool lock_pages(void* p, size_t bytes) noexcept {
    SIZE_T mn = 0, mx = 0;
    HANDLE proc = GetCurrentProcess();
    if (GetProcessWorkingSetSize(proc, &mn, &mx)) {
        SetProcessWorkingSetSize(proc, mn + bytes + (1u << 20), mx + bytes + (1u << 20));
    }
    return VirtualLock(p, bytes) != 0;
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
ThreadExitFn g_exit_fn = nullptr;
DWORD g_fls = FLS_OUT_OF_INDEXES;
// Win32 fiber whose FLS holds this thread's value (nullptr: armed while not running as a fiber).
// FLS values are per fiber, this variable is per thread.
constinit thread_local void* t_armed_fiber = nullptr;
void* current_fiber() noexcept { return IsThreadAFiber() ? GetCurrentFiber() : nullptr; }
VOID NTAPI fls_callback(PVOID v) {
    if (v && g_exit_fn) g_exit_fn(v);
}
}  // namespace

bool install_thread_exit_hook(ThreadExitFn fn) noexcept {
    if (g_fls != FLS_OUT_OF_INDEXES) return true;
    g_exit_fn = fn;
    g_fls = FlsAlloc(&fls_callback);
    return g_fls != FLS_OUT_OF_INDEXES;
}

void arm_thread_exit_hook(void* value) noexcept {
    if (g_fls == FLS_OUT_OF_INDEXES) return;
    if (FlsSetValue(g_fls, value)) t_armed_fiber = current_fiber();
}

bool thread_exit_hook_is_exit() noexcept {
    // At thread exit the callback runs for the fiber that is running, which is the one holding
    // the value. Another running fiber means the holder was deleted (DeleteFiber) while this
    // thread continues. (Armed as a plain thread and later converted: indistinguishable, treated
    // as an exit.)
    return t_armed_fiber == nullptr || current_fiber() == t_armed_fiber;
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

bool lock_pages(void* p, size_t bytes) noexcept { return ::mlock(p, bytes) == 0; }

FILE* fopen_utf8(const char* path, const char* mode) noexcept { return std::fopen(path, mode); }

namespace {
ThreadExitFn g_exit_fn = nullptr;
pthread_key_t g_key;
bool g_key_ok = false;
void key_destructor(void* v) {
    if (v && g_exit_fn) g_exit_fn(v);
}
}  // namespace

bool install_thread_exit_hook(ThreadExitFn fn) noexcept {
    if (g_key_ok) return true;
    g_exit_fn = fn;
    g_key_ok = pthread_key_create(&g_key, &key_destructor) == 0;
    return g_key_ok;
}

void arm_thread_exit_hook(void* value) noexcept {
    if (g_key_ok) pthread_setspecific(g_key, value);
}

bool thread_exit_hook_is_exit() noexcept { return true; }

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
