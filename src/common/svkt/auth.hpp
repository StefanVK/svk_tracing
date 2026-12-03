// Shared helpers of the optional consumer authentication (PROTOCOL 3.3): the OS random source, SHA-512 digests
// with a constant-time comparison, a strict UTF-8 check, Ed25519 (Monocypher 4.0.2, vendored in
// third_party/monocypher and compiled in namespace svkt_mc), OpenSSH public key lines and authorized_keys text,
// base64 and a reader for small regular files that never blocks on a FIFO or device.
// Compiled into both libraries (svkt and svkt_reader); only auth.cpp includes the Monocypher headers.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace svkt::auth {

using Key32 = std::array<uint8_t, 32>;
using Sig64 = std::array<uint8_t, 64>;
using Digest64 = std::array<uint8_t, 64>;

// OS CSPRNG (Windows: RtlGenRandom; Linux: getrandom(GRND_NONBLOCK), /dev/urandom on kernels without it). Never
// blocks: NotReady = the kernel's pool is not initialised yet (early boot), Unavailable = any other failure. On
// anything but Ok the buffer content is unspecified and must not be used.
enum class Rng { Ok, NotReady, Unavailable };
Rng random_bytes(void* out, size_t n) noexcept;

Digest64 digest(std::string_view s) noexcept;                      // SHA-512
bool equal_digest(const Digest64& a, const Digest64& b) noexcept;  // constant time
void wipe(void* p, size_t n) noexcept;                             // not optimised away
void wipe(std::string& s) noexcept;  // wipes every byte of the buffer (up to the capacity), then clear()
// Strict UTF-8: no overlong forms, no surrogates, at most U+10FFFF, no truncated sequence; also false for U+0000.
bool valid_utf8(std::string_view s) noexcept;

// M = kAuthContext (20 bytes, with its 0x00) . producer nonce (32) . consumer nonce (32).
std::array<uint8_t, 84> signed_message(const uint8_t producer_nonce[32], const uint8_t consumer_nonce[32]) noexcept;
// PROTOCOL 3.3 verification rule, steps 2-4 (S < L, R decodes, cofactored equation); the caller has checked that
// public_key is in its allowed set (step 1). msg may be null when n is 0.
bool ed25519_verify(const Key32& public_key, const uint8_t* msg, size_t n, const Sig64& sig) noexcept;
// The 32 bytes decode to a curve point, are its canonical encoding (y < p) and the point is not of small order.
bool ed25519_key_usable(const Key32& public_key) noexcept;
// RFC 8032 key derivation and signing from the 32-byte seed. The caller's seed is left unchanged (the copies made
// here are wiped).
void ed25519_public_key(const Key32& seed, Key32& public_key) noexcept;
void ed25519_sign(const Key32& seed, const uint8_t* msg, size_t n, Sig64& sig) noexcept;

// Exactly "ssh-ed25519 <base64> [comment]" (blanks around it are ignored; no options). False for anything else,
// also for a blob that is not the 51-byte ssh-ed25519 blob or a key that is not usable.
bool parse_public_key_line(std::string_view line, Key32& out, std::string* comment = nullptr);
std::string format_public_key_line(const Key32& key, std::string_view comment);
// authorized_keys text (PROTOCOL 3.3 / design section 4): every unrestricted, usable ssh-ed25519 key is appended to
// out. Lines with another key type count as `other`, lines with options (anything else in field 1) as
// `with_options`, ssh-ed25519 lines with a bad blob or an unusable key as `bad`. counts may be null.
struct KeyFileCounts {
    size_t other = 0, with_options = 0, bad = 0;
};
void parse_public_keys(std::string_view text, std::vector<Key32>& out, KeyFileCounts* counts = nullptr);
// Whether parse_public_keys(text) would return key, decided from the bytes: the strict base64 decode is canonical,
// so a line holds the key exactly when its base64 field equals the encoding of the key's blob. Every line costs a
// string comparison; ed25519_key_usable runs at most once, for a line that matches. For the producer's key check
// at each attempt, which an unauthenticated peer can trigger at no budget when the key is not allowed (design 2.6):
// parsing every key there would cost two scalar multiplications per line of the file.
bool file_has_key(std::string_view text, const Key32& key);

// Reads a regular file of at most max_bytes (UTF-8 path) without blocking on FIFOs or devices. A larger file is
// refused, never cut. On false, out is empty and *err (if not null) says why.
bool read_small_regular_file(const std::string& utf8_path, size_t max_bytes, std::string& out, std::string* err);

std::string base64_encode(const uint8_t* p, size_t n);
// Strict: the standard alphabet, length a multiple of 4, '=' padding only at the end, unused bits zero, no
// whitespace. On false, out is empty.
bool base64_decode(std::string_view s, std::vector<uint8_t>& out);

}  // namespace svkt::auth
