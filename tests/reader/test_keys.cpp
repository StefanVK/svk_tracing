// The OpenSSH private key loader of the key method (design section 4), the default key file, the credentials from
// the environment and the method names (svkt/reader/auth.hpp). Key files are written at run time from a fixed seed
// (key_files.hpp).
#include "key_files.hpp"
#include "temp_path.hpp"

#include "svkt_gtest.hpp"
#include <svkt/auth.hpp>
#include <svkt/protocol.hpp>
#include <svkt/reader/auth.hpp>
#include <svkt/reader/platform.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace svkt::reader;
using svkt::test::KeyFileSpec;
using svkt::test::TempPath;

namespace {

void write_file(const TempPath& p, const std::string& content) {
    std::ofstream f(p.path(), std::ios::binary);
    f.write(content.data(), std::streamsize(content.size()));
}

svkt::auth::Key32 public_of(const svkt::auth::Key32& seed) {
    svkt::auth::Key32 pk{};
    svkt::auth::ed25519_public_key(seed, pk);
    return pk;
}

// Loads `text` from a file and returns the error ("" = loaded).
std::string load_error(const std::string& text, KeyPair* out = nullptr) {
    const TempPath p("test_keys_load");
    write_file(p, text);
    KeyPair k;
    std::string err;
    if (load_private_key(p.str(), k, &err)) {
        if (out) *out = k;
        return {};
    }
    SVKT_THROW_ON_FAILURE(EXPECT_EQ(err.rfind("key file " + p.str() + " ", 0), 0u) << err);
    return err.substr(("key file " + p.str() + " ").size());
}

const std::string kNotOpenSsh = "is not an OpenSSH private key";

}  // namespace

// A key file as ssh-keygen writes it loads: seed, public key and comment, with LF or CRLF and any line length.
TEST(Keys, AKeyFileWrittenFromAFixedSeedLoadsWithLfCrlfAndAnyLineLength) {
    const svkt::auth::Key32 seed = svkt::test::test_seed();
    for (const bool crlf : {false, true}) {
        for (const size_t line : {size_t(70), size_t(1), size_t(4096)}) {
            SCOPED_TRACE(::testing::Message() << "crlf " << crlf << " line " << line);
            KeyFileSpec spec;
            spec.crlf = crlf;
            spec.line_length = line;
            KeyPair k;
            ASSERT_EQ(load_error(svkt::test::openssh_key_file(seed, spec), &k), "");
            EXPECT_EQ(k.seed, seed);
            EXPECT_EQ(k.public_key, public_of(seed));
            EXPECT_EQ(k.comment, "test key");
        }
    }
    // Blank lines around the armour are fine; an empty comment too.
    KeyFileSpec spec;
    spec.comment = "";
    KeyPair k;
    ASSERT_EQ(load_error("\n\n" + svkt::test::openssh_key_file(seed, spec) + "\n\n", &k), "");
    EXPECT_EQ(k.comment, "");
    // Padding of a whole block more than needed (as OpenSSH reads it): with a comment of 5 bytes it is the only
    // padding (01..08), with the default comment it continues the 5 bytes ssh-keygen would write (01..0D).
    for (const char* comment : {"12345", "test key"}) {
        SCOPED_TRACE(comment);
        KeyFileSpec padded;
        padded.comment = comment;
        padded.extra_padding_block = true;
        KeyPair kp;
        ASSERT_EQ(load_error(svkt::test::openssh_key_file(seed, padded), &kp), "");
        EXPECT_EQ(kp.seed, seed);
        EXPECT_EQ(kp.public_key, public_of(seed));
        EXPECT_EQ(kp.comment, comment);
    }
    // A signature made with the loaded key verifies with its public key line.
    svkt::auth::Key32 parsed{};
    ASSERT_TRUE(svkt::auth::parse_public_key_line(svkt::auth::format_public_key_line(k.public_key, "x"), parsed));
    const uint8_t msg[3] = {1, 2, 3};
    svkt::auth::Sig64 sig{};
    svkt::auth::ed25519_sign(k.seed, msg, sizeof(msg), sig);
    EXPECT_TRUE(svkt::auth::ed25519_verify(parsed, msg, sizeof(msg), sig));
}

// Every unsupported or malformed variant is refused with the documented message.
TEST(Keys, UnsupportedAndMalformedKeyFilesAreRefusedWithTheDocumentedMessage) {
    const svkt::auth::Key32 seed = svkt::test::test_seed();
    const auto with = [&](auto change) {
        KeyFileSpec spec;
        change(spec);
        return svkt::test::openssh_key_file(seed, spec);
    };
    // A passphrase: the advice names the default key path as ssh-keygen's target, never the named file (which may be
    // the user's ssh identity); also when the named file is the default one (without -f ssh-keygen would offer
    // ~/.ssh/id_ed25519), and no -f only without a default path.
    const std::string encrypted = with([](KeyFileSpec& s) {
        s.cipher = "aes256-ctr";
        s.kdf = "bcrypt";
        s.kdfoptions = {0, 0, 0, 16, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0, 0, 0, 16};
    });
    const std::string passphrase =
        "is protected by a passphrase, which is not supported: create a key without one for svkt: ssh-keygen -t "
        "ed25519 -N \"\"";
    {
#ifdef _WIN32
        const svkt::test::EnvOverride cfg("APPDATA", "C:\\Users\\op\\AppData\\Roaming");
        const std::string def = "C:\\Users\\op\\AppData\\Roaming\\svkt\\id_ed25519";
#else
        const svkt::test::EnvOverride cfg("XDG_CONFIG_HOME", "/cfg");
        const std::string def = "/cfg/svkt/id_ed25519";
#endif
        ASSERT_EQ(default_key_path(), def);
        EXPECT_EQ(load_error(encrypted), passphrase + " -f " + def);
        KeyPair k;
        std::string err;
        EXPECT_FALSE(parse_private_key(encrypted, def, k, &err));
        EXPECT_EQ(err, "key file " + def + " " + passphrase + " -f " + def);
        EXPECT_FALSE(parse_private_key(encrypted, "/home/op/.ssh/id_ed25519", k, &err));
        EXPECT_EQ(err, "key file /home/op/.ssh/id_ed25519 " + passphrase + " -f " + def);
    }
    {
#ifdef _WIN32
        const svkt::test::EnvOverride cfg("APPDATA", "C:\\Users\\J Op\\AppData\\Roaming");
        const std::string def = "C:\\Users\\J Op\\AppData\\Roaming\\svkt\\id_ed25519";
#else
        const svkt::test::EnvOverride cfg("XDG_CONFIG_HOME", "/cfg dir");
        const std::string def = "/cfg dir/svkt/id_ed25519";
#endif
        EXPECT_EQ(load_error(encrypted), passphrase + " -f \"" + def + "\"");  // (quoted: it has a blank)
    }
    {
#ifdef _WIN32
        const svkt::test::EnvOverride cfg("APPDATA", "");
#else
        const svkt::test::EnvOverride xdg("XDG_CONFIG_HOME", ""), home("HOME", "");
#endif
        ASSERT_EQ(default_key_path(), "");
        EXPECT_EQ(load_error(encrypted), passphrase);
    }
    EXPECT_EQ(load_error(with([](KeyFileSpec& s) { s.key_type = "ssh-rsa"; })), "is not an Ed25519 key");
    EXPECT_EQ(load_error("-----BEGIN RSA PRIVATE KEY-----\nMIIEowIBAAKCAQEA\n-----END RSA PRIVATE KEY-----\n"),
              "is not an Ed25519 key");
    EXPECT_EQ(load_error("garbage\n"), kNotOpenSsh);
    EXPECT_EQ(load_error(""), kNotOpenSsh);
    // Each of the three stored public keys differing from the seed's.
    for (int place = 1; place <= 3; ++place) {
        SCOPED_TRACE(::testing::Message() << "wrong public key in place " << place);
        EXPECT_EQ(load_error(with([&](KeyFileSpec& s) { s.wrong_public = place; })), kNotOpenSsh);
    }
    EXPECT_EQ(load_error(with([](KeyFileSpec& s) { s.kdf = "bcrypt"; })), kNotOpenSsh);
    EXPECT_EQ(load_error(with([](KeyFileSpec& s) { s.kdfoptions = {1}; })), kNotOpenSsh);
    EXPECT_EQ(load_error(with([](KeyFileSpec& s) { s.bad_padding = true; })), kNotOpenSsh);
    for (const char* comment : {"12345", "test key"}) {  // (no padding, or less than a block, without the extra block)
        SCOPED_TRACE(comment);
        EXPECT_EQ(load_error(with([&](KeyFileSpec& s) {
                      s.bad_padding = true;
                      s.comment = comment;
                      s.extra_padding_block = true;
                  })),
                  kNotOpenSsh);
    }
    EXPECT_EQ(load_error(with([](KeyFileSpec& s) { s.check2_xor = 1; })), kNotOpenSsh);
    EXPECT_EQ(load_error(with([](KeyFileSpec& s) { s.nkeys = 2; })), kNotOpenSsh);
    // Text after the END line, or no END line.
    const std::string good = svkt::test::openssh_key_file(seed);
    EXPECT_EQ(load_error(good + "more\n"), kNotOpenSsh);
    EXPECT_EQ(load_error(good.substr(0, good.find("-----END"))), kNotOpenSsh);
    // A file larger than 16 KiB (refused, not cut: the key itself is at its start), a directory, a missing file.
    EXPECT_EQ(load_error(good + std::string(kMaxPrivateKeyFileBytes, '\n')), "is not a regular file of at most 16 KiB");
    const TempPath dir("test_keys_dir");
    std::filesystem::create_directories(dir.path());
    KeyPair k;
    std::string err;
    EXPECT_FALSE(load_private_key(dir.str(), k, &err));
    EXPECT_EQ(err, "key file " + dir.str() + " is not a regular file of at most 16 KiB");
    const TempPath missing("test_keys_missing");
    EXPECT_FALSE(load_private_key(missing.str(), k, &err));
    EXPECT_EQ(err, "key file " + missing.str() + " does not exist");
}

// A path that is not valid UTF-8 is refused with a message, never with an exception (std::filesystem::path throws
// for one on Windows; on Linux it is an ordinary file name, here of no file).
TEST(Keys, APathThatIsNotUtf8IsRefusedWithoutAnException) {
    const TempPath p("test_keys_not_utf8");
    for (const std::string& path :
         {p.str() + "\xFF\xFE", p.str() + "\xC3", std::string("\x80"), p.str() + "\xED\xA0\x80"}) {
        KeyPair k;
        std::string err;
        bool loaded = true;
        EXPECT_NO_THROW(loaded = load_private_key(path, k, &err));
        EXPECT_FALSE(loaded);
        EXPECT_NO_THROW(loaded = load_private_key(path, k, nullptr));
        EXPECT_FALSE(loaded);
#ifdef _WIN32
        EXPECT_EQ(err, "key file " + path + " cannot be read (not a valid UTF-8 path)");
#else
        EXPECT_EQ(err, "key file " + path + " does not exist");
#endif
    }
}

// Truncation at every byte and every single-bit flip of a valid file: no crash, and never a different key.
TEST(Keys, EveryTruncationAndBitFlipIsRefusedOrLoadsTheSameKey) {
    const svkt::auth::Key32 seed = svkt::test::test_seed();
    const std::string good = svkt::test::openssh_key_file(seed);
    KeyPair expect;
    std::string err;
    ASSERT_TRUE(parse_private_key(good, "k", expect, &err)) << err;
    size_t accepted = 0;
    const auto check = [&](const std::string& text) {
        KeyPair k;
        std::string e;
        if (parse_private_key(text, "k", k, &e)) {
            ++accepted;
            EXPECT_EQ(k.seed, expect.seed);
            EXPECT_EQ(k.public_key, expect.public_key);
        } else {
            EXPECT_EQ(e.rfind("key file k ", 0), 0u) << e;
        }
    };
    for (size_t len = 0; len < good.size(); ++len) check(good.substr(0, len));
    // (Only the cut of the final line end loads.)
    EXPECT_EQ(accepted, 1u);
    accepted = 0;
    for (size_t i = 0; i < good.size(); ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            std::string t = good;
            t[i] = static_cast<char>(t[i] ^ (1 << bit));
            check(t);
        }
    }
    SVKT_NOTE("bit flips that still load the same key (comment, blanks): " << accepted << " of " << good.size() * 8);
}

// A key that ssh-keygen writes loads, and signs what ed25519_verify accepts with its .pub line (skipped without
// ssh-keygen on PATH).
TEST(Keys, AKeyWrittenBySshKeygenLoadsAndSignsWhatItsPubLineVerifies) {
    // An ASCII path: ssh-keygen's handling of other characters in paths differs between ports.
    std::error_code ec;
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path(ec) / ("svkt_keygen_" + std::to_string(current_pid()));
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path key = dir / "id_ed25519";
    const std::string key_u8 = reinterpret_cast<const char*>(key.u8string().c_str());
#ifdef _WIN32
    const std::string cmd = "\"ssh-keygen -q -t ed25519 -N \"\" -C svkt-test -f \"" + key_u8 + "\" < NUL > NUL 2>&1\"";
#else
    const std::string cmd =
        "ssh-keygen -q -t ed25519 -N '' -C svkt-test -f '" + key_u8 + "' < /dev/null > /dev/null 2>&1";
#endif
    const int rc = svkt::test::run_utf8(cmd);
    if (rc != 0 || !std::filesystem::exists(key) || !std::filesystem::exists(dir / "id_ed25519.pub")) {
        std::filesystem::remove_all(dir, ec);
        GTEST_SKIP() << "ssh-keygen is not available (exit code " << rc << ")";
    }
    KeyPair k;
    std::string err;
    const bool loaded = load_private_key(key_u8, k, &err);
    const std::string pub = svkt::test::read_file(dir / "id_ed25519.pub");
    std::filesystem::remove_all(dir, ec);
    ASSERT_TRUE(loaded) << err;
    EXPECT_EQ(k.comment, "svkt-test");
    svkt::auth::Key32 pk{};
    std::string comment;
    ASSERT_TRUE(svkt::auth::parse_public_key_line(pub, pk, &comment)) << pub;
    EXPECT_EQ(pk, k.public_key);
    const auto sm = svkt::auth::signed_message(k.seed.data(), k.public_key.data());  // (any 84 bytes)
    svkt::auth::Sig64 sig{};
    svkt::auth::ed25519_sign(k.seed, sm.data(), sm.size(), sig);
    EXPECT_TRUE(svkt::auth::ed25519_verify(pk, sm.data(), sm.size(), sig));
}

// The default key file follows the configuration directory; the environment fills only unset fields.
TEST(Keys, DefaultKeyPathEnvironmentCredentialsAndMethodNames) {
    using ScopedEnv = svkt::test::EnvOverride;
#ifdef _WIN32
    {
        const ScopedEnv appdata("APPDATA", "C:\\Users\\op\\AppData\\Roaming");
        EXPECT_EQ(config_directory(), "C:\\Users\\op\\AppData\\Roaming\\svkt");
        EXPECT_EQ(default_key_path(), "C:\\Users\\op\\AppData\\Roaming\\svkt\\id_ed25519");
    }
    {
        const ScopedEnv appdata("APPDATA", "");
        EXPECT_EQ(config_directory(), "");
        EXPECT_EQ(default_key_path(), "");
    }
#else
    {
        const ScopedEnv xdg("XDG_CONFIG_HOME", "/cfg");
        const ScopedEnv home("HOME", "/home/op");
        EXPECT_EQ(config_directory(), "/cfg/svkt");
        EXPECT_EQ(default_key_path(), "/cfg/svkt/id_ed25519");
    }
    {
        const ScopedEnv xdg("XDG_CONFIG_HOME", "relative");  // (only an absolute path counts)
        const ScopedEnv home("HOME", "/home/op");
        EXPECT_EQ(default_key_path(), "/home/op/.config/svkt/id_ed25519");
    }
    {
        const ScopedEnv xdg("XDG_CONFIG_HOME", "");
        const ScopedEnv home("HOME", "");
        EXPECT_EQ(default_key_path(), "");
    }
#endif
    {
        const ScopedEnv u("SVKT_AUTH_USER", "env-user"), p("SVKT_AUTH_PASSWORD", "env-pw\xC3\xA9"),
            t("SVKT_AUTH_TOKEN", "env-token"), k("SVKT_AUTH_KEY", "env-key");
        AuthOptions o;
        o.username = "cli-user";
        auth_from_environment(o);
        EXPECT_EQ(o.username, "cli-user");  // set: kept
        EXPECT_EQ(o.password, "env-pw\xC3\xA9");
        EXPECT_EQ(o.token, "env-token");
        EXPECT_EQ(o.key_file, "env-key");
    }
    {
        AuthOptions o;
        const ScopedEnv t("SVKT_AUTH_TOKEN", "");
        auth_from_environment(o);
        EXPECT_TRUE(o.token.empty());
    }
    EXPECT_STREQ(auth_method_name(1), "password");
    EXPECT_STREQ(auth_method_name(2), "token");
    EXPECT_STREQ(auth_method_name(3), "key");
    EXPECT_STREQ(auth_method_name(0), "method 0");
    EXPECT_STREQ(auth_method_name(255), "method 255");
    EXPECT_EQ(auth_methods_text((1u << 1) | (1u << 3)), "password, key");
    EXPECT_EQ(auth_methods_text((1u << 2) | (1u << 9)), "token, method 9");
    EXPECT_EQ(auth_methods_text(0), "");
}
