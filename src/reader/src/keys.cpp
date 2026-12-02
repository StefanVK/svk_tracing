// OpenSSH private key loader of the key method, the default key file and the environment's credentials (design of
// the consumer authentication, section 4; PROTOCOL 3.3).
#include <svkt/reader/auth.hpp>
#include <svkt/reader/platform.hpp>

#include <svkt/protocol.hpp>

#include <array>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace svkt::reader {

namespace {

constexpr std::string_view kBegin = "-----BEGIN OPENSSH PRIVATE KEY-----";
constexpr std::string_view kEnd = "-----END OPENSSH PRIVATE KEY-----";
constexpr std::string_view kMagic{"openssh-key-v1\0", 15};
constexpr std::string_view kKeyType = "ssh-ed25519";
constexpr size_t kBlockSize = 8;  // the "none" cipher's block size: the private section is padded to it

// Wipes a byte vector's contents (up to its capacity) when it goes out of scope.
struct WipeOnExit {
    std::vector<uint8_t>& v;
    ~WipeOnExit() {
        v.resize(v.capacity());
        auth::wipe(v.data(), v.size());
    }
};
struct WipeStringOnExit {
    std::string& s;
    ~WipeStringOnExit() { auth::wipe(s); }
};

// Big-endian SSH wire reader with bounds checks (RFC 4251 5: uint32, string = uint32 length + bytes).
class SshReader {
public:
    SshReader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    bool u32(uint32_t& v) {
        if (n_ - pos_ < 4) return false;
        v = (uint32_t(p_[pos_]) << 24) | (uint32_t(p_[pos_ + 1]) << 16) | (uint32_t(p_[pos_ + 2]) << 8) |
            uint32_t(p_[pos_ + 3]);
        pos_ += 4;
        return true;
    }
    bool string(const uint8_t*& s, size_t& len) {
        uint32_t l = 0;
        if (!u32(l) || n_ - pos_ < l) return false;
        s = p_ + pos_;
        len = l;
        pos_ += l;
        return true;
    }
    bool string(std::string_view& s) {
        const uint8_t* p = nullptr;
        size_t len = 0;
        if (!string(p, len)) return false;
        s = std::string_view(reinterpret_cast<const char*>(p), len);
        return true;
    }
    size_t remaining() const { return n_ - pos_; }
    const uint8_t* data() const { return p_ + pos_; }

private:
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
};

std::string_view strip_line(std::string_view l) {
    while (!l.empty() && (l.back() == '\r' || l.back() == ' ' || l.back() == '\t')) l.remove_suffix(1);
    while (!l.empty() && (l.front() == ' ' || l.front() == '\t')) l.remove_prefix(1);
    return l;
}

// The 51-byte public key blob of 3.2: string "ssh-ed25519" . string key (32).
bool ed25519_blob(std::string_view blob, auth::Key32& key) {
    SshReader r(reinterpret_cast<const uint8_t*>(blob.data()), blob.size());
    std::string_view type;
    const uint8_t* k = nullptr;
    size_t kl = 0;
    if (!r.string(type) || type != kKeyType || !r.string(k, kl) || kl != key.size() || r.remaining() != 0) return false;
    std::memcpy(key.data(), k, key.size());
    return true;
}

}  // namespace

bool parse_private_key(std::string_view text, const std::string& path, KeyPair& out, std::string* err) {
    const auto fail = [&](const std::string& what) {
        if (err) *err = "key file " + path + " " + what;
        return false;
    };
    const auto malformed = [&] { return fail("is not an OpenSSH private key"); };
    // The armour: blank lines, the BEGIN line, base64 lines of any length (LF or CRLF), the END line.
    std::string b64;
    WipeStringOnExit wipe_b64{b64};
    b64.reserve(text.size());
    enum { Before, Inside, After } st = Before;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view line = strip_line(text.substr(0, nl));
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        if (st == Before) {
            if (line.empty()) continue;
            if (line == kBegin) {
                st = Inside;
                continue;
            }
            // Other PEM private keys: the legacy RSA / DSA / EC formats of older ssh-keygen versions.
            if (line == "-----BEGIN RSA PRIVATE KEY-----" || line == "-----BEGIN DSA PRIVATE KEY-----" ||
                line == "-----BEGIN EC PRIVATE KEY-----")
                return fail("is not an Ed25519 key");
            return malformed();
        }
        if (st == Inside) {
            if (line == kEnd) {
                st = After;
                continue;
            }
            b64.append(line.data(), line.size());
            continue;
        }
        if (!line.empty()) return malformed();  // (text after the END line)
    }
    if (st != After) return malformed();
    std::vector<uint8_t> bin;
    WipeOnExit wipe_bin{bin};
    if (!auth::base64_decode(b64, bin)) return malformed();
    if (bin.size() < kMagic.size() || std::memcmp(bin.data(), kMagic.data(), kMagic.size()) != 0) return malformed();
    SshReader r(bin.data() + kMagic.size(), bin.size() - kMagic.size());
    std::string_view cipher, kdf, kdfoptions, public_blob;
    const uint8_t* priv = nullptr;
    size_t priv_len = 0;
    uint32_t nkeys = 0;
    if (!r.string(cipher) || !r.string(kdf) || !r.string(kdfoptions) || !r.u32(nkeys) || nkeys != 1 ||
        !r.string(public_blob) || !r.string(priv, priv_len) || r.remaining() != 0)
        return malformed();
    {
        // The key type is in the clear also in an encrypted file: name that problem first.
        SshReader pb(reinterpret_cast<const uint8_t*>(public_blob.data()), public_blob.size());
        std::string_view type;
        if (!pb.string(type)) return malformed();
        if (type != kKeyType) return fail("is not an Ed25519 key");
    }
    if (cipher != "none") {
        // A new key for svkt, at the default key path: never another named file, which may be the user's ssh identity.
        // Also when the named file is the default one (ssh-keygen asks before overwriting it): without -f, ssh-keygen
        // would offer ~/.ssh/id_ed25519. Only without a default path is -f left out (ssh-keygen asks where to write).
        const std::string def = default_key_path();
        std::string cmd = "ssh-keygen -t ed25519 -N \"\"";
        if (!def.empty()) cmd += def.find_first_of(" \t") == std::string::npos ? " -f " + def : " -f \"" + def + "\"";
        return fail("is protected by a passphrase, which is not supported: create a key without one for svkt: " + cmd);
    }
    if (kdf != "none" || !kdfoptions.empty()) return malformed();
    auth::Key32 pub_blob_key{};
    if (!ed25519_blob(public_blob, pub_blob_key)) return malformed();
    // The private section: check . check . string type . string public (32) . string private (64 = seed . public) .
    // string comment . padding 01 02 03 ... to a multiple of the block size. ssh-keygen pads by less than a block;
    // OpenSSH reads padding of any length (some writers add a whole block), so only its bytes are checked.
    if (priv_len % kBlockSize != 0) return malformed();
    SshReader p(priv, priv_len);
    uint32_t check1 = 0, check2 = 0;
    std::string_view type, comment;
    const uint8_t *pk = nullptr, *sk = nullptr;
    size_t pk_len = 0, sk_len = 0;
    if (!p.u32(check1) || !p.u32(check2) || check1 != check2 || !p.string(type) || type != kKeyType ||
        !p.string(pk, pk_len) || pk_len != 32 || !p.string(sk, sk_len) || sk_len != 64 || !p.string(comment))
        return malformed();
    const size_t pad = p.remaining();
    for (size_t i = 0; i < pad; ++i)
        if (p.data()[i] != uint8_t(i + 1)) return malformed();
    KeyPair k;
    std::memcpy(k.seed.data(), sk, 32);
    auth::ed25519_public_key(k.seed, k.public_key);
    // Every stored copy of the public key equals the one derived from the seed.
    if (std::memcmp(k.public_key.data(), pub_blob_key.data(), 32) != 0 ||
        std::memcmp(k.public_key.data(), pk, 32) != 0 || std::memcmp(k.public_key.data(), sk + 32, 32) != 0)
        return malformed();
    k.comment.assign(comment.data(), comment.size());
    out = std::move(k);
    return true;
}

bool load_private_key(const std::string& path, KeyPair& out, std::string* err) {
    std::string text, why;
    WipeStringOnExit wipe_text{text};
    if (!auth::read_small_regular_file(path, kMaxPrivateKeyFileBytes, text, &why)) {
#ifdef _WIN32
        // (Before the conversion below, which throws here for a path that is not UTF-8. Elsewhere any bytes are a
        // path, and the conversion copies them.)
        if (!auth::valid_utf8(path)) {
            if (err) *err = "key file " + path + " cannot be read (not a valid UTF-8 path)";
            return false;
        }
#endif
        // A directory or a device is "not a regular file" also where opening it fails first (Windows).
        std::error_code ec;
        std::filesystem::file_status s;
        try {
            s = std::filesystem::status(std::filesystem::path(std::u8string(path.begin(), path.end())), ec);
        } catch (const std::exception&) {
            ec = std::make_error_code(std::errc::invalid_argument);  // (then only `why` tells)
        }
        if (err) {
            if (why == "no such file" || (!ec && s.type() == std::filesystem::file_type::not_found))
                *err = "key file " + path + " does not exist";
            else if ((!ec && s.type() != std::filesystem::file_type::regular) || why == "not a regular file" ||
                     why.rfind("larger than", 0) == 0)
                *err = "key file " + path + " is not a regular file of at most 16 KiB";
            else *err = "key file " + path + " cannot be read (" + why + ")";
        }
        return false;
    }
    return parse_private_key(text, path, out, err);
}

std::string default_key_path() {
    const std::string dir = config_directory();
    if (dir.empty()) return {};
#ifdef _WIN32
    return dir + "\\id_ed25519";
#else
    return dir + "/id_ed25519";
#endif
}

void auth_from_environment(AuthOptions& o) {
    const auto take = [](std::string& field, const char* name) {
        if (!field.empty()) return;
        field = environment_utf8(name);
    };
    take(o.username, "SVKT_AUTH_USER");
    take(o.password, "SVKT_AUTH_PASSWORD");
    take(o.token, "SVKT_AUTH_TOKEN");
    take(o.key_file, "SVKT_AUTH_KEY");
}

const char* auth_method_name(uint8_t method) {
    static const std::array<std::string, 256> names = [] {
        std::array<std::string, 256> n;
        for (size_t i = 0; i < n.size(); ++i) n[i] = "method " + std::to_string(i);
        n[uint8_t(proto::AuthMethod::Password)] = "password";
        n[uint8_t(proto::AuthMethod::Token)] = "token";
        n[uint8_t(proto::AuthMethod::Ed25519)] = "key";
        return n;
    }();
    return names[method].c_str();
}

std::string auth_methods_text(uint32_t offered) {
    std::string s;
    for (unsigned m = 1; m < 32; ++m) {
        if (!(offered & (1u << m))) continue;
        if (!s.empty()) s += ", ";
        s += auth_method_name(static_cast<uint8_t>(m));
    }
    return s;
}

}  // namespace svkt::reader
