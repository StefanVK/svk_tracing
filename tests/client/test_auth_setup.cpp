// The authentication setup cannot be built (an allocation failure, simulated by a test hook): the producer fails
// closed (no server, also not after a later init()), and the fixed credentials in the library's copy of the Config
// are wiped before init() returns all the same. One process-level case (init() runs once per process).
#include <gtest/gtest.h>

#include "core.hpp"
#include "server.hpp"
#include "test_common.hpp"

#include <string>

namespace sd = svkt::detail;

TEST(AuthSetup, AllocationFailureStartsNoServerAndWipesTheCredentials) {
    sd::ServerTestHooks h;
    h.throw_in_auth_setup = true;
    sd::server_set_test_hooks(h);
    svkt::Config c = svkt_test::test_config();
    c.process_name = "svkt_auth_setup_test";
    c.enable_server = true;
    c.tiers = {{4ull << 20, svkt::Level::Detail}};
    // (longer than any small-string buffer: heap-allocated copies)
    c.auth.username = "user-0123456789abcdefghijklmnop";
    c.auth.password = "password-0123456789abcdefghijklmnop";
    c.auth.token = "token-0123456789abcdefghijklmnop";
    ASSERT_TRUE(svkt::init(c));
    EXPECT_TRUE(svkt::is_active());
    EXPECT_EQ(svkt::stats().port, 0);
    EXPECT_FALSE(sd::server_details().running);
    ASSERT_NE(sd::G(), nullptr);
    const svkt::AuthConfig& a = sd::G()->cfg.auth;
    EXPECT_TRUE(a.username.empty());
    EXPECT_TRUE(a.password.empty());
    EXPECT_TRUE(a.token.empty());
    // The setup could be built now, but the credentials are gone: a later init() must not open a port without them.
    sd::server_set_test_hooks(sd::ServerTestHooks{});
    svkt::shutdown();
    ASSERT_TRUE(svkt::init(svkt::Config{}));
    EXPECT_EQ(svkt::stats().port, 0);
    EXPECT_FALSE(sd::server_details().running);
}
