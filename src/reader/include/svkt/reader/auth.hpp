// SVKT reader: credentials for producers that require authentication (PROTOCOL 3.3), and the OpenSSH private key
// loader of the key method.
//
// A Connection (connection.hpp) takes an AuthOptions in ConnectionOptions::auth and answers a producer's
// AuthRequest with one of the methods it offers: the key method first (key_file, else the default key file when
// use_default_keys is set), then token, then password; after a refusal it reconnects once per remaining method.
// Password and token are not sent to a peer that is not a loopback address unless allow_cleartext_network is set
// (they travel in clear; through an ssh:// endpoint the peer is the tunnel's loopback end). Secrets never go into
// an endpoint string, a log line or a status text.
#pragma once

#include <svkt/auth.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace svkt::reader {

struct AuthOptions {
    std::string username;           // password method: used when password is not empty
    std::string password;           // (UTF-8, at most proto::kMaxAuthPasswordBytes; user name kMaxAuthUserBytes)
    std::string token;              // token method: used when not empty (at most proto::kMaxAuthTokenBytes)
    std::string key_file;           // key method: this private key file (explicit: a file that cannot be loaded fails)
    bool use_default_keys = false;  // key method: else default_key_path() if it loads (the CLI and the viewer: true)
    uint8_t method = 0;             // 0 = automatic (key, token, password, with fallback); else only this AuthMethod
    bool allow_cleartext_network = false;  // send a password / token to a peer that is not a loopback address
};

// An Ed25519 key pair loaded from an OpenSSH private key file. The destructor wipes the seed.
struct KeyPair {
    auth::Key32 seed{};
    auth::Key32 public_key{};
    std::string comment;

    KeyPair() = default;
    KeyPair(const KeyPair&) = default;
    KeyPair& operator=(const KeyPair&) = default;
    KeyPair(KeyPair&&) = default;
    KeyPair& operator=(KeyPair&&) = default;
    ~KeyPair() { auth::wipe(seed.data(), seed.size()); }
};

inline constexpr size_t kMaxPrivateKeyFileBytes = 16u << 10;

// Loads an unencrypted OpenSSH "openssh-key-v1" ssh-ed25519 private key file (what `ssh-keygen -t ed25519 -N ""`
// writes; UTF-8 path, at most 16 KiB, never blocks on a FIFO or device). False with *err (naming the path) when the
// file is missing, not a regular file of at most 16 KiB, protected by a passphrase, not an Ed25519 key or not a
// well-formed OpenSSH private key (also when its stored public key does not match the seed), or (Windows) the path
// is not valid UTF-8; it does not throw for any path. Decoded buffers are wiped.
bool load_private_key(const std::string& path, KeyPair& out, std::string* err);
// The same for the file's text; `path` is used only in the messages (and compared with default_key_path() for the
// advice in the passphrase message).
bool parse_private_key(std::string_view text, const std::string& path, KeyPair& out, std::string* err);

// The default key file: config_directory() + "id_ed25519" (platform.hpp), "" when there is no configuration
// directory. Reads the environment at each call.
std::string default_key_path();
// SVKT_AUTH_USER, SVKT_AUTH_PASSWORD, SVKT_AUTH_TOKEN, SVKT_AUTH_KEY into o. Fields already set are kept, and so
// are fields whose variable is unset or empty.
void auth_from_environment(AuthOptions& o);
// "password", "token", "key", else "method N".
const char* auth_method_name(uint8_t method);
// The methods of a bit set (bit m = method id m) in id order: "password, key".
std::string auth_methods_text(uint32_t offered);

}  // namespace svkt::reader
