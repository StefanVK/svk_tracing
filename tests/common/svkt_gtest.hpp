#pragma once
// GoogleTest plus the few helpers the SVKT tests use beyond it. Every test source includes this instead of
// <gtest/gtest.h>.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>
#include <limits>
#include <string>

namespace svkt_test {

// Thrown by SVKT_THROW_ON_FAILURE. GoogleTest reports the exception as one more failure of the running test.
struct TestAborted : std::exception {
    const char* what() const noexcept override { return "test aborted by a failed check in a helper function"; }
};

// Failed assertions recorded so far by the running test (0 outside a test).
inline int failed_part_count() {
    const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();
    if (!info) return 0;
    const ::testing::TestResult* r = info->result();
    int n = 0;
    for (int i = 0; i < r->total_part_count(); ++i) n += r->GetTestPartResult(i).failed() ? 1 : 0;
    return n;
}

// |actual - expected| < epsilon * (1 + max(|actual|, |expected|)): the relative-with-floor comparison the tests
// were written against (doctest's Approx, default epsilon 100 float ulps at 1.0).
inline ::testing::AssertionResult approx_eq(double actual, double expected,
                                            double epsilon = std::numeric_limits<float>::epsilon() * 100) {
    if (std::fabs(actual - expected) < epsilon * (1.0 + std::max(std::fabs(actual), std::fabs(expected))))
        return ::testing::AssertionSuccess();
    return ::testing::AssertionFailure() << actual << " is not approximately " << expected << " (epsilon " << epsilon
                                         << ")";
}

inline void note(const char* file, int line, const std::string& text) {
    std::printf("%s(%d): note: %s\n", file, line, text.c_str());
    std::fflush(stdout);
}

}  // namespace svkt_test

// A fatal check inside a helper function or lambda: ASSERT_* only returns from the function it is in (and does not
// compile in one that returns a value), so the helper runs a non-fatal check and throws when it failed, which ends
// the test the way a failed ASSERT_* in the test body does. Example: SVKT_THROW_ON_FAILURE(EXPECT_EQ(a, b) << msg);
// On a thread other than the test's, the exception ends the process (std::terminate): check there with EXPECT_*.
#define SVKT_THROW_ON_FAILURE(...)                                                                       \
    do {                                                                                                 \
        const int svkt_failures_before_ = ::svkt_test::failed_part_count();                              \
        __VA_ARGS__;                                                                                     \
        if (::svkt_test::failed_part_count() != svkt_failures_before_) throw ::svkt_test::TestAborted(); \
    } while (0)

// Informational output (measurements, skipped branches): SVKT_NOTE("drained " << n << " chunks");
#define SVKT_NOTE(...) ::svkt_test::note(__FILE__, __LINE__, (::testing::Message() << __VA_ARGS__).GetString())
