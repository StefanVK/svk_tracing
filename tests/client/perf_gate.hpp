#pragma once
// Wall-clock performance gates, shared by the client tests (through test_common.hpp) and the reader tests.
// Header-only; SVKT_PERF_CHECK needs doctest included before its use (the stress harness includes this without).

#include <cstddef>
#include <cstdlib>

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

}  // namespace svkt_test

#define SVKT_PERF_CHECK(...)                                                          \
    do {                                                                              \
        if (::svkt_test::perf_gates()) {                                              \
            CHECK(__VA_ARGS__);                                                       \
        } else if (!(__VA_ARGS__)) {                                                  \
            MESSAGE("perf gate not enforced (SVKT_PERF_GATES unset): " #__VA_ARGS__); \
        }                                                                             \
    } while (0)
