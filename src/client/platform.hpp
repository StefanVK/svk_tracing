// OS abstraction used by the instrumentation library (Windows / Linux).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#if !defined(_WIN32)
#include <condition_variable>
#include <mutex>
#endif

namespace svkt::detail::os {

uint64_t thread_id() noexcept;  // OS thread id (Windows TID, Linux gettid)
uint32_t process_id() noexcept;
std::string executable_name();  // base name without extension
std::string host_name();
// Static facts about the machine for the SystemInfo message (PROTOCOL 4), with the keys defined
// there (os, arch, cpu, logical_cpus, ram_bytes, page_size); a key that cannot be determined is
// left out. Reads the registry / /proc: call once (init).
std::vector<std::pair<std::string, std::string>> system_info();
// Linux: /proc/sys/kernel/random/boot_id. Windows: MachineGuid + "-" + boot time seconds
// where boot time = round((realtime_ns - monotonic_ns) / 1e9). Empty if unknown.
std::string clock_domain_id(uint64_t realtime_ns, uint64_t monotonic_ns);
// Copies the OS name of the calling thread into out (UTF-8, NUL-terminated); "" if none.
void current_thread_name(char* out, size_t cap) noexcept;
void set_current_thread_name(const char* name) noexcept;
// Allocates `bytes` of zeroed, committed, page-aligned memory (never freed). nullptr on failure.
void* alloc_pages(size_t bytes) noexcept;
void free_pages(void* p, size_t bytes) noexcept;
// Locks the pages in RAM. Windows: raises the process minimum working set by `bytes` (and a
// soft maximum; a hard maximum is respected), restored if locking fails.
bool lock_pages(void* p, size_t bytes) noexcept;
// True if this code runs in a DLL / shared object rather than the main executable.
bool in_shared_module() noexcept;
// Raises the calling thread's scheduling priority a little (best effort; the service thread).
void raise_current_thread_priority() noexcept;
// Windows: true if the (joinable) thread has already terminated, e.g. killed by ExitProcess before
// a DLL's atexit handlers run. Always false on POSIX.
bool thread_terminated(std::thread& t) noexcept;
// fopen with a UTF-8 path.
FILE* fopen_utf8(const char* path, const char* mode) noexcept;
uint64_t random_u64() noexcept;

// Timer of the service thread (DESIGN 1.3: writers never wake it; it polls). Waits with
// sub-millisecond precision and can be interrupted from another thread. Windows: high-resolution
// waitable timer (plain waitable timer before Windows 10 1803) plus an auto-reset stop event;
// std::condition_variable::wait_for() would sleep the 15.6 ms timer granularity there. POSIX:
// condition variable (glibc: CLOCK_MONOTONIC hrtimer). Owned by the library state (Global) and
// closed only with it, never by the thread using it.
class ServiceTimer {
public:
    ServiceTimer() noexcept;
    ~ServiceTimer();
    ServiceTimer(const ServiceTimer&) = delete;
    ServiceTimer& operator=(const ServiceTimer&) = delete;
    // Waits about `us` microseconds. Returns false if interrupted (interrupt() called since the
    // last reset() / interrupted wait, before or during this wait); the interruption is consumed.
    bool wait_us(uint32_t us) noexcept;
    // Sleeps about `us` microseconds; not interruptible (lock polling of the service thread).
    void sleep_us(uint32_t us) noexcept;
    void interrupt() noexcept;
    void reset() noexcept;

private:
#if defined(_WIN32)
    void* timer_ = nullptr;
    void* stop_ = nullptr;
#else
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
#endif
};

// Thread-exit notification. install() registers the process-wide callback once; arm() must be
// called on each thread that wants the callback (value must be non-null) and the callback then
// runs on that thread when it exits (Linux: pthread key destructor, Windows: FLS callback).
// Windows: FLS values are per Win32 fiber, so the callback also runs when a fiber holding the
// value is deleted (DeleteFiber), on the deleting thread, which need not be the owner. The
// callback must therefore check that it runs on the owning thread (core: TLS slot match) and
// that thread_exit_hook_is_exit(); otherwise the owner re-arms later (arm() again, on whatever
// fiber it then runs). A thread that exits while running another fiber than the one holding the
// value (or whose fiber value another thread overwrote) gets the callback from a thread_local
// destructor instead, with the value it armed last; the callback must ignore a second call on a
// thread it already retired.
using ThreadExitFn = void (*)(void* value);
bool install_thread_exit_hook(ThreadExitFn fn) noexcept;
// Unregisters the hook (FlsFree / pthread_key_delete) so the OS never calls into this module for
// it again: required before a DLL / shared object holding the library is unloaded. Not undone.
void remove_thread_exit_hook() noexcept;
void arm_thread_exit_hook(void* value) noexcept;
// Called by the callback on the owning thread: false if it fired for a deleted fiber while the
// thread keeps running (Windows), true for a real thread exit (always true on POSIX).
bool thread_exit_hook_is_exit() noexcept;

}  // namespace svkt::detail::os
