// Authentication configuration errors (design section 6): validate_auth() for every error, messages without the
// credential, and one process-level case: an invalid configuration starts no server, init() still succeeds.
#include <gtest/gtest.h>

#include "server.hpp"
#include "test_common.hpp"

#include <svkt/auth.hpp>

#include <string>
#include <vector>

namespace sd = svkt::detail;
namespace auth = svkt::auth;

namespace {

constexpr const char* kSecretUser = "SECRET-USER-71";
constexpr const char* kSecretPassword = "SECRET-PASSWORD-93";
constexpr const char* kSecretToken = "SECRET-TOKEN-55";

std::string key_line(uint8_t v, const char* comment = "k") {
    auth::Key32 seed{}, pk{};
    for (size_t i = 0; i < seed.size(); ++i) seed[i] = static_cast<uint8_t>(v + i);
    auth::ed25519_public_key(seed, pk);
    return auth::format_public_key_line(pk, comment);
}

// The 32 bytes as an ssh-ed25519 line, whatever they are (format_public_key_line does not judge the key).
std::string raw_key_line(const auth::Key32& k) { return auth::format_public_key_line(k, "raw"); }

std::string why_of(const svkt::AuthConfig& a) {
    std::string why;
    EXPECT_FALSE(sd::validate_auth(a, &why));
    EXPECT_FALSE(why.empty());
    for (const char* secret : {kSecretUser, kSecretPassword, kSecretToken})
        EXPECT_EQ(why.find(secret), std::string::npos) << "the reason shows a credential: " << why;
    return why;
}

bool valid(const svkt::AuthConfig& a) {
    std::string why;
    const bool ok = sd::validate_auth(a, &why);
    EXPECT_TRUE(ok) << why;
    return ok;
}

}  // namespace

TEST(AuthConfig, ValidConfigurations) {
    svkt::AuthConfig a;
    EXPECT_TRUE(valid(a));  // nothing set: no authentication
    EXPECT_FALSE(sd::auth_enabled(a));
    a.username = kSecretUser;
    a.password = kSecretPassword;
    EXPECT_TRUE(valid(a));
    EXPECT_TRUE(sd::auth_enabled(a));
    a.token = kSecretToken;
    a.allowed_keys = {key_line(1), key_line(2, "with a comment")};
    a.allowed_keys_file = "does/not/exist/yet";  // read per attempt: not an error
    a.required = true;
    EXPECT_TRUE(valid(a));
    svkt::AuthConfig b;
    b.password_check = [](std::string_view, std::string_view) { return true; };
    b.token_check = [](std::string_view) { return false; };
    b.required = true;
    EXPECT_TRUE(valid(b));
    svkt::AuthConfig c;
    c.allowed_keys_file = "keys";
    EXPECT_TRUE(sd::auth_enabled(c));
    EXPECT_TRUE(valid(c));
    // at the limits
    svkt::AuthConfig d;
    d.username = std::string(256, 'u');
    d.password = std::string(1024, 'p');
    d.token = std::string(4096, 't');
    EXPECT_TRUE(valid(d));
}

TEST(AuthConfig, Errors) {
    {
        svkt::AuthConfig a;
        a.required = true;
        EXPECT_EQ(why_of(a), "required but no method is configured");
    }
    {
        svkt::AuthConfig a;
        a.password_check = [](std::string_view, std::string_view) { return true; };
        a.password = kSecretPassword;
        a.username = kSecretUser;
        EXPECT_EQ(why_of(a), "password_check and a fixed user name / password are both set");
        a.username.clear();
        EXPECT_EQ(why_of(a), "password_check and a fixed user name / password are both set");
    }
    {
        svkt::AuthConfig a;
        a.username = kSecretUser;
        EXPECT_EQ(why_of(a), "the fixed password method needs both a user name and a password");
        a.username.clear();
        a.password = kSecretPassword;
        EXPECT_EQ(why_of(a), "the fixed password method needs both a user name and a password");
    }
    {
        svkt::AuthConfig a;
        a.token_check = [](std::string_view) { return true; };
        a.token = kSecretToken;
        EXPECT_EQ(why_of(a), "token_check and a fixed token are both set");
    }
    {
        // size limits
        svkt::AuthConfig a;
        a.username = std::string(257, 'u');
        a.password = kSecretPassword;
        EXPECT_EQ(why_of(a), "the fixed user name is longer than 256 bytes");
        a.username = kSecretUser;
        a.password = std::string(kSecretPassword) + std::string(1024, 'p');
        EXPECT_EQ(why_of(a), "the fixed password is longer than 1024 bytes");
        svkt::AuthConfig t;
        t.token = std::string(kSecretToken) + std::string(4096, 't');
        EXPECT_EQ(why_of(t), "the fixed token is longer than 4096 bytes");
    }
    {
        // not UTF-8, U+0000
        svkt::AuthConfig a;
        a.username = std::string(kSecretUser) + "\xC0\xAF";
        a.password = kSecretPassword;
        EXPECT_EQ(why_of(a), "the fixed user name is not valid UTF-8 or contains U+0000");
        a.username = kSecretUser;
        a.password = std::string(kSecretPassword) + std::string(1, '\0');
        EXPECT_EQ(why_of(a), "the fixed password is not valid UTF-8 or contains U+0000");
        svkt::AuthConfig t;
        t.token = std::string(kSecretToken) + "\xED\xA0\x80";
        EXPECT_EQ(why_of(t), "the fixed token is not valid UTF-8 or contains U+0000");
    }
}

TEST(AuthConfig, KeyLineErrorsNameTheEntry) {
    const std::string prefix = "allowed_keys[1] is not a usable \"ssh-ed25519 <base64> [comment]\" line";
    auto check = [&](const std::string& bad) {
        svkt::AuthConfig a;
        a.allowed_keys = {key_line(1), bad};
        const std::string why = why_of(a);
        EXPECT_EQ(why.compare(0, prefix.size(), prefix), 0) << why;
    };
    check("restrict " + key_line(2));                        // options
    check("command=\"/bin/true\" " + key_line(2));           // options
    check("ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQC7 user");  // another type
    check("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAI");          // truncated base64
    check("");                                               // empty
    check("ssh-ed25519");                                    // no blob
    auth::Key32 small{};                                     // the all-zero key: order 4 (small order)
    check(raw_key_line(small));
    auth::Key32 identity{};
    identity[0] = 1;  // the identity point
    check(raw_key_line(identity));
    auth::Key32 not_on_curve{};
    not_on_curve[0] = 2;  // y = 2 is not on the curve
    check(raw_key_line(not_on_curve));
}

// One process-level case: init() with password_check and password both set records, but starts no server.
TEST(AuthConfig, InvalidConfigurationStartsNoServer) {
    svkt::Config c = svkt_test::test_config();
    c.process_name = "svkt_auth_config_test";
    c.enable_server = true;
    c.port = 0;
    c.tiers = {{4ull << 20, svkt::Level::Detail}};
    c.auth.password_check = [](std::string_view, std::string_view) { return true; };
    c.auth.username = kSecretUser;
    c.auth.password = kSecretPassword;
    ASSERT_TRUE(svkt::init(c));
    EXPECT_TRUE(svkt::is_active());
    EXPECT_EQ(svkt::stats().port, 0);
    EXPECT_FALSE(sd::server_details().running);
    SVKT_INSTANT("still_recording");
    EXPECT_GT(svkt::stats().events_written, 0u);
    // a later init() after shutdown() keeps the first configuration: still no server
    svkt::shutdown();
    ASSERT_TRUE(svkt::init(svkt::Config{}));
    EXPECT_EQ(svkt::stats().port, 0);
}
