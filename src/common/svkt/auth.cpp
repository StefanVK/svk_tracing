// Shared authentication helpers (auth.hpp). Compiled into svkt and svkt_reader with each target's flags.
#include "svkt/auth.hpp"

#include "svkt/protocol.hpp"

#include <cerrno>
#include <cstring>
#include <limits>

#if defined(_WIN32)
#include <windows.h>
// RtlGenRandom (advapi32, which both libraries link): the CRT's rand_s uses it; declared by hand because its
// header (ntsecapi.h) only offers it as a macro. Avoids bcrypt.lib on every application's link line.
extern "C" unsigned char __stdcall SystemFunction036(void* buffer, unsigned long length);
#else
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// Monocypher in its own namespace (third_party/monocypher/README.md): the same definition as the object library
// svkt_monocypher, so these declarations match its C++-mangled definitions.
#define MONOCYPHER_CPP_NAMESPACE svkt_mc
#include "monocypher.h"
#include "monocypher-ed25519.h"

namespace svkt::auth {

namespace mc = ::svkt_mc;

namespace {

constexpr char kKeyType[] = "ssh-ed25519";
constexpr size_t kKeyTypeLen = sizeof(kKeyType) - 1;
constexpr size_t kBlobSize = 4 + kKeyTypeLen + 4 + 32;  // 51

bool is_blank(char c) { return c == ' ' || c == '\t'; }

std::string_view trim(std::string_view s) {
    while (!s.empty() && (is_blank(s.front()) || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (is_blank(s.back()) || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// Splits off the run of non-blank characters at the start of s (after skipping blanks); s keeps the rest.
std::string_view next_field(std::string_view& s) {
    size_t i = 0;
    while (i < s.size() && is_blank(s[i])) ++i;
    size_t j = i;
    while (j < s.size() && !is_blank(s[j])) ++j;
    std::string_view f = s.substr(i, j - i);
    s.remove_prefix(j);
    return f;
}

uint32_t load_be32(const uint8_t* p) {
    return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | uint32_t{p[3]};
}

// base64 of the public key blob 00 00 00 0b "ssh-ed25519" 00 00 00 20 <32 bytes>, holding a usable key.
bool decode_key_blob(std::string_view b64, Key32& out) {
    std::vector<uint8_t> blob;
    if (!base64_decode(b64, blob) || blob.size() != kBlobSize) return false;
    const uint8_t* p = blob.data();
    if (load_be32(p) != kKeyTypeLen || std::memcmp(p + 4, kKeyType, kKeyTypeLen) != 0) return false;
    p += 4 + kKeyTypeLen;
    if (load_be32(p) != 32) return false;
    Key32 k;
    std::memcpy(k.data(), p + 4, 32);
    if (!ed25519_key_usable(k)) return false;
    out = k;
    return true;
}

// The base64 field of the key's line: the inverse of decode_key_blob without the usability check.
std::string key_blob_b64(const Key32& key) {
    uint8_t blob[kBlobSize];
    uint8_t* p = blob;
    const auto be32 = [&p](uint32_t v) {
        for (int s = 24; s >= 0; s -= 8) *p++ = static_cast<uint8_t>(v >> s);
    };
    be32(static_cast<uint32_t>(kKeyTypeLen));
    std::memcpy(p, kKeyType, kKeyTypeLen);
    p += kKeyTypeLen;
    be32(32);
    std::memcpy(p, key.data(), 32);
    return base64_encode(blob, sizeof blob);
}

// Key type names of OpenSSH other than ssh-ed25519 (authorized_keys field 1 that is a type, not options).
bool other_key_type(std::string_view f) {
    constexpr std::string_view kCert = "-cert-v01@openssh.com";
    if (f.size() > kCert.size() && f.substr(f.size() - kCert.size()) == kCert) return true;
    if (f == "ssh-rsa" || f == "ssh-dss" || f == "ssh-ed448") return true;
    return f.starts_with("ecdsa-sha2-") || f.starts_with("sk-");
}

int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

void set_err(std::string* err, std::string text) {
    if (err) *err = std::move(text);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Random source
// ---------------------------------------------------------------------------------------------------------------

Rng random_bytes(void* out, size_t n) noexcept {
    auto* p = static_cast<uint8_t*>(out);
#if defined(_WIN32)
    while (n > 0) {
        const unsigned long chunk = n > 0x10000 ? 0x10000ul : static_cast<unsigned long>(n);
        if (!SystemFunction036(p, chunk)) return Rng::Unavailable;
        p += chunk;
        n -= chunk;
    }
    return Rng::Ok;
#else
    while (n > 0) {
        const ssize_t r = getrandom(p, n, GRND_NONBLOCK);
        if (r > 0) {
            p += r;
            n -= static_cast<size_t>(r);
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) return Rng::NotReady;  // pool not initialised yet
        if (r < 0 && errno == ENOSYS) break;                 // kernel < 3.17: /dev/urandom below
        return Rng::Unavailable;
    }
    if (n == 0) return Rng::Ok;
    // On a kernel without getrandom /dev/urandom does not block.
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return Rng::Unavailable;
    while (n > 0) {
        const ssize_t r = ::read(fd, p, n);
        if (r > 0) {
            p += r;
            n -= static_cast<size_t>(r);
        } else if (!(r < 0 && errno == EINTR)) {
            ::close(fd);
            return Rng::Unavailable;
        }
    }
    ::close(fd);
    return Rng::Ok;
#endif
}

// ---------------------------------------------------------------------------------------------------------------
// Digests, wiping, UTF-8
// ---------------------------------------------------------------------------------------------------------------

Digest64 digest(std::string_view s) noexcept {
    Digest64 d{};
    static const uint8_t kEmpty = 0;
    const auto* p = s.empty() ? &kEmpty : reinterpret_cast<const uint8_t*>(s.data());
    mc::crypto_sha512(d.data(), p, s.size());
    return d;
}

bool equal_digest(const Digest64& a, const Digest64& b) noexcept {
    return mc::crypto_verify64(a.data(), b.data()) == 0;
}

void wipe(void* p, size_t n) noexcept {
    if (p && n) mc::crypto_wipe(p, n);
}

void wipe(std::string& s) noexcept {
    // Growing to the capacity never reallocates; it makes the bytes of an earlier, longer content addressable.
    s.resize(s.capacity());
    wipe(s.data(), s.size());
    s.clear();
}

bool valid_utf8(std::string_view s) noexcept {
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const unsigned c = static_cast<uint8_t>(s[i]);
        if (c == 0) return false;
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0, min = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
            cp = c & 0x1F;
            min = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
            min = 0x800;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
            cp = c & 0x07;
            min = 0x10000;
        } else {
            return false;  // continuation byte, C0 / C1 (always overlong), F5..FF
        }
        if (n - i < len) return false;
        for (size_t k = 1; k < len; ++k) {
            const unsigned cc = static_cast<uint8_t>(s[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += len;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Ed25519
// ---------------------------------------------------------------------------------------------------------------

std::array<uint8_t, 84> signed_message(const uint8_t producer_nonce[32], const uint8_t consumer_nonce[32]) noexcept {
    static_assert(proto::kAuthSignedMessageSize == 84 && proto::kAuthNonceSize == 32);
    std::array<uint8_t, 84> m{};
    std::memcpy(m.data(), proto::kAuthContext, proto::kAuthContextSize);
    std::memcpy(m.data() + proto::kAuthContextSize, producer_nonce, 32);
    std::memcpy(m.data() + proto::kAuthContextSize + 32, consumer_nonce, 32);
    return m;
}

bool ed25519_verify(const Key32& public_key, const uint8_t* msg, size_t n, const Sig64& sig) noexcept {
    static const uint8_t kEmpty = 0;
    if (!msg) {
        if (n) return false;
        msg = &kEmpty;
    }
    // crypto_ed25519_check: k = SHA-512(R . A . M) mod L, then crypto_eddsa_check_equation refuses S >= L and an R
    // or A that does not decode, and accepts iff [8]([S]B - [k]A - R) is the identity (third_party/monocypher).
    return mc::crypto_ed25519_check(sig.data(), public_key.data(), msg, n) == 0;
}

bool ed25519_key_usable(const Key32& public_key) noexcept {
    // Canonical: y (the 32 bytes without the top bit) < p = 2^255 - 19, i.e. not ED..EC FF..FF 7F..FF.
    const uint8_t* a = public_key.data();
    bool all_ff = true;
    for (int i = 1; i <= 30; ++i) all_ff = all_ff && a[i] == 0xFF;
    if (a[0] >= 0xED && all_ff && (a[31] & 0x7F) == 0x7F) return false;
    // Two probes of the verification equation with R = identity (01 00..00) and S = 0, which both decode / pass:
    //   h = 0: [8]([0]B - [0]A - R) is always the identity, so the result is 0 iff A decodes;
    //   h = 1: [8](-A) is the identity iff A has small order (order 1, 2, 4 or 8).
    uint8_t sig[64] = {};
    sig[0] = 1;
    uint8_t h[32] = {};
    if (mc::crypto_eddsa_check_equation(sig, a, h) != 0) return false;  // does not decode
    h[0] = 1;
    return mc::crypto_eddsa_check_equation(sig, a, h) != 0;  // 0 = small order
}

void ed25519_public_key(const Key32& seed, Key32& public_key) noexcept {
    uint8_t s[32];
    uint8_t sk[64];
    std::memcpy(s, seed.data(), 32);
    mc::crypto_ed25519_key_pair(sk, public_key.data(), s);  // wipes s
    mc::crypto_wipe(sk, sizeof sk);
}

void ed25519_sign(const Key32& seed, const uint8_t* msg, size_t n, Sig64& sig) noexcept {
    static const uint8_t kEmpty = 0;
    if (!msg) {
        msg = &kEmpty;
        n = 0;
    }
    uint8_t s[32];
    uint8_t sk[64];  // seed . public key
    uint8_t pk[32];
    std::memcpy(s, seed.data(), 32);
    mc::crypto_ed25519_key_pair(sk, pk, s);  // wipes s
    mc::crypto_ed25519_sign(sig.data(), sk, msg, n);
    mc::crypto_wipe(sk, sizeof sk);
}

// ---------------------------------------------------------------------------------------------------------------
// OpenSSH public keys
// ---------------------------------------------------------------------------------------------------------------

bool parse_public_key_line(std::string_view line, Key32& out, std::string* comment) {
    std::string_view rest = trim(line);
    if (rest.find_first_of("\r\n") != std::string_view::npos || rest.find('\0') != std::string_view::npos) {
        return false;
    }
    if (next_field(rest) != kKeyType) return false;
    const std::string_view b64 = next_field(rest);
    if (b64.empty()) return false;
    Key32 k;
    if (!decode_key_blob(b64, k)) return false;
    out = k;
    if (comment) {
        while (!rest.empty() && is_blank(rest.front())) rest.remove_prefix(1);
        comment->assign(rest);
    }
    return true;
}

std::string format_public_key_line(const Key32& key, std::string_view comment) {
    std::string line = std::string(kKeyType) + " " + key_blob_b64(key);
    if (!comment.empty()) {
        line += ' ';
        line += comment;
    }
    return line;
}

void parse_public_keys(std::string_view text, std::vector<Key32>& out, KeyFileCounts* counts) {
    KeyFileCounts c;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        while (!line.empty() && is_blank(line.front())) line.remove_prefix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::string_view type = next_field(line);
        if (type == kKeyType) {
            Key32 k;
            if (decode_key_blob(next_field(line), k)) {
                out.push_back(k);
            } else {
                ++c.bad;
            }
        } else if (other_key_type(type)) {
            ++c.other;
        } else {
            // Options (command="...", from=, restrict, cert-authority, ...): the whole line is skipped. sshd would
            // restrict such a key and SVKT cannot honour the restriction (fail closed), so no quoting is parsed.
            ++c.with_options;
        }
    }
    if (counts) *counts = c;
}

bool file_has_key(std::string_view text, const Key32& key) {
    // The same line grammar as parse_public_keys; only the comparison differs. base64_decode is strict (one
    // encoding per byte string), so field 2 decodes to this key's blob exactly when it equals want.
    const std::string want = key_blob_b64(key);
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        while (!line.empty() && is_blank(line.front())) line.remove_prefix(1);
        if (line.empty() || line.front() == '#') continue;
        if (next_field(line) == kKeyType && next_field(line) == want) return ed25519_key_usable(key);
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------------------------------------------

bool read_small_regular_file(const std::string& utf8_path, size_t max_bytes, std::string& out, std::string* err) {
    out.clear();
    if (utf8_path.empty()) {
        set_err(err, "empty path");
        return false;
    }
#if defined(_WIN32)
    if (utf8_path.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        set_err(err, "path too long");
        return false;
    }
    const int len = static_cast<int>(utf8_path.size());
    const int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path.data(), len, nullptr, 0);
    if (wn <= 0) {
        set_err(err, "path is not valid UTF-8");
        return false;
    }
    std::wstring wpath(static_cast<size_t>(wn), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8_path.data(), len, wpath.data(), wn);
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
            set_err(err, "no such file");
        } else if (e == ERROR_ACCESS_DENIED) {
            // Also what CreateFileW says for a directory (opened only with FILE_FLAG_BACKUP_SEMANTICS).
            set_err(err, "cannot open (access denied, or a directory)");
        } else {
            set_err(err, "cannot open (error " + std::to_string(e) + ")");
        }
        return false;
    }
    bool ok = false;
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        set_err(err, "not a regular file");
    } else if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > max_bytes) {
        set_err(err, "larger than " + std::to_string(max_bytes) + " bytes");
    } else {
        // Read at most max_bytes + 1: a file that grew meanwhile is refused, not cut.
        out.resize(max_bytes + 1);
        size_t got = 0;
        ok = true;
        while (got < out.size()) {
            const size_t want = out.size() - got;
            DWORD n = 0;
            if (!ReadFile(h, out.data() + got, want > 0x100000 ? 0x100000u : static_cast<DWORD>(want), &n, nullptr)) {
                set_err(err, "read error");
                ok = false;
                break;
            }
            if (n == 0) break;
            got += n;
        }
        if (ok && got > max_bytes) {
            set_err(err, "larger than " + std::to_string(max_bytes) + " bytes");
            ok = false;
        }
        out.resize(ok ? got : 0);
    }
    CloseHandle(h);
    return ok;
#else
    // O_NONBLOCK: opening a FIFO without a writer, or a device, must not block; fstat then refuses it.
    const int fd = ::open(utf8_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        const int e = errno;
        set_err(err, e == ENOENT ? std::string("no such file") : "cannot open (errno " + std::to_string(e) + ")");
        return false;
    }
    bool ok = false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        set_err(err, "not a regular file");
    } else if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
        set_err(err, "larger than " + std::to_string(max_bytes) + " bytes");
    } else {
        out.resize(max_bytes + 1);
        size_t got = 0;
        ok = true;
        while (got < out.size()) {
            const ssize_t n = ::read(fd, out.data() + got, out.size() - got);
            if (n > 0) {
                got += static_cast<size_t>(n);
            } else if (n == 0) {
                break;
            } else if (errno != EINTR) {
                set_err(err, "read error");
                ok = false;
                break;
            }
        }
        if (ok && got > max_bytes) {
            set_err(err, "larger than " + std::to_string(max_bytes) + " bytes");
            ok = false;
        }
        out.resize(ok ? got : 0);
    }
    ::close(fd);
    return ok;
#endif
}

// ---------------------------------------------------------------------------------------------------------------
// base64
// ---------------------------------------------------------------------------------------------------------------

std::string base64_encode(const uint8_t* p, size_t n) {
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string s;
    s.reserve((n + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        const uint32_t v = (uint32_t{p[i]} << 16) | (uint32_t{p[i + 1]} << 8) | uint32_t{p[i + 2]};
        s += kAlphabet[(v >> 18) & 63];
        s += kAlphabet[(v >> 12) & 63];
        s += kAlphabet[(v >> 6) & 63];
        s += kAlphabet[v & 63];
    }
    if (n - i == 1) {
        const uint32_t v = uint32_t{p[i]} << 16;
        s += kAlphabet[(v >> 18) & 63];
        s += kAlphabet[(v >> 12) & 63];
        s += "==";
    } else if (n - i == 2) {
        const uint32_t v = (uint32_t{p[i]} << 16) | (uint32_t{p[i + 1]} << 8);
        s += kAlphabet[(v >> 18) & 63];
        s += kAlphabet[(v >> 12) & 63];
        s += kAlphabet[(v >> 6) & 63];
        s += '=';
    }
    return s;
}

bool base64_decode(std::string_view s, std::vector<uint8_t>& out) {
    out.clear();
    if (s.size() % 4 != 0) return false;
    size_t pad = 0;
    if (!s.empty() && s.back() == '=') pad = s[s.size() - 2] == '=' ? 2 : 1;
    out.reserve(s.size() / 4 * 3);
    for (size_t i = 0; i < s.size(); i += 4) {
        const bool last = i + 4 == s.size();
        const size_t data_chars = last ? 4 - pad : 4;
        uint32_t v = 0;
        for (size_t k = 0; k < 4; ++k) {
            int d = 0;
            if (k < data_chars) {
                d = b64_value(s[i + k]);
                if (d < 0) {
                    out.clear();
                    return false;
                }
            }
            v = (v << 6) | static_cast<uint32_t>(d);
        }
        // Unused bits of the last data character must be zero (the canonical encoding).
        if ((data_chars == 3 && (v & 0xFF) != 0) || (data_chars == 2 && (v & 0xFFFF) != 0)) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<uint8_t>(v >> 16));
        if (data_chars >= 3) out.push_back(static_cast<uint8_t>(v >> 8));
        if (data_chars == 4) out.push_back(static_cast<uint8_t>(v));
    }
    return true;
}

}  // namespace svkt::auth
