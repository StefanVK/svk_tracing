// SVKT viewer: the authentication prompt, a modal that asks for the credentials of a producer that requires
// authentication (PROTOCOL 3.3), and the viewer's command-line options for credentials.
//
// The App opens it for a live session that ended because credentials were missing or refused (App::draw_dialogs);
// it shows only the fields of the methods the producer offered. Passwords and tokens stay in memory: the entered
// values go to the App's per-endpoint store, never to the settings file or the log, and the prompt's own buffers
// (and Dear ImGui's copies of the text being edited) are wiped when it closes.
#pragma once

#include <svkt/reader/auth.hpp>
#include <svkt/reader/connection.hpp>

#include <cstdint>
#include <string>
#include <string_view>

namespace svkt::viewer {

// --auth-user NAME and --auth-key FILE (argv[i]) into o. 1: it was one of them (i is now its value's index); 0: it
// was not; -1: its value is missing.
int parse_auth_arg(int argc, char** argv, int& i, reader::AuthOptions& o);

// True when the endpoint's peer is not this machine: not an ssh:// endpoint (the tunnel's end is local) and not a
// loopback address or "localhost". A password or token sent there travels in clear (the reader then only sends it
// with AuthOptions::allow_cleartext_network). Host names are not resolved: a name is taken as a network peer.
bool endpoint_is_network(const std::string& endpoint);

class AuthPrompt {
public:
    struct Request {
        std::string endpoint;  // as Connection::endpoint()
        std::string process;   // process name of the producer's discovery row ("": not known)
        uint32_t pid = 0;      // its pid (0: not known)
        bool row = false;      // a discovery row showed the endpoint (process, pid and instance_id are its)
        uint64_t instance_id = 0;
        uint32_t offered = 0;  // AuthStatus::offered: bit m = method id m; one group of fields per known method
        reader::AuthOutcome outcome = reader::AuthOutcome::NoCredentials;  // why it asks (the reason line)
        bool automatic = false;      // AuthStatus::automatic: only the default key file was refused
        bool network = false;        // endpoint_is_network: the checkbox for sending in clear
        reader::AuthOptions values;  // the prefilled fields (user name, password, token, key file, cleartext)
        // ConnectionStatus::error when a credential that was set could not be used (AuthStatus::credential_unusable:
        // e.g. "key file ... does not exist"); shown under the reason line. "" otherwise.
        std::string error;
        // The stored credentials were entered for (its discovery row) or accepted by another process on this endpoint
        // (pid accepted_pid, 0: not known), so their password or token was not sent by itself (App::auth_for).
        bool other_process = false;
        uint32_t accepted_pid = 0;
        // The stored password or token went to the connection made when they were confirmed (no discovery row to
        // bind them to) and no producer has accepted them yet, so they were not sent by themselves (App::auth_for).
        bool not_accepted = false;
    };
    enum class Result { None, Connect, Cancel };
    enum class Field { User, Password, Token, KeyFile };

    AuthPrompt() = default;
    ~AuthPrompt() { wipe_buffers(); }
    AuthPrompt(const AuthPrompt&) = delete;
    AuthPrompt& operator=(const AuthPrompt&) = delete;

    // Opens it (shown from the next draw()). Replaces a request still open.
    void open(Request r);
    bool is_open() const { return open_ || request_open_; }
    const Request& request() const { return req_; }
    // Draws the modal while open (from App::draw_dialogs). Connect or Cancel once, when the user chose; then the
    // entered values are in take_values().
    Result draw();
    // The values entered for Connect (moved out: the prompt keeps no copy). method is 0 (automatic).
    reader::AuthOptions take_values();

    // The line under the title: why it asks.
    const char* reason() const;
    // Which fields it shows, and their text (tests).
    bool shows(Field f) const;
    std::string text(Field f) const;
    // Sets a field's text (tests). Only for a field that does not have the keyboard: Dear ImGui keeps its own copy
    // of the one being edited and writes that back.
    void set_text(Field f, std::string_view s);
    bool cleartext_allowed() const { return allow_cleartext_; }
    void set_cleartext_allowed(bool v) { allow_cleartext_ = v; }
    // As the Connect / Cancel buttons: done at the next draw() (tests).
    void press_connect() { press_ = Result::Connect; }
    void press_cancel() { press_ = Result::Cancel; }

private:
    char* buffer(Field f, size_t& cap);
    void wipe_buffers();
    void close(Result r);

    Request req_;
    bool open_ = false, request_open_ = false, appearing_ = false;
    Result press_ = Result::None;
    bool allow_cleartext_ = false;
    reader::AuthOptions result_;
    // Field buffers, one byte more than the protocol's limits (proto::kMaxAuth*Bytes): a longer value cannot be typed.
    char user_[257] = "";
    char password_[1025] = "";
    char token_[4097] = "";
    char key_file_[1024] = "";
};

}  // namespace svkt::viewer
