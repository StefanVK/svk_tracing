// Test helper: OpenSSH private key files ("openssh-key-v1", as `ssh-keygen -t ed25519 -N ""` writes them) built
// from a fixed seed, with switches for the malformed and unsupported variants the loader must refuse. No PEM private
// key is committed to the repository (secret scanners flag them): the tests write them at run time.
//
// Also EnvOverride, for the credentials and configuration directory those tests set in the environment.
#pragma once

#include <svkt/auth.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace svkt::test {

// An environment variable (UTF-8 value; empty = removed) for a scope and the child processes started in it, then
// restored to what it was before. (ScopedEnv removes it afterwards: wrong for APPDATA / HOME, which the process had.)
struct EnvOverride {
    std::string name;
    std::optional<std::string> old;
    EnvOverride(const char* n, const std::string& value) : name(n), old(get(n)) { set(&value); }
    ~EnvOverride() { set(old ? &*old : nullptr); }
    EnvOverride(const EnvOverride&) = delete;
    EnvOverride& operator=(const EnvOverride&) = delete;
#ifdef _WIN32
    // Wide, so that a value outside the ANSI code page (a temp path) arrives as it is.
    static std::wstring wide(const std::string& s) {
        return std::filesystem::path(std::u8string(s.begin(), s.end())).wstring();
    }
    static std::optional<std::string> get(const char* n) {
        const wchar_t* v = _wgetenv(wide(n).c_str());
        if (!v) return std::nullopt;
        const std::u8string u = std::filesystem::path(v).u8string();
        return std::string(u.begin(), u.end());
    }
    void set(const std::string* v) const { _wputenv_s(wide(name).c_str(), v ? wide(*v).c_str() : L""); }
#else
    static std::optional<std::string> get(const char* n) {
        const char* v = std::getenv(n);
        return v ? std::optional<std::string>(v) : std::nullopt;
    }
    void set(const std::string* v) const {
        if (v && !v->empty()) setenv(name.c_str(), v->c_str(), 1);
        else unsetenv(name.c_str());
    }
#endif
};

struct KeyFileSpec {
    std::string cipher = "none";  // "aes256-ctr" with kdf "bcrypt": an encrypted file
    std::string kdf = "none";
    std::vector<uint8_t> kdfoptions;
    uint32_t nkeys = 1;
    std::string key_type = "ssh-ed25519";  // in both blobs ("ssh-rsa": another key type)
    int wrong_public = 0;      // 1: the public blob, 2: the private section's public key, 3: the second half of the
                               // 64-byte private value holds another key
    uint32_t check2_xor = 0;   // != 0: the two check values differ
    bool bad_padding = false;  // every padding byte one too high (a whole block of them when none would be needed)
    // A whole block of padding 01..08 more than ssh-keygen writes (OpenSSH reads padding of any length; writers that
    // always pad, as PuTTYgen's export, add 8 bytes to a section that is already a multiple of 8). With a comment of
    // 5, 13, 21, ... bytes the section without padding is a multiple of 8: then this is the only padding.
    bool extra_padding_block = false;
    std::string comment = "test key";
    bool crlf = false;
    size_t line_length = 70;
};

inline svkt::auth::Key32 test_seed(uint8_t base = 0x11) {
    svkt::auth::Key32 s{};
    for (size_t i = 0; i < s.size(); ++i) s[i] = static_cast<uint8_t>(base + i * 7);
    return s;
}

namespace detail {
inline void put_u32(std::vector<uint8_t>& b, uint32_t v) {
    for (int sh = 24; sh >= 0; sh -= 8) b.push_back(static_cast<uint8_t>(v >> sh));
}
inline void put_string(std::vector<uint8_t>& b, const void* p, size_t n) {
    put_u32(b, static_cast<uint32_t>(n));
    const auto* c = static_cast<const uint8_t*>(p);
    b.insert(b.end(), c, c + n);
}
inline void put_string(std::vector<uint8_t>& b, std::string_view s) { put_string(b, s.data(), s.size()); }
}  // namespace detail

// The binary content (before base64 and the armour).
inline std::vector<uint8_t> openssh_key_binary(const svkt::auth::Key32& seed, const KeyFileSpec& spec = {}) {
    using detail::put_string;
    using detail::put_u32;
    svkt::auth::Key32 pub{};
    svkt::auth::ed25519_public_key(seed, pub);
    svkt::auth::Key32 other = pub;
    other[0] ^= 0x01;
    const auto blob = [&](const svkt::auth::Key32& k) {
        std::vector<uint8_t> b;
        put_string(b, spec.key_type);
        put_string(b, k.data(), k.size());
        return b;
    };
    std::vector<uint8_t> out;
    const std::string_view magic("openssh-key-v1\0", 15);
    out.insert(out.end(), magic.begin(), magic.end());
    put_string(out, spec.cipher);
    put_string(out, spec.kdf);
    put_string(out, spec.kdfoptions.data(), spec.kdfoptions.size());
    put_u32(out, spec.nkeys);
    const std::vector<uint8_t> pb = blob(spec.wrong_public == 1 ? other : pub);
    put_string(out, pb.data(), pb.size());
    std::vector<uint8_t> priv;
    put_u32(priv, 0x5EED1234u);
    put_u32(priv, 0x5EED1234u ^ spec.check2_xor);
    put_string(priv, spec.key_type);
    const svkt::auth::Key32& p2 = spec.wrong_public == 2 ? other : pub;
    put_string(priv, p2.data(), p2.size());
    std::vector<uint8_t> sk(seed.begin(), seed.end());
    const svkt::auth::Key32& p3 = spec.wrong_public == 3 ? other : pub;
    sk.insert(sk.end(), p3.begin(), p3.end());
    put_string(priv, sk.data(), sk.size());
    put_string(priv, spec.comment);
    size_t pad = (8 - priv.size() % 8) % 8;
    if (spec.extra_padding_block || (spec.bad_padding && pad == 0)) pad += 8;
    for (size_t i = 1; i <= pad; ++i) priv.push_back(static_cast<uint8_t>(spec.bad_padding ? i + 1 : i));
    put_string(out, priv.data(), priv.size());
    return out;
}

// The armoured text of a key file.
inline std::string openssh_key_text(const std::vector<uint8_t>& binary, bool crlf = false, size_t line_length = 70) {
    const std::string nl = crlf ? "\r\n" : "\n";
    const std::string b64 = svkt::auth::base64_encode(binary.data(), binary.size());
    std::string t = "-----BEGIN OPENSSH PRIVATE KEY-----" + nl;
    for (size_t i = 0; i < b64.size(); i += line_length) t += b64.substr(i, line_length) + nl;
    t += "-----END OPENSSH PRIVATE KEY-----" + nl;
    return t;
}

inline std::string openssh_key_file(const svkt::auth::Key32& seed, const KeyFileSpec& spec = {}) {
    return openssh_key_text(openssh_key_binary(seed, spec), spec.crlf, spec.line_length);
}

}  // namespace svkt::test
