#pragma once

#include "svkt_test_decoder.hpp"

#include <svkt/svkt.hpp>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>

namespace svkt_test {

// Integer value of an environment variable, 0 when unset or not a number.
inline long env_long(const char* name) {
    long v = 0;
#if defined(_MSC_VER)
    char* e = nullptr;
    size_t len = 0;
    if (_dupenv_s(&e, &len, name) == 0 && e) {
        v = std::strtol(e, nullptr, 10);
        std::free(e);
    }
#else
    if (const char* e = std::getenv(name)) v = std::strtol(e, nullptr, 10);
#endif
    return v;
}

// SVKT_STRESS_SECONDS overrides the duration of the time-bounded stress loops (long or sanitizer runs).
inline uint64_t stress_seconds(uint64_t dflt) {
    const long v = env_long("SVKT_STRESS_SECONDS");
    return v > 0 ? static_cast<uint64_t>(v) : dflt;
}

// Wall-clock performance gates (latency / duty-cycle / promptness thresholds) are enforced only with
// SVKT_PERF_GATES=1, which the serial `<test>_perf` ctest entries (label perf) set, and never under
// sanitizers. Elsewhere (parallel ctest, loaded machines) a missed gate is reported, not failed.
// Test cases holding gates carry `* doctest::test_suite("perf")` so those entries can select them.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
inline constexpr bool kSanitized = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
inline constexpr bool kSanitized = true;
#else
inline constexpr bool kSanitized = false;
#endif
#else
inline constexpr bool kSanitized = false;
#endif

inline bool perf_gates() {
    static const bool on = !kSanitized && env_long("SVKT_PERF_GATES") != 0;
    return on;
}

// An instant at a SourceLoc chosen at run time (a table of test locations), with key / value args: the
// path of SVKT_INSTANT("name").args(k, v, ...) (Severity Info), which needs the location at the call site.
template <class... KV>
inline void instant_args(const svkt::SourceLoc& loc, KV&&... kv) noexcept {
    using Chain = svkt::detail::Builder<svkt::detail::chain::Root>;
    svkt::detail::InstantHead{&loc, 0}->*Chain{}.args(std::forward<KV>(kv)...);
}

}  // namespace svkt_test

#define SVKT_PERF_CHECK(...)                                                          \
    do {                                                                              \
        if (::svkt_test::perf_gates()) {                                              \
            CHECK(__VA_ARGS__);                                                       \
        } else if (!(__VA_ARGS__)) {                                                  \
            MESSAGE("perf gate not enforced (SVKT_PERF_GATES unset): " #__VA_ARGS__); \
        }                                                                             \
    } while (0)

namespace svkt_test {

inline std::string temp_path(const std::string& name) {
    namespace fs = std::filesystem;
    static const fs::path dir = [] {
        fs::path d =
            fs::temp_directory_path() / ("svkt_client_tests_" + std::to_string(svkt::instance_id() & 0xFFFFFF));
        fs::create_directories(d);
        return d;
    }();
    return (dir / name).string();
}

// Config for tests: no networking, no discovery, no process metrics (their thread and samples would
// change the thread and event counts the tests check; test_metrics.cpp covers them).
inline svkt::Config test_config() {
    svkt::Config c;
    c.enable_server = false;
    c.enable_discovery = false;
    c.port = 0;
    c.bind_address = "127.0.0.1";
    c.metrics_interval_ms = 0;
    return c;
}

inline File save_and_load(const std::string& name) {
    std::string p = temp_path(name);
    bool ok = svkt::save(p.c_str());
    File f = ok ? load(p) : File{};
    if (!ok) f.errors.push_back("save failed");
    std::error_code ec;
    std::filesystem::remove(p, ec);
    return f;
}

// Simple reusable barrier (C++20 std::barrier works too, but this keeps g++ 11 + MSVC identical).
class Latch {
public:
    void open() { flag_.store(true, std::memory_order_release); }
    void wait() const {
        while (!flag_.load(std::memory_order_acquire)) std::this_thread::yield();
    }

private:
    std::atomic<bool> flag_{false};
};

}  // namespace svkt_test
