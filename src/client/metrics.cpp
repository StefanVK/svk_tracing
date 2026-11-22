// Process metrics thread (DESIGN 1.11): samples process-wide resource counters of the OS (this
// process only, all its threads) and the CPU and memory use of the whole machine ("sys.machine.*"), and records
// them as "sys.*" counters through the ordinary recording path, like an application thread calling
// SVKT_PLOT. Never on an application thread: the reads are syscalls.
#include "core.hpp"

#include "clock.hpp"
#include "platform.hpp"

#include <svkt/svkt.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2  // GetProcessMemoryInfo = K32GetProcessMemoryInfo in kernel32 (no psapi.lib)
#endif
#include <psapi.h>
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace svkt::detail {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kMiB = 1.0 / (1024.0 * 1024.0);

// Gauge: recorded as raw * scale. Rate: raw is a running total; recorded as its increase per second of
// the window ending at the sample, times scale.
enum class Kind : uint8_t { Gauge, Rate };

// Two locations per metric (one per level), same name: the reader keeps one series per name.
struct Metric {
    SourceLoc detail;
    SourceLoc important;
    Kind kind;
    double scale;
};

#define SVKT_METRIC_(name, kind, scale)                                                  \
    {                                                                                    \
        {name, "svkt-metrics", __FILE__, __LINE__, 0, Level::Detail},                    \
            {name, "svkt-metrics", __FILE__, __LINE__, 0, Level::Important}, kind, scale \
    }

#if defined(_WIN32)

enum : uint32_t {
    kWorkingSet,
    kPrivate,
    kCpu,
    kCpuKernel,
    kMachineCpu,
    kMachineMem,
    kFaults,
    kHandles,
    kIoRead,
    kIoWrite,
    kCount
};

constinit Metric g_metrics[kCount] = {
    SVKT_METRIC_("sys.mem.working_set MiB", Kind::Gauge, kMiB),  // resident (shared pages included)
    SVKT_METRIC_("sys.mem.private MiB", Kind::Gauge, kMiB),      // commit charge (PrivateUsage)
    SVKT_METRIC_("sys.cpu %", Kind::Rate, 100.0),                // user + kernel, 100 = one core
    SVKT_METRIC_("sys.cpu.kernel %", Kind::Rate, 100.0),
    SVKT_METRIC_("sys.machine.cpu %", Kind::Rate, 100.0),         // all processes, non-idle, 100 = one core
    SVKT_METRIC_("sys.machine.mem.used MiB", Kind::Gauge, kMiB),  // physical RAM: total - available
    SVKT_METRIC_("sys.page_faults /s", Kind::Rate, 1.0),          // soft and hard
    SVKT_METRIC_("sys.handles", Kind::Gauge, 1.0),
    SVKT_METRIC_("sys.io.read MiB/s", Kind::Rate, kMiB),  // file, device and network I/O
    SVKT_METRIC_("sys.io.write MiB/s", Kind::Rate, kMiB),
};

class Sampler {
public:
    void read(double (&raw)[kCount]) noexcept {
        std::fill(std::begin(raw), std::end(raw), kNaN);
        const HANDLE h = GetCurrentProcess();
        PROCESS_MEMORY_COUNTERS_EX pm{};
        pm.cb = sizeof pm;
        if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm)) {
            raw[kWorkingSet] = static_cast<double>(pm.WorkingSetSize);
            raw[kPrivate] = static_cast<double>(pm.PrivateUsage);
            raw[kFaults] = static_cast<double>(pm.PageFaultCount);
        }
        // Kernel and user times advance in clock-interrupt steps (15.6 ms by default) per thread: a
        // 100 ms window of one busy thread reads 78..109 %.
        FILETIME created, exited, kernel, user;
        if (GetProcessTimes(h, &created, &exited, &kernel, &user)) {
            const double k = filetime_s(kernel), u = filetime_s(user);
            raw[kCpu] = k + u;
            raw[kCpuKernel] = k;
        }
        // Sums over all logical processors; the kernel time includes the idle time.
        FILETIME idle_t, kernel_t, user_t;
        if (GetSystemTimes(&idle_t, &kernel_t, &user_t)) {
            const double busy = filetime_s(kernel_t) - filetime_s(idle_t) + filetime_s(user_t);
            raw[kMachineCpu] = std::max(busy, 0.0);
        }
        // Available = standby (cache) + free + zeroed pages, as Task Manager's "Available"; used = its "In
        // use" + "Modified".
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof ms;
        if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys >= ms.ullAvailPhys)
            raw[kMachineMem] = static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys);
        DWORD handles = 0;
        if (GetProcessHandleCount(h, &handles)) raw[kHandles] = static_cast<double>(handles);
        IO_COUNTERS io{};
        if (GetProcessIoCounters(h, &io)) {
            raw[kIoRead] = static_cast<double>(io.ReadTransferCount);
            raw[kIoWrite] = static_cast<double>(io.WriteTransferCount);
        }
    }

private:
    static double filetime_s(const FILETIME& f) noexcept {
        return static_cast<double>((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1e-7;
    }
};

#else  // Linux

enum : uint32_t {
    kRss,
    kAnon,
    kCpu,
    kCpuKernel,
    kMachineCpu,
    kMachineMem,
    kFaults,
    kMajorFaults,
    kCtxVoluntary,
    kCtxInvoluntary,
    kThreads,
    kIoRead,
    kIoWrite,
    kCount
};

constinit Metric g_metrics[kCount] = {
    SVKT_METRIC_("sys.mem.rss MiB", Kind::Gauge, kMiB),   // resident (file-backed and shared pages included)
    SVKT_METRIC_("sys.mem.anon MiB", Kind::Gauge, kMiB),  // resident anonymous (heap, stacks): rss - shared
    SVKT_METRIC_("sys.cpu %", Kind::Rate, 100.0),         // user + kernel, 100 = one core
    SVKT_METRIC_("sys.cpu.kernel %", Kind::Rate, 100.0),
    SVKT_METRIC_("sys.machine.cpu %", Kind::Rate, 100.0),         // all processes, non-idle, 100 = one core
    SVKT_METRIC_("sys.machine.mem.used MiB", Kind::Gauge, kMiB),  // physical RAM: MemTotal - MemAvailable
    SVKT_METRIC_("sys.page_faults /s", Kind::Rate, 1.0),          // minor and major
    SVKT_METRIC_("sys.page_faults.major /s", Kind::Rate, 1.0),
    SVKT_METRIC_("sys.ctx_switches.voluntary /s", Kind::Rate, 1.0),    // blocked (wait, I/O, sleep)
    SVKT_METRIC_("sys.ctx_switches.involuntary /s", Kind::Rate, 1.0),  // preempted
    SVKT_METRIC_("sys.threads", Kind::Gauge, 1.0),
    SVKT_METRIC_("sys.io.read MiB/s", Kind::Rate, kMiB),  // read() / write() bytes incl. sockets and pipes
    SVKT_METRIC_("sys.io.write MiB/s", Kind::Rate, kMiB),
};

// /proc files stay open (re-read with pread at offset 0: no open/close per sample). A file that
// cannot be opened (e.g. /proc/self/io under some container policies) leaves its metrics out.
class Sampler {
public:
    Sampler() noexcept
        : statm_(::open("/proc/self/statm", O_RDONLY | O_CLOEXEC)),
          stat_(::open("/proc/self/stat", O_RDONLY | O_CLOEXEC)),
          io_(::open("/proc/self/io", O_RDONLY | O_CLOEXEC)),
          sys_stat_(::open("/proc/stat", O_RDONLY | O_CLOEXEC)),
          meminfo_(::open("/proc/meminfo", O_RDONLY | O_CLOEXEC)) {
        const long ps = ::sysconf(_SC_PAGESIZE);
        page_ = ps > 0 ? static_cast<double>(ps) : 4096.0;
        const long hz = ::sysconf(_SC_CLK_TCK);
        tick_ = hz > 0 ? 1.0 / static_cast<double>(hz) : 0.01;
    }
    ~Sampler() {
        for (int fd : {statm_, stat_, io_, sys_stat_, meminfo_})
            if (fd >= 0) ::close(fd);
    }
    Sampler(const Sampler&) = delete;
    Sampler& operator=(const Sampler&) = delete;

    void read(double (&raw)[kCount]) noexcept {
        std::fill(std::begin(raw), std::end(raw), kNaN);
        struct rusage ru {};
        if (::getrusage(RUSAGE_SELF, &ru) == 0) {
            const double u = tv_s(ru.ru_utime), k = tv_s(ru.ru_stime);
            raw[kCpu] = u + k;
            raw[kCpuKernel] = k;
            raw[kFaults] = static_cast<double>(ru.ru_minflt) + static_cast<double>(ru.ru_majflt);
            raw[kMajorFaults] = static_cast<double>(ru.ru_majflt);
            raw[kCtxVoluntary] = static_cast<double>(ru.ru_nvcsw);
            raw[kCtxInvoluntary] = static_cast<double>(ru.ru_nivcsw);
        }
        char buf[1024];
        // statm: size resident shared text lib data dt (pages)
        if (read_file(statm_, buf, sizeof buf)) {
            char* p = buf;
            (void)std::strtoull(p, &p, 10);
            const unsigned long long resident = std::strtoull(p, &p, 10);
            const unsigned long long shared = std::strtoull(p, &p, 10);
            raw[kRss] = static_cast<double>(resident) * page_;
            raw[kAnon] = static_cast<double>(resident >= shared ? resident - shared : 0) * page_;
        }
        // stat: pid (comm) state ...: num_threads is field 20, the 18th after the ')' closing comm
        // (comm may itself contain ") ").
        if (read_file(stat_, buf, sizeof buf)) {
            if (const char* p = std::strrchr(buf, ')')) {
                ++p;
                int field = 2;
                while (*p && field < 19) {
                    while (*p == ' ') ++p;
                    while (*p && *p != ' ') ++p;
                    ++field;
                }
                char* end = nullptr;
                const unsigned long long n = std::strtoull(p, &end, 10);
                if (end != p && n > 0) raw[kThreads] = static_cast<double>(n);
            }
        }
        if (read_file(io_, buf, sizeof buf)) {
            raw[kIoRead] = io_field(buf, "rchar:");
            raw[kIoWrite] = io_field(buf, "wchar:");
        }
        // /proc/stat, first line (all CPUs, in clock ticks): "cpu user nice system idle iowait irq
        // softirq steal guest guest_nice". Busy = user + nice + system + irq + softirq (guest time is
        // already in user / nice); idle, iowait and steal (another VM ran) are not.
        if (read_file(sys_stat_, buf, sizeof buf) && std::strncmp(buf, "cpu ", 4) == 0) {
            char* p = buf + 4;
            unsigned long long v[7] = {};
            int n = 0;
            for (; n < 7; ++n) {
                char* end = nullptr;
                v[n] = std::strtoull(p, &end, 10);
                if (end == p) break;
                p = end;
            }
            if (n == 7) raw[kMachineCpu] = static_cast<double>(v[0] + v[1] + v[2] + v[5] + v[6]) * tick_;
        }
        // /proc/meminfo, first lines (kB): "MemTotal: ... MemFree: ... MemAvailable: ...". MemAvailable is
        // the kernel's estimate of what can be allocated without swapping (free plus reclaimable page cache
        // and slab), as `free` shows it; kernels before 3.14 lack it and leave the metric out.
        if (read_file(meminfo_, buf, sizeof buf)) {
            const double total = io_field(buf, "MemTotal:"), avail = io_field(buf, "MemAvailable:");
            if (total >= avail) raw[kMachineMem] = (total - avail) * 1024.0;
        }
    }

private:
    static double tv_s(const struct timeval& t) noexcept {
        return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) * 1e-6;
    }
    // NUL-terminated contents (truncated to cap - 1 bytes).
    static bool read_file(int fd, char* buf, size_t cap) noexcept {
        if (fd < 0) return false;
        const ssize_t n = ::pread(fd, buf, cap - 1, 0);
        if (n <= 0) return false;
        buf[n] = '\0';
        return true;
    }
    static double io_field(const char* buf, const char* key) noexcept {
        const char* p = std::strstr(buf, key);
        if (!p) return kNaN;
        p += std::strlen(key);
        char* end = nullptr;
        const unsigned long long v = std::strtoull(p, &end, 10);
        return end != p ? static_cast<double>(v) : kNaN;
    }

    int statm_, stat_, io_, sys_stat_, meminfo_;
    double page_ = 4096.0;
    double tick_ = 0.01;
};

#endif

#undef SVKT_METRIC_

void record(Metric& m, bool important, double value) noexcept {
    if (std::isfinite(value)) counter(important ? m.important : m.detail, value, {});
}

// NaN (not recorded) when a total went backwards (a 32-bit count that wrapped).
double rate(double from, double to, double seconds, double scale) noexcept {
    return to >= from ? (to - from) / seconds * scale : kNaN;
}

}  // namespace

// One sample every metrics_interval_ms on a fixed schedule (a late wake-up does not shift the
// following ones; a whole missed period is skipped). A sample is "important" when at least
// metrics_important_ms (less half an interval, so timer jitter never skips one) passed since the
// previous important one. Gauges are recorded once per sample, at Important or Detail. A rate is
// recorded at Detail over the interval; an important sample additionally records the rate averaged
// since the previous important sample at Important, first: at the same time the Detail value comes
// last, so the viewer's step plot follows the interval rates while tier 0 holds them, and the
// averages once only the long-term tier does. A rate whose two windows coincide is recorded once.
void metrics_main(Global* g) {
    os::set_current_thread_name("svkt-metrics");
    svkt::register_thread("svkt-metrics");
    Sampler sampler;
    const uint64_t period = static_cast<uint64_t>(g->cfg.metrics_interval_ms) * 1000000ull;
    const uint64_t imp_period = static_cast<uint64_t>(g->cfg.metrics_important_ms) * 1000000ull;
    const uint64_t imp_due = imp_period > period / 2 ? imp_period - period / 2 : 0;
    double prev[kCount], imp_prev[kCount], cur[kCount];
    uint64_t t_prev = clk::monotonic_ns();
    sampler.read(prev);
    for (uint32_t i = 0; i < kCount; ++i)
        if (g_metrics[i].kind == Kind::Gauge) record(g_metrics[i], imp_period != 0, prev[i] * g_metrics[i].scale);
    std::copy(std::begin(prev), std::end(prev), std::begin(imp_prev));
    uint64_t t_imp = t_prev;
    uint64_t next = t_prev + period;
    for (;;) {
        const uint64_t now = clk::monotonic_ns();
        const uint64_t wait_ns = next > now ? next - now : 0;
        if (!lib_thread_wait(g->metrics, static_cast<uint32_t>(std::max<uint64_t>(wait_ns / 1000, 1)))) return;
        const uint64_t t = clk::monotonic_ns();
        if (t < next) continue;  // woken early (an interrupt that was not a stop)
        next += period;
        if (next <= t) next = t + period;
        sampler.read(cur);
        const bool imp = imp_period != 0 && t - t_imp >= imp_due;
        const bool imp_window_differs = t_imp != t_prev;
        const double dt = static_cast<double>(t - t_prev) * 1e-9;
        const double dt_imp = static_cast<double>(t - t_imp) * 1e-9;
        for (uint32_t i = 0; i < kCount; ++i) {
            Metric& m = g_metrics[i];
            if (m.kind == Kind::Gauge) {
                record(m, imp, cur[i] * m.scale);
                continue;
            }
            if (imp && imp_window_differs) record(m, true, rate(imp_prev[i], cur[i], dt_imp, m.scale));
            record(m, imp && !imp_window_differs, rate(prev[i], cur[i], dt, m.scale));
        }
        std::copy(std::begin(cur), std::end(cur), std::begin(prev));
        t_prev = t;
        if (imp) {
            std::copy(std::begin(cur), std::end(cur), std::begin(imp_prev));
            t_imp = t;
        }
    }
}

}  // namespace svkt::detail
