// Shared authentication helpers (src/common/svkt/auth.hpp): Ed25519 with the vendored Monocypher against the shared
// edge vectors (tests/common/ed25519_vectors.txt, also read by python/tests/test_ed25519.py), OpenSSH public key
// lines and authorized_keys text, base64, digests, UTF-8, the random source and the small-file reader.
// No server is started: these are pure functions.
#include "svkt/auth.hpp"
#include "svkt/protocol.hpp"

#include "svkt_gtest.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>  // mkfifo
#endif

namespace auth = svkt::auth;
namespace fs = std::filesystem;

namespace {

std::vector<uint8_t> from_hex(const std::string& h) {
    std::vector<uint8_t> out;
    if (h == "-") return out;
    EXPECT_EQ(h.size() % 2, 0u) << h;
    for (size_t i = 0; i + 1 < h.size(); i += 2) {
        out.push_back(static_cast<uint8_t>(std::stoul(h.substr(i, 2), nullptr, 16)));
    }
    return out;
}

template <size_t N>
std::array<uint8_t, N> fixed(const std::string& h) {
    std::array<uint8_t, N> a{};
    const std::vector<uint8_t> v = from_hex(h);
    SVKT_THROW_ON_FAILURE(EXPECT_EQ(v.size(), N) << h);
    std::memcpy(a.data(), v.data(), N);
    return a;
}

std::string to_hex(const uint8_t* p, size_t n) {
    std::string s;
    char b[3];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, "%02x", p[i]);
        s += b;
    }
    return s;
}

struct Vector {
    int line = 0;
    std::vector<std::string> f;  // fields after the kind
};

std::map<std::string, std::vector<Vector>> load_vectors() {
    std::ifstream in(SVKT_TEST_ED25519_VECTORS, std::ios::binary);
    std::map<std::string, std::vector<Vector>> m;
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(in.good()) << "cannot open " << SVKT_TEST_ED25519_VECTORS);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        ++n;
        if (!line.empty() && line.back() == '\r') line.pop_back();  // a Windows checkout has CRLF
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        std::string kind, field;
        ss >> kind;
        Vector v;
        v.line = n;
        while (ss >> field) v.f.push_back(field);
        m[kind].push_back(v);
    }
    return m;
}

// The key of the "svkt test key" line below, written by ssh-keygen (OpenSSH for Windows) for this test.
constexpr const char* kSshKeygenLine =
    "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIH56EO/s+xcChrT2fYHeK8BPXZl+o/QPUxmiyjzUY94D svkt test key";

auth::Key32 seed_of(uint8_t b) {
    auth::Key32 s;
    for (size_t i = 0; i < s.size(); ++i) s[i] = static_cast<uint8_t>(b + i * 7);
    return s;
}

std::string key_line(const auth::Key32& k, const char* comment = "c") {
    return auth::format_public_key_line(k, comment);
}

// base64 of a blob shaped like the ssh-ed25519 public key blob, with the given type name and key length.
std::string blob_b64(const std::string& type, size_t key_len, uint8_t fill = 0x11) {
    std::vector<uint8_t> b;
    const auto be32 = [&b](uint32_t v) {
        for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<uint8_t>(v >> s));
    };
    be32(static_cast<uint32_t>(type.size()));
    b.insert(b.end(), type.begin(), type.end());
    be32(static_cast<uint32_t>(key_len));
    for (size_t i = 0; i < key_len; ++i) b.push_back(fill);
    return auth::base64_encode(b.data(), b.size());
}

fs::path temp_dir() {
    static int counter = 0;
    const fs::path d =
        fs::temp_directory_path() /
        ("svkt_auth_crypto_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
         std::to_string(++counter));
    fs::create_directories(d);
    return d;
}

// The UTF-8 path the library API takes (path::string() would be the ANSI code page on Windows).
std::string utf8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

void write_file(const fs::path& p, const std::string& data) {
    std::ofstream f(p, std::ios::binary);
    f << data;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Shared edge vectors (design 3.4)
// ---------------------------------------------------------------------------------------------------------------

TEST(AuthCrypto, VectorFileHasEveryKind) {
    const auto v = load_vectors();
    ASSERT_TRUE(v.count("sign") && v.count("verify") && v.count("key") && v.count("signed_message"));
    EXPECT_GE(v.at("sign").size(), 6u);  // the five RFC 8032 7.1 vectors and the fixed key
    EXPECT_GE(v.at("verify").size(), 25u);
    EXPECT_GE(v.at("key").size(), 20u);
    EXPECT_EQ(v.at("signed_message").size(), 1u);
}

TEST(AuthCrypto, SignVectorsReproducePublicKeyAndSignatureAndKeepTheSeed) {
    const auto all = load_vectors();  // a named map: a range-for over a member of a temporary would dangle
    for (const Vector& v : all.at("sign")) {
        ASSERT_EQ(v.f.size(), 5u) << "line " << v.line;
        const auth::Key32 seed = fixed<32>(v.f[1]);
        const auth::Key32 seed_before = seed;
        const std::vector<uint8_t> msg = from_hex(v.f[3]);
        auth::Key32 pk{};
        auth::ed25519_public_key(seed, pk);
        EXPECT_EQ(to_hex(pk.data(), pk.size()), v.f[2]) << v.f[0];
        auth::Sig64 sig{};
        auth::ed25519_sign(seed, msg.data(), msg.size(), sig);
        EXPECT_EQ(to_hex(sig.data(), sig.size()), v.f[4]) << v.f[0];
        EXPECT_EQ(seed, seed_before) << v.f[0] << ": the caller's seed must stay unchanged";
        EXPECT_TRUE(auth::ed25519_verify(pk, msg.data(), msg.size(), sig)) << v.f[0];
    }
}

TEST(AuthCrypto, VerifyVectorsMatchTheExpectedVerdicts) {
    int accepted = 0, refused = 0;
    const auto all = load_vectors();
    for (const Vector& v : all.at("verify")) {
        ASSERT_EQ(v.f.size(), 5u) << "line " << v.line;
        const auth::Key32 pk = fixed<32>(v.f[1]);
        const std::vector<uint8_t> msg = from_hex(v.f[2]);
        const auth::Sig64 sig = fixed<64>(v.f[3]);
        ASSERT_TRUE(v.f[4] == "accept" || v.f[4] == "refuse") << "line " << v.line;
        const bool expect = v.f[4] == "accept";
        EXPECT_EQ(auth::ed25519_verify(pk, msg.empty() ? nullptr : msg.data(), msg.size(), sig), expect)
            << v.f[0] << " (line " << v.line << ")";
        (expect ? accepted : refused)++;
    }
    EXPECT_GE(accepted, 10);
    EXPECT_GE(refused, 10);
}

TEST(AuthCrypto, KeyVectorsMatchTheExpectedUsability) {
    const auto all = load_vectors();
    for (const Vector& v : all.at("key")) {
        ASSERT_EQ(v.f.size(), 3u) << "line " << v.line;
        ASSERT_TRUE(v.f[2] == "usable" || v.f[2] == "unusable") << "line " << v.line;
        EXPECT_EQ(auth::ed25519_key_usable(fixed<32>(v.f[1])), v.f[2] == "usable")
            << v.f[0] << " (line " << v.line << ")";
    }
}

TEST(AuthCrypto, ZeroKeyVerifiesEverythingButIsNotUsable) {
    // The verification primitive accepts R = 0, S = 0 for the all-zero key (order 4) and any message; that is why
    // no producer ever admits such a key (ed25519_key_usable at init and for every keys-file line).
    const auth::Key32 zero{};
    const auth::Sig64 sig{};
    const uint8_t msg[] = {'a', 'n', 'y'};
    EXPECT_TRUE(auth::ed25519_verify(zero, msg, sizeof msg, sig));
    EXPECT_FALSE(auth::ed25519_key_usable(zero));
    auth::Key32 out{};
    EXPECT_FALSE(auth::parse_public_key_line(key_line(zero), out));
}

TEST(AuthCrypto, SignedMessageGoldenBytes) {
    const auto vs = load_vectors()["signed_message"];
    ASSERT_EQ(vs.size(), 1u);
    const Vector& v = vs[0];
    ASSERT_EQ(v.f.size(), 4u);
    const std::vector<uint8_t> pn = from_hex(v.f[1]), cn = from_hex(v.f[2]);
    ASSERT_EQ(pn.size(), 32u);
    ASSERT_EQ(cn.size(), 32u);
    const auto m = auth::signed_message(pn.data(), cn.data());
    EXPECT_EQ(to_hex(m.data(), m.size()), v.f[3]);
    // Independent of the file: the context string with its 0x00, then the two nonces.
    EXPECT_EQ(std::memcmp(m.data(), "SVKT-AUTH-ED25519-1\0", 20), 0);
    EXPECT_EQ(m[19], 0);
    EXPECT_EQ(std::memcmp(m.data() + 20, pn.data(), 32), 0);
    EXPECT_EQ(std::memcmp(m.data() + 52, cn.data(), 32), 0);
    EXPECT_EQ(m.size(), svkt::proto::kAuthSignedMessageSize);
}

TEST(AuthCrypto, SignVerifyRoundTripAndTamper) {
    for (uint8_t b = 0; b < 8; ++b) {
        const auth::Key32 seed = seed_of(b);
        auth::Key32 pk{};
        auth::ed25519_public_key(seed, pk);
        EXPECT_TRUE(auth::ed25519_key_usable(pk));
        uint8_t pn[32], cn[32];
        for (int i = 0; i < 32; ++i) {
            pn[i] = static_cast<uint8_t>(b ^ i);
            cn[i] = static_cast<uint8_t>(0x80 + i);
        }
        const auto m = auth::signed_message(pn, cn);
        auth::Sig64 sig{};
        auth::ed25519_sign(seed, m.data(), m.size(), sig);
        EXPECT_TRUE(auth::ed25519_verify(pk, m.data(), m.size(), sig));
        pn[0] ^= 1;  // another producer nonce: the response of one connection is useless on another
        const auto m2 = auth::signed_message(pn, cn);
        EXPECT_FALSE(auth::ed25519_verify(pk, m2.data(), m2.size(), sig));
        auth::Key32 other{};
        auth::ed25519_public_key(seed_of(static_cast<uint8_t>(b + 100)), other);
        EXPECT_FALSE(auth::ed25519_verify(other, m.data(), m.size(), sig));
    }
}

TEST(AuthCrypto, VerifyCost) {
    // Informational (not a gate): the cost of one verification on this machine (design 3.1 expects 0.1 - 0.3 ms).
    const auth::Key32 seed = seed_of(42);
    auth::Key32 pk{};
    auth::ed25519_public_key(seed, pk);
    const uint8_t pn[32] = {1}, cn[32] = {2};
    const auto m = auth::signed_message(pn, cn);
    auth::Sig64 sig{};
    auth::ed25519_sign(seed, m.data(), m.size(), sig);
    constexpr int kRuns = 200;
    int ok = 0;
    double best = 1e9;
    for (int round = 0; round < 3; ++round) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kRuns; ++i) ok += auth::ed25519_verify(pk, m.data(), m.size(), sig) ? 1 : 0;
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        best = std::min(best, us / kRuns);
    }
    EXPECT_EQ(ok, 3 * kRuns);
    SVKT_NOTE("Ed25519 verify: " << best << " us per verification (best of 3 x " << kRuns << ")");
}

// ---------------------------------------------------------------------------------------------------------------
// OpenSSH public key lines
// ---------------------------------------------------------------------------------------------------------------

TEST(AuthKeys, SshKeygenLineRoundTrips) {
    auth::Key32 k{};
    std::string comment;
    ASSERT_TRUE(auth::parse_public_key_line(kSshKeygenLine, k, &comment));
    EXPECT_EQ(comment, "svkt test key");
    EXPECT_EQ(auth::format_public_key_line(k, comment), kSshKeygenLine);
    EXPECT_TRUE(auth::ed25519_key_usable(k));
}

TEST(AuthKeys, LineWithoutCommentAndWithBlanks) {
    auth::Key32 k{};
    auth::ed25519_public_key(seed_of(3), k);
    const std::string bare = auth::format_public_key_line(k, "");
    EXPECT_EQ(bare.find(' ', 12), std::string::npos);  // "ssh-ed25519 <base64>", no trailing blank
    auth::Key32 out{};
    std::string comment = "x";
    ASSERT_TRUE(auth::parse_public_key_line(bare, out, &comment));
    EXPECT_EQ(out, k);
    EXPECT_EQ(comment, "");
    ASSERT_TRUE(auth::parse_public_key_line("  \t" + bare + "\t  two  words \r\n", out, &comment));
    EXPECT_EQ(out, k);
    EXPECT_EQ(comment, "two  words");
    EXPECT_TRUE(auth::parse_public_key_line("ssh-ed25519\t\t" + bare.substr(12), out));
}

TEST(AuthKeys, RefusedLines) {
    auth::Key32 k{};
    auth::ed25519_public_key(seed_of(5), k);
    const std::string good = key_line(k, "comment");
    const std::string b64 = good.substr(12, good.find(' ', 12) - 12);
    auth::Key32 out{};
    ASSERT_TRUE(auth::parse_public_key_line(good, out));
    EXPECT_FALSE(auth::parse_public_key_line("restrict " + good, out));
    EXPECT_FALSE(auth::parse_public_key_line("command=\"x\" " + good, out));
    EXPECT_FALSE(auth::parse_public_key_line("", out));
    EXPECT_FALSE(auth::parse_public_key_line("ssh-ed25519", out));
    EXPECT_FALSE(auth::parse_public_key_line("ssh-ed25519 ", out));
    EXPECT_FALSE(auth::parse_public_key_line("ssh-rsa " + b64, out));
    EXPECT_FALSE(auth::parse_public_key_line("SSH-ED25519 " + b64, out));
    EXPECT_FALSE(auth::parse_public_key_line("ssh-ed25519 " + b64.substr(0, b64.size() - 4), out));  // truncated
    EXPECT_FALSE(auth::parse_public_key_line("ssh-ed25519 " + b64.substr(0, b64.size() - 1), out));  // bad length
    EXPECT_FALSE(auth::parse_public_key_line("ssh-ed25519 " + b64 + "AAAA", out));                   // 54 bytes
    EXPECT_FALSE(auth::parse_public_key_line("ssh-ed25519 " + blob_b64("ssh-ed25519", 31), out));    // key length
    EXPECT_FALSE(auth::parse_public_key_line("ssh-ed25519 " + blob_b64("ssh-ed25518", 32), out));    // inner type
    EXPECT_FALSE(auth::parse_public_key_line("ssh-ed25519 " + blob_b64("ssh-rsa", 32), out));
    EXPECT_FALSE(auth::parse_public_key_line(good + "\nssh-ed25519 " + b64, out));  // two lines
    // An unusable key (small order) in an otherwise valid line.
    auth::Key32 small{};
    small[0] = 1;  // the identity point
    EXPECT_FALSE(auth::parse_public_key_line(key_line(small), out));
    // A key with a valid blob that does not decode (y = 2 is not on the curve).
    auth::Key32 off{};
    off[0] = 2;
    EXPECT_FALSE(auth::parse_public_key_line(key_line(off), out));
    EXPECT_EQ(out, k) << "a refused line leaves the output alone";
}

TEST(AuthKeys, AuthorizedKeysGrammar) {
    auth::Key32 k1{}, k2{}, k3{}, hidden{};
    auth::ed25519_public_key(seed_of(10), k1);
    auth::ed25519_public_key(seed_of(11), k2);
    auth::ed25519_public_key(seed_of(12), k3);
    auth::ed25519_public_key(seed_of(13), hidden);
    const std::string hidden_line = key_line(hidden, "h");
    auth::Key32 small{};
    small[0] = 1;
    const std::string text =
        "# a comment\n"
        "\n"
        "   \t\n" +
        key_line(k1, "plain") + "\n" +                                            // accepted
        "  \t" + key_line(k2, "crlf") + "\r\n" +                                  // accepted (leading blanks, CRLF)
        "ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQC7 rsa " + hidden_line + "\n" +    // other
        "ssh-ed25519-cert-v01@openssh.com AAAAIHNzaC1lZDI1NTE5LWNlcnQ= cert\n" +  // other
        "ecdsa-sha2-nistp256 AAAAE2VjZHNh ecdsa\n" +                              // other
        "sk-ssh-ed25519@openssh.com AAAAGnNr sk\n" +                              // other
        "restrict " + key_line(hidden) + "\n" +                                   // options
        "command=\"x\" " + key_line(hidden) + "\n" +                              // options
        "cert-authority " + key_line(hidden) + "\n" +                             // options
        "from=\"10.0.0.1\" " + key_line(hidden) + "\n" +                          // options
        "expiry-time=\"20300101\" " + key_line(hidden) + "\n" +                   // options
        "command=\"echo " + hidden_line + "\" " + key_line(hidden) + "\n" +       // options
        "environment=\"A=" + hidden_line + "\" ssh-rsa AAAA x\n" +                // options
        key_line(small, "small order") + "\n" +                                   // bad
        "ssh-ed25519\n" +                                                         // bad
        "ssh-ed25519 !!!!\n" +                                                    // bad
        "# " + hidden_line + "\n" +                                               // comment
        key_line(k3, "no newline at the end");                                    // accepted
    std::vector<auth::Key32> keys;
    auth::KeyFileCounts c;
    auth::parse_public_keys(text, keys, &c);
    ASSERT_EQ(keys.size(), 3u);
    EXPECT_EQ(keys[0], k1);
    EXPECT_EQ(keys[1], k2);
    EXPECT_EQ(keys[2], k3);
    for (const auto& k : keys) EXPECT_NE(k, hidden) << "a key inside an option value or a comment is never found";
    EXPECT_EQ(c.other, 4u);
    EXPECT_EQ(c.with_options, 7u);
    EXPECT_EQ(c.bad, 3u);
    // file_has_key gives the same membership as the parse, for the same text and its CRLF form.
    auth::Key32 absent{};
    auth::ed25519_public_key(seed_of(14), absent);
    std::string crlf;
    for (char ch : text) crlf += ch == '\n' ? std::string("\r\n") : std::string(1, ch);
    for (const std::string& t : {text, crlf}) {
        for (const auth::Key32& k : {k1, k2, k3}) EXPECT_TRUE(auth::file_has_key(t, k));
        EXPECT_FALSE(auth::file_has_key(t, hidden)) << "only in comments, option values and lines with options";
        EXPECT_FALSE(auth::file_has_key(t, small)) << "listed, but not usable";
        EXPECT_FALSE(auth::file_has_key(t, absent));
    }
    EXPECT_FALSE(auth::file_has_key("", k1));
    EXPECT_FALSE(auth::file_has_key(key_line(k1).substr(0, key_line(k1).size() - 3), k1)) << "truncated base64";
    EXPECT_FALSE(auth::file_has_key("SSH-ED25519 " + key_line(k1).substr(12), k1));
    // Appends; counts may be null.
    auth::parse_public_keys(key_line(k1), keys);
    EXPECT_EQ(keys.size(), 4u);
    auth::parse_public_keys("", keys, &c);
    EXPECT_EQ(c.other + c.with_options + c.bad, 0u);
}

TEST(AuthKeys, FileHasKeyAgreesWithParseOnGeneratedText) {
    // Lines assembled from pieces that touch every branch of the grammar; for every candidate key, file_has_key
    // must give the membership of parse_public_keys.
    auth::Key32 k1{}, k2{}, small{};
    auth::ed25519_public_key(seed_of(20), k1);
    auth::ed25519_public_key(seed_of(21), k2);
    small[0] = 1;
    const auth::Key32 candidates[] = {k1, k2, small};
    const std::string fields[] = {key_line(k1).substr(12, 68), key_line(k2).substr(12, 68),
                                  key_line(small).substr(12, 68), key_line(k1).substr(12, 67), "AAAA"};
    const char* const prefixes[] = {"ssh-ed25519", "ssh-rsa", "restrict ssh-ed25519", "#ssh-ed25519", "ssh-ed25519x"};
    const char* const blanks[] = {"", " ", "\t", " \t "};
    const char* const ends[] = {"\n", "\r\n", "\r\r\n", " c\n", "\tc d\n"};
    uint32_t rng = 12345;
    const auto pick = [&rng](size_t n) {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<size_t>((rng >> 8) % n);
    };
    for (int round = 0; round < 2000; ++round) {
        std::string text;
        const size_t lines = 1 + pick(3);
        for (size_t i = 0; i < lines; ++i) {
            text += blanks[pick(4)];
            text += prefixes[pick(5)];
            text += blanks[1 + pick(3)];
            text += fields[pick(5)];
            text += ends[pick(5)];
        }
        if (pick(2)) text.pop_back();  // no newline at the end
        std::vector<auth::Key32> keys;
        auth::parse_public_keys(text, keys);
        for (const auth::Key32& k : candidates) {
            const bool listed = std::find(keys.begin(), keys.end(), k) != keys.end();
            ASSERT_EQ(auth::file_has_key(text, k), listed) << text;
        }
    }
}

TEST(AuthKeys, FileHasKeyRunsNoCurveCheckPerLine) {
    // A key attempt whose key is not allowed takes no throttle budget (design 2.6), so the producer's check of a
    // keys file must not cost a curve check per line: with an 800-key file that was about 40 ms per attempt, an
    // unthrottled CPU sink for any peer. Relative and with a wide margin (no wall-clock gate): one scan of the
    // file must cost less than 50 usability checks; a parse of every key costs 800 of them.
    constexpr int kKeys = 800;
    std::string text;
    auth::Key32 k{}, last{};
    for (int i = 0; i < kKeys; ++i) {
        auth::Key32 seed = seed_of(static_cast<uint8_t>(i));
        seed[31] = static_cast<uint8_t>(i >> 8);
        auth::ed25519_public_key(seed, k);
        text += key_line(k, "") + "\n";  // 81 bytes a line: 800 keys fit the 64 KiB limit
        last = k;
    }
    ASSERT_LE(text.size(), size_t{64} * 1024) << "the producers' keys-file limit";
    auth::Key32 absent{};
    auth::ed25519_public_key(seed_of(200), absent);  // seed[31] = 161: not one of the file's seeds (0..3)
    ASSERT_TRUE(auth::file_has_key(text, last));
    ASSERT_FALSE(auth::file_has_key(text, absent));

    using clock = std::chrono::steady_clock;
    const auto best_us = [](auto&& fn) {
        double best = 1e18;
        for (int round = 0; round < 5; ++round) {
            const auto t0 = clock::now();
            fn();
            best = std::min(best, std::chrono::duration<double, std::micro>(clock::now() - t0).count());
        }
        return best;
    };
    int found = 0, usable = 0;
    const double scan_us = best_us([&] { found += auth::file_has_key(text, absent) ? 1 : 0; });
    const double checks_us = best_us([&] {
        for (int i = 0; i < 50; ++i) usable += auth::ed25519_key_usable(last) ? 1 : 0;
    });
    std::vector<auth::Key32> keys;
    const double parse_us = best_us([&] {
        keys.clear();
        auth::parse_public_keys(text, keys);
    });
    EXPECT_EQ(found, 0);
    EXPECT_EQ(usable, 5 * 50);
    EXPECT_EQ(keys.size(), size_t{kKeys});
    EXPECT_LT(scan_us, checks_us) << "file_has_key over " << kKeys << " lines: " << scan_us
                                  << " us; 50 checks: " << checks_us << " us";
    SVKT_NOTE(kKeys << "-key file (" << text.size() << " bytes): file_has_key " << scan_us << " us, parse_public_keys "
                    << parse_us << " us, 50 x ed25519_key_usable " << checks_us << " us");
}

// ---------------------------------------------------------------------------------------------------------------
// Small regular files
// ---------------------------------------------------------------------------------------------------------------

TEST(AuthFiles, ReadSmallRegularFile) {
    const fs::path d = temp_dir();
    std::string out, err;
    EXPECT_FALSE(auth::read_small_regular_file(utf8(d / "missing"), 100, out, &err));
    EXPECT_FALSE(err.empty());
    err.clear();
    EXPECT_FALSE(auth::read_small_regular_file(utf8(d), 100, out, &err)) << "a directory";
    EXPECT_FALSE(err.empty());
    EXPECT_FALSE(auth::read_small_regular_file("", 100, out, nullptr));

    write_file(d / "ok", "hello\n");
    ASSERT_TRUE(auth::read_small_regular_file(utf8(d / "ok"), 100, out, &err)) << err;
    EXPECT_EQ(out, "hello\n");
    ASSERT_TRUE(auth::read_small_regular_file(utf8(d / "ok"), 6, out, &err)) << "exactly the limit: " << err;
    EXPECT_EQ(out, "hello\n");
    out = "stale";
    err.clear();
    EXPECT_FALSE(auth::read_small_regular_file(utf8(d / "ok"), 5, out, &err)) << "larger: refused, not cut";
    EXPECT_TRUE(out.empty());
    EXPECT_NE(err.find("larger"), std::string::npos) << err;
    write_file(d / "empty", "");
    EXPECT_TRUE(auth::read_small_regular_file(utf8(d / "empty"), 0, out, &err)) << err;
    EXPECT_TRUE(out.empty());
    // A path with a character outside ASCII (UTF-8 in the API, UTF-16 for CreateFileW).
    const fs::path named = d / fs::path(std::u8string(u8"käy"));
    write_file(named, "x");
    EXPECT_TRUE(auth::read_small_regular_file(utf8(named), 10, out, &err)) << err;
    EXPECT_EQ(out, "x");
#if !defined(_WIN32)
    // A FIFO without a writer: refused at once, never blocks.
    const fs::path fifo = d / "fifo";
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    const auto t0 = std::chrono::steady_clock::now();
    err.clear();
    EXPECT_FALSE(auth::read_small_regular_file(utf8(fifo), 100, out, &err));
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(5));  // hang guard
    EXPECT_NE(err.find("regular"), std::string::npos) << err;
    EXPECT_FALSE(auth::read_small_regular_file("/dev/zero", 100, out, &err)) << "a device";
#endif
    std::error_code ec;
    fs::remove_all(d, ec);
}

// ---------------------------------------------------------------------------------------------------------------
// base64, digests, UTF-8, wiping, random
// ---------------------------------------------------------------------------------------------------------------

TEST(AuthBase64, Rfc4648VectorsAndRoundTrip) {
    const std::pair<const char*, const char*> v[] = {{"", ""},
                                                     {"f", "Zg=="},
                                                     {"fo", "Zm8="},
                                                     {"foo", "Zm9v"},
                                                     {"foob", "Zm9vYg=="},
                                                     {"fooba", "Zm9vYmE="},
                                                     {"foobar", "Zm9vYmFy"}};
    for (const auto& [plain, enc] : v) {
        EXPECT_EQ(auth::base64_encode(reinterpret_cast<const uint8_t*>(plain), std::strlen(plain)), enc);
        std::vector<uint8_t> out;
        ASSERT_TRUE(auth::base64_decode(enc, out)) << enc;
        EXPECT_EQ(std::string(out.begin(), out.end()), plain);
    }
    std::vector<uint8_t> all;
    for (int i = 0; i < 256; ++i) all.push_back(static_cast<uint8_t>(i));
    for (size_t n = 0; n <= all.size(); n += 7) {
        std::vector<uint8_t> out;
        ASSERT_TRUE(auth::base64_decode(auth::base64_encode(all.data(), n), out));
        EXPECT_EQ(out, std::vector<uint8_t>(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(n)));
    }
}

TEST(AuthBase64, Strict) {
    std::vector<uint8_t> out{1, 2, 3};
    for (const char* bad : {"Zg", "Zg=", "Zm9", "Zm9vY", "Z===", "====", "Zg==Zg==", "Zm=v", "Zm9v\n", " Zm9v", "Zm9v ",
                            "Zm-v", "Zm_v", "Zh==", "Zm9=", "Zm8=Zm9v", "Zg\r\n=="}) {
        EXPECT_FALSE(auth::base64_decode(bad, out)) << bad;
        EXPECT_TRUE(out.empty()) << bad;
    }
}

TEST(AuthDigest, Sha512AndConstantTimeCompare) {
    const auth::Digest64 abc = auth::digest("abc");
    EXPECT_EQ(to_hex(abc.data(), abc.size()),
              "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
              "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    const auth::Digest64 empty = auth::digest("");
    EXPECT_EQ(to_hex(empty.data(), empty.size()),
              "cf83e1357eefb8bdf1542850d66d8007d620e4050b5715dc83f4a921d36ce9ce"
              "47d0d13c5d85f2b0ff8318d2877eec2f63b931bd47417a81a538327af927da3e");
    EXPECT_TRUE(auth::equal_digest(auth::digest("secret"), auth::digest("secret")));
    EXPECT_FALSE(auth::equal_digest(auth::digest("secret"), auth::digest("secreT")));
    EXPECT_FALSE(auth::equal_digest(auth::digest("a"), auth::digest("aa")));
    EXPECT_FALSE(auth::equal_digest(auth::digest(""), auth::digest(std::string(1, '\0'))));
    EXPECT_TRUE(auth::equal_digest(auth::digest(""), auth::digest(std::string())));
}

TEST(AuthUtf8, Strict) {
    EXPECT_TRUE(auth::valid_utf8(""));
    EXPECT_TRUE(auth::valid_utf8("plain ASCII ~"));
    EXPECT_TRUE(auth::valid_utf8("\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80"));  // U+00E4, U+20AC, U+1F600
    EXPECT_TRUE(auth::valid_utf8("\xF4\x8F\xBF\xBF"));                      // U+10FFFF
    EXPECT_TRUE(auth::valid_utf8("\xED\x9F\xBF\xEE\x80\x80"));              // U+D7FF, U+E000
    EXPECT_TRUE(auth::valid_utf8("\xC2\x80\xE0\xA0\x80\xF0\x90\x80\x80"));  // smallest 2-, 3-, 4-byte forms
    for (const std::string& bad : {
             std::string("a\0b", 3),           // U+0000
             std::string("\xC0\x80"),          // overlong U+0000
             std::string("\xC1\xBF"),          // overlong
             std::string("\xE0\x9F\xBF"),      // overlong 3-byte
             std::string("\xF0\x8F\xBF\xBF"),  // overlong 4-byte
             std::string("\xED\xA0\x80"),      // U+D800 (surrogate)
             std::string("\xED\xBF\xBF"),      // U+DFFF
             std::string("\xF4\x90\x80\x80"),  // U+110000
             std::string("\xF5\x80\x80\x80"),
             std::string("\xFF"),
             std::string("\x80"),      // invalid lead bytes
             std::string("\xE2\x82"),  // truncated
             std::string("ok\xC3"),    // truncated at the end
             std::string("\xC3\x28"),  // bad continuation
         }) {
        EXPECT_FALSE(auth::valid_utf8(bad)) << to_hex(reinterpret_cast<const uint8_t*>(bad.data()), bad.size());
    }
}

TEST(AuthWipe, StringAndBuffer) {
    std::string s = "a long secret that does not fit the small string buffer";
    s = "short";  // the earlier, longer bytes are still in the buffer
    auth::wipe(s);
    EXPECT_TRUE(s.empty());
    for (size_t i = 0; i < s.capacity(); ++i) EXPECT_EQ(s.data()[i], '\0') << i;
    uint8_t b[16];
    std::memset(b, 0xAB, sizeof b);
    auth::wipe(b, sizeof b);
    for (uint8_t x : b) EXPECT_EQ(x, 0);
    auth::wipe(nullptr, 0);
}

TEST(AuthRandom, OkAndDifferent) {
    uint8_t a[32] = {}, b[32] = {};
    ASSERT_EQ(auth::random_bytes(a, sizeof a), auth::Rng::Ok);
    ASSERT_EQ(auth::random_bytes(b, sizeof b), auth::Rng::Ok);
    EXPECT_NE(std::memcmp(a, b, sizeof a), 0);
    const uint8_t zero[32] = {};
    EXPECT_NE(std::memcmp(a, zero, sizeof a), 0);
    EXPECT_EQ(auth::random_bytes(a, 0), auth::Rng::Ok);
    std::vector<uint8_t> big(100000);
    EXPECT_EQ(auth::random_bytes(big.data(), big.size()), auth::Rng::Ok);
}
