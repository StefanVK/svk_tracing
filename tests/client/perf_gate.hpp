#pragma once
// Wall-clock performance gates, shared by the client tests (through test_common.hpp) and the reader tests.
// Header-only; SVKT_PERF_EXPECT_* need svkt_gtest.hpp included before their use (the stress harness includes this
// without).

#include <cstddef>
#include <cstdlib>
#include <type_traits>
#include <utility>

namespace svkt_test {

// a < b; two integers of different signedness (SVKT_PERF_EXPECT_GE(n, 15) with a size_t n) are compared by value
// (std::cmp_less), not after the usual arithmetic conversion, which -Wsign-compare warns about.
template <class A, class B>
constexpr bool perf_less(const A& a, const B& b) {
    if constexpr (std::is_integral_v<A> && std::is_integral_v<B> && !std::is_same_v<A, bool> &&
                  !std::is_same_v<B, bool>) {
        return std::cmp_less(a, b);
    } else {
        return a < b;
    }
}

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

inline bool perf_gates() {
    static const bool on = !kSanitized && env_long("SVKT_PERF_GATES") != 0;
    return on;
}

}  // namespace svkt_test

// SVKT_PERF_EXPECT_LT(a, b) etc.: EXPECT_LT(a, b) with the gates on; otherwise a miss is only reported, with both
// values.
#define SVKT_PERF_OK_LT(a, b) ::svkt_test::perf_less(a, b)
#define SVKT_PERF_OK_LE(a, b) !::svkt_test::perf_less(b, a)
#define SVKT_PERF_OK_GT(a, b) ::svkt_test::perf_less(b, a)
#define SVKT_PERF_OK_GE(a, b) !::svkt_test::perf_less(a, b)
#define SVKT_PERF_EXPECT_(op, a, b)                                                                 \
    do {                                                                                            \
        if (::svkt_test::perf_gates()) {                                                            \
            EXPECT_##op(a, b);                                                                      \
        } else {                                                                                    \
            const auto& svkt_perf_a_ = (a);                                                         \
            const auto& svkt_perf_b_ = (b);                                                         \
            if (!(SVKT_PERF_OK_##op(svkt_perf_a_, svkt_perf_b_)))                                   \
                SVKT_NOTE("perf gate not enforced (SVKT_PERF_GATES unset): " #a " " #op " " #b ": " \
                          << ::testing::PrintToString(svkt_perf_a_) << " vs "                       \
                          << ::testing::PrintToString(svkt_perf_b_));                               \
        }                                                                                           \
    } while (0)
#define SVKT_PERF_EXPECT_LT(a, b) SVKT_PERF_EXPECT_(LT, a, b)
#define SVKT_PERF_EXPECT_LE(a, b) SVKT_PERF_EXPECT_(LE, a, b)
#define SVKT_PERF_EXPECT_GT(a, b) SVKT_PERF_EXPECT_(GT, a, b)
#define SVKT_PERF_EXPECT_GE(a, b) SVKT_PERF_EXPECT_(GE, a, b)
