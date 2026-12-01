#pragma once
// Wall-clock performance gates, shared by the client tests (through test_common.hpp) and the reader tests.
// Header-only; SVKT_PERF_EXPECT_* need svkt_gtest.hpp included before their use (the stress harness includes this
// without).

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
// Test cases holding gates are in a test suite whose name ends in "Perf" (TEST(PoolPerf, ...)), so those entries
// can select them with --gtest_filter=*Perf.*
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

// An unoptimized build (g++ / clang -O0, MSVC Debug): several times slower, so wall-time hang guards that separate
// fixed code from a quadratic one scale their limits (as for sanitizer builds).
#if defined(__OPTIMIZE__)
inline constexpr bool kUnoptimized = false;
#elif defined(__GNUC__) || defined(__clang__)
inline constexpr bool kUnoptimized = true;
#elif defined(_DEBUG)
inline constexpr bool kUnoptimized = true;
#else
inline constexpr bool kUnoptimized = false;
#endif

inline bool perf_gates() {
    static const bool on = !kSanitized && env_long("SVKT_PERF_GATES") != 0;
    return on;
}

}  // namespace svkt_test

// SVKT_PERF_EXPECT_LT(a, b) etc.: EXPECT_LT(a, b) with the gates on; otherwise a miss is only reported, with both
// values. Both sides of the same signedness, as -Wsign-compare wants (SVKT_PERF_EXPECT_GE(v.size(), 15u)).
#define SVKT_PERF_OP_LT <
#define SVKT_PERF_OP_LE <=
#define SVKT_PERF_OP_GT >
#define SVKT_PERF_OP_GE >=
#define SVKT_PERF_EXPECT_(op, a, b)                                                                 \
    do {                                                                                            \
        if (::svkt_test::perf_gates()) {                                                            \
            EXPECT_##op(a, b);                                                                      \
        } else {                                                                                    \
            const auto& svkt_perf_a_ = (a);                                                         \
            const auto& svkt_perf_b_ = (b);                                                         \
            if (!(svkt_perf_a_ SVKT_PERF_OP_##op svkt_perf_b_))                                     \
                SVKT_NOTE("perf gate not enforced (SVKT_PERF_GATES unset): " #a " " #op " " #b ": " \
                          << ::testing::PrintToString(svkt_perf_a_) << " vs "                       \
                          << ::testing::PrintToString(svkt_perf_b_));                               \
        }                                                                                           \
    } while (0)
#define SVKT_PERF_EXPECT_LT(a, b) SVKT_PERF_EXPECT_(LT, a, b)
#define SVKT_PERF_EXPECT_LE(a, b) SVKT_PERF_EXPECT_(LE, a, b)
#define SVKT_PERF_EXPECT_GT(a, b) SVKT_PERF_EXPECT_(GT, a, b)
#define SVKT_PERF_EXPECT_GE(a, b) SVKT_PERF_EXPECT_(GE, a, b)
