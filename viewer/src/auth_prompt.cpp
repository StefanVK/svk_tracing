#include "auth_prompt.hpp"

#include "file_dialog.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // ImGuiInputTextState: Dear ImGui's copies of the text being edited
#include <svkt/auth.hpp>
#include <svkt/protocol.hpp>

#include <cstring>
#include <utility>

namespace svkt::viewer {

namespace {

constexpr const char* kPromptId = "###svkt_auth_prompt";

bool offers(uint32_t offered, proto::AuthMethod m) { return (offered >> unsigned(m)) & 1u; }

// Dear ImGui keeps the text of the field being edited (and of the one just left) in its own buffers until another
// field is edited: wiped with the prompt's. (Its undo buffer is not reachable from here; the secret fields have
// undo turned off, ImGuiInputTextFlags_NoUndoRedo.)
void wipe_imgui_text_state() {
    if (!ImGui::GetCurrentContext()) return;
    ImGuiContext& g = *ImGui::GetCurrentContext();
    auto wipe_vec = [](ImVector<char>& v) {
        if (v.Data) auth::wipe(v.Data, size_t(v.Capacity));
        v.resize(0);
    };
    ImGuiInputTextState& st = g.InputTextState;
    wipe_vec(st.TextA);
    wipe_vec(st.TextToRevertTo);
    wipe_vec(st.CallbackTextBackup);
    st.TextLen = 0;
    st.ID = 0;  // (the next field edited starts from its own buffer)
    wipe_vec(g.InputTextDeactivatedState.TextA);
    g.InputTextDeactivatedState.ID = 0;
}

}  // namespace

int parse_auth_arg(int argc, char** argv, int& i, reader::AuthOptions& o) {
    const char* a = argv[i];
    const bool user = std::strcmp(a, "--auth-user") == 0, key = std::strcmp(a, "--auth-key") == 0;
    if (!user && !key) return 0;
    if (i + 1 >= argc) return -1;
    (user ? o.username : o.key_file) = argv[++i];
    return 1;
}

bool endpoint_is_network(const std::string& endpoint) {
    reader::ConnectionOptions o;
    if (!reader::parse_endpoint(endpoint, o) || o.via_ssh) return false;
    if (o.host == "localhost") return false;
    return o.host.compare(0, 4, "127.") != 0;
}

void AuthPrompt::open(Request r) {
    wipe_buffers();
    req_ = std::move(r);
    FileDialog::copy_utf8(user_, sizeof(user_), req_.values.username);
    FileDialog::copy_utf8(password_, sizeof(password_), req_.values.password);
    FileDialog::copy_utf8(token_, sizeof(token_), req_.values.token);
    FileDialog::copy_utf8(key_file_, sizeof(key_file_), req_.values.key_file);
    allow_cleartext_ = req_.values.allow_cleartext_network;
    // The request keeps no secret: the fields hold them now.
    auth::wipe(req_.values.password);
    auth::wipe(req_.values.token);
    press_ = Result::None;
    request_open_ = true;
}

char* AuthPrompt::buffer(Field f, size_t& cap) {
    static_assert(sizeof(user_) == proto::kMaxAuthUserBytes + 1 &&
                  sizeof(password_) == proto::kMaxAuthPasswordBytes + 1 &&
                  sizeof(token_) == proto::kMaxAuthTokenBytes + 1);
    switch (f) {
        case Field::User: cap = sizeof(user_); return user_;
        case Field::Password: cap = sizeof(password_); return password_;
        case Field::Token: cap = sizeof(token_); return token_;
        case Field::KeyFile: break;
    }
    cap = sizeof(key_file_);
    return key_file_;
}

void AuthPrompt::wipe_buffers() {
    auth::wipe(user_, sizeof(user_));
    auth::wipe(password_, sizeof(password_));
    auth::wipe(token_, sizeof(token_));
    auth::wipe(key_file_, sizeof(key_file_));
}

bool AuthPrompt::shows(Field f) const {
    switch (f) {
        case Field::User:
        case Field::Password: return offers(req_.offered, proto::AuthMethod::Password);
        case Field::Token: return offers(req_.offered, proto::AuthMethod::Token);
        case Field::KeyFile: break;
    }
    return offers(req_.offered, proto::AuthMethod::Ed25519);
}

std::string AuthPrompt::text(Field f) const {
    size_t cap = 0;
    const char* p = const_cast<AuthPrompt*>(this)->buffer(f, cap);
    return std::string(p, strnlen(p, cap));
}

void AuthPrompt::set_text(Field f, std::string_view s) {
    size_t cap = 0;
    char* p = buffer(f, cap);
    auth::wipe(p, cap);
    FileDialog::copy_utf8(p, cap, std::string(s));
}

const char* AuthPrompt::reason() const {
    switch (req_.outcome) {
        case reader::AuthOutcome::Refused:
            return req_.automatic ? "The producer requires authentication." : "Authentication failed.";
        case reader::AuthOutcome::Unavailable: return "The producer could not check the credentials; try again.";
        default: break;
    }
    return "The producer requires authentication.";
}

reader::AuthOptions AuthPrompt::take_values() { return std::exchange(result_, reader::AuthOptions{}); }

void AuthPrompt::close(Result r) {
    if (r == Result::Connect) {
        result_ = reader::AuthOptions{};
        if (shows(Field::Password)) {
            result_.username = text(Field::User);
            result_.password = text(Field::Password);
        }
        if (shows(Field::Token)) result_.token = text(Field::Token);
        result_.key_file = shows(Field::KeyFile) ? text(Field::KeyFile) : req_.values.key_file;
        result_.use_default_keys = true;
        result_.allow_cleartext_network = req_.network && allow_cleartext_;
    }
    wipe_buffers();
    wipe_imgui_text_state();
    open_ = false;
    press_ = Result::None;
}

AuthPrompt::Result AuthPrompt::draw() {
    if (request_open_) {
        ImGui::OpenPopup(kPromptId);
        request_open_ = false;
        open_ = true;
        appearing_ = true;
    }
    if (!open_) return Result::None;
    const float fs = ImGui::GetFontSize();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.4f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    bool keep = true;
    const std::string title = "Authentication: " + req_.endpoint + kPromptId;
    if (!ImGui::BeginPopupModal(title.c_str(), &keep, ImGuiWindowFlags_AlwaysAutoResize)) {
        close(Result::Cancel);  // (closed from outside: its title bar's close button)
        return Result::Cancel;
    }
    const bool first = std::exchange(appearing_, false);
    // (The endpoint is in the title.)
    if (!req_.process.empty()) {
        ImGui::Text("%s", req_.process.c_str());
        if (req_.pid) {
            ImGui::SameLine();
            ImGui::TextDisabled("pid %u", req_.pid);
        }
    }
    ImGui::TextColored(ImVec4(1, 0.5f, 0.5f, 1), "%s", reason());
    if (!req_.error.empty()) {
        // (Wrapped at the fields' width: a key file's path can be long.)
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.5f, 0.5f, 1));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + fs * 30);
        ImGui::TextUnformatted(req_.error.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    if (req_.other_process) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + fs * 30);
        if (req_.accepted_pid)
            ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1),
                               "Not the process these credentials were given to (pid %u): the stored password or "
                               "token is sent only if you connect here.",
                               req_.accepted_pid);
        else
            ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1),
                               "Not the process these credentials were given to: the stored password or token is "
                               "sent only if you connect here.");
        ImGui::PopTextWrapPos();
    } else if (req_.not_accepted) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + fs * 30);
        ImGui::TextColored(ImVec4(1, 0.8f, 0.3f, 1),
                           "Not accepted yet: the stored password or token is sent only if you connect here.");
        ImGui::PopTextWrapPos();
    }

    const bool pw = shows(Field::Password), tok = shows(Field::Token), key = shows(Field::KeyFile);
    if (!pw && !tok && !key) {
        ImGui::TextWrapped("It offers no method this viewer knows (%s).",
                           reader::auth_methods_text(req_.offered).c_str());
    }
    // The first empty field gets the keyboard when the prompt appears (a prefilled one: Enter connects).
    bool focus_set = !first;
    auto focus_if_empty = [&](const char* buf) {
        if (!focus_set && !*buf) {
            ImGui::SetKeyboardFocusHere();
            focus_set = true;
        }
    };
    const float field_w = fs * 22;
    const ImGuiInputTextFlags secret =
        ImGuiInputTextFlags_Password | ImGuiInputTextFlags_NoUndoRedo | ImGuiInputTextFlags_EnterReturnsTrue;
    bool enter = false;
    if (pw) {
        ImGui::SeparatorText("Password");
        ImGui::SetNextItemWidth(field_w);
        focus_if_empty(user_);
        enter |= ImGui::InputText("user", user_, sizeof(user_), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SetItemTooltip("The user name for the password, as the producer's application expects it.");
        ImGui::SetNextItemWidth(field_w);
        focus_if_empty(password_);
        enter |= ImGui::InputText("password", password_, sizeof(password_), secret);
        ImGui::SetItemTooltip(
            "The password. Kept in memory for this address until the viewer exits (Reconnect\n"
            "uses it again, without asking only for the process that accepted it);\n"
            "never written to the settings file or the log.");
    }
    if (tok) {
        ImGui::SeparatorText("Token");
        ImGui::SetNextItemWidth(field_w);
        focus_if_empty(token_);
        enter |= ImGui::InputText("token", token_, sizeof(token_), secret);
        ImGui::SetItemTooltip(
            "The access token the producer's application was given. Kept in memory for this address\n"
            "until the viewer exits (sent again without asking only to the process that accepted it);\n"
            "never written to the settings file or the log.");
    }
    if (key) {
        ImGui::SeparatorText("Key");
        ImGui::SetNextItemWidth(field_w);
        focus_if_empty(key_file_);
        enter |= ImGui::InputText("key file", key_file_, sizeof(key_file_), ImGuiInputTextFlags_EnterReturnsTrue);
        const std::string def = reader::default_key_path();
        ImGui::SetItemTooltip(
            "Private key file: OpenSSH Ed25519 without a passphrase (ssh-keygen -t ed25519 -N \"\").\n"
            "Its public key line must be in the producer's allowed keys.\n"
            "Empty: the default key file, if it exists:\n%s",
            def.empty() ? "(none: no configuration directory)" : def.c_str());
    }
    if (req_.network && (pw || tok)) {
        ImGui::Spacing();
        ImGui::Checkbox("Send over an unencrypted network connection", &allow_cleartext_);
        ImGui::SetItemTooltip(
            "This producer is reached directly over the network, not through an ssh tunnel:\n"
            "a password or token would travel in clear, readable by anybody who can see the traffic.\n"
            "Connect through ssh://host:port instead, unless the network is trusted.");
        ImGui::TextColored(ImVec4(1, 0.5f, 0.5f, 1), "not tunnelled: the %s is sent unencrypted to %s",
                           pw && tok ? "password or token"
                           : pw      ? "password"
                                     : "token",
                           req_.endpoint.c_str());
    }
    ImGui::Spacing();
    const bool can_connect = pw || tok || key;
    ImGui::BeginDisabled(!can_connect);
    const bool connect_clicked = ImGui::Button("Connect", ImVec2(fs * 6, 0));
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Connect again with these credentials (Enter).");
    ImGui::SameLine();
    const bool cancel_clicked = ImGui::Button("Cancel", ImVec2(fs * 6, 0));
    ImGui::SetItemTooltip(
        "Leave the session as it is, with its error. Right-click the session row in Live sessions\n"
        "(Credentials...) to come back here.");
    // Enter: in a field (EnterReturnsTrue), or anywhere in the prompt while no field is being edited.
    if (!ImGui::IsAnyItemActive() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
        (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)))
        enter = true;
    Result r = Result::None;
    if (!keep || cancel_clicked || press_ == Result::Cancel || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        r = Result::Cancel;
    else if (can_connect && (connect_clicked || enter || press_ == Result::Connect)) r = Result::Connect;
    if (r != Result::None) {
        ImGui::CloseCurrentPopup();
        close(r);
    }
    ImGui::EndPopup();
    return r;
}

}  // namespace svkt::viewer
