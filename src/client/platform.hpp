// OS abstraction used by the instrumentation library (Windows / Linux).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace svkt::detail::os {

uint64_t thread_id() noexcept;     // OS thread id (Windows TID, Linux gettid)
uint32_t process_id() noexcept;
std::string executable_name();     // base name without extension
std::string host_name();
// Linux: /proc/sys/kernel/random/boot_id. Windows: MachineGuid + "-" + boot time seconds
// where boot time = round((realtime_ns - monotonic_ns) / 1e9). Empty if unknown.
std::string clock_domain_id(uint64_t realtime_ns, uint64_t monotonic_ns);
// Copies the OS name of the calling thread into out (UTF-8, NUL-terminated); "" if none.
void current_thread_name(char* out, size_t cap) noexcept;
void set_current_thread_name(const char* name) noexcept;
// Allocates `bytes` of zeroed, committed, page-aligned memory (never freed). nullptr on failure.
void* alloc_pages(size_t bytes) noexcept;
bool lock_pages(void* p, size_t bytes) noexcept;
// fopen with a UTF-8 path.
FILE* fopen_utf8(const char* path, const char* mode) noexcept;
uint64_t random_u64() noexcept;

// Thread-exit notification. install() registers the process-wide callback once; arm() must be
// called on each thread that wants the callback (value must be non-null) and the callback then
// runs on that thread when it exits (Linux: pthread key destructor, Windows: FLS callback).
// Windows: FLS values are per Win32 fiber, so the callback also runs when a fiber holding the
// value is deleted (DeleteFiber), on the deleting thread, which need not be the owner. The
// callback must therefore check that it runs on the owning thread (core: TLS slot match) and
// that thread_exit_hook_is_exit(); otherwise the owner re-arms later (arm() again, on whatever
// fiber it then runs). Limitation: a thread that exits while running another fiber than the one
// holding the value gets no callback.
using ThreadExitFn = void (*)(void* value);
bool install_thread_exit_hook(ThreadExitFn fn) noexcept;
void arm_thread_exit_hook(void* value) noexcept;
// Called by the callback on the owning thread: false if it fired for a deleted fiber while the
// thread keeps running (Windows), true for a real thread exit (always true on POSIX).
bool thread_exit_hook_is_exit() noexcept;

}  // namespace svkt::detail::os
