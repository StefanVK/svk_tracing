// App: sources (files, live connections, discovery, synthetic data) and the Sources panel.
#include "app.hpp"

#include "format.hpp"
#include "timeline_util.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // RenderTextEllipsis
#include <svkt/auth.hpp>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace svkt::viewer {

using namespace svkt::reader;

namespace {

constexpr const char* kAlignmentHelp =
    "How this process's clock is mapped onto the common timeline:\n"
    "same-domain: same machine and boot as the reference clock; exact\n"
    "ping: offset measured with ping / pong messages over the connection\n"
    "realtime: from the wall clocks of both machines; approximate (as good as their clock sync)\n"
    "manual: a fixed offset stored in the loaded file\n"
    "The offset field adds your own correction on top.";

// Not ended yet (Idle: started, its thread has not begun).
bool session_running(const ConnectionStatus& st) {
    return st.state != ConnState::Closed && st.state != ConnState::Failed;
}

}  // namespace

bool App::open_file(const std::string& path) {
    std::string err;
    const SourceId id = model_.add_file(path, &err);
    if (id == kNone) {
        log("cannot open " + path + ": " + err);
        return false;
    }
    log("opened " + path);
    return true;
}

bool App::connect(const std::string& endpoint, bool command_line) {
    ConnectionOptions o;
    std::string err;
    if (!parse_endpoint(endpoint, o, &err)) {
        log("invalid endpoint '" + endpoint + "': " + err);
        return false;
    }
    if (o.via_ssh) add_remote_host(o.ssh.url());
    // (The key the credentials are stored under: the endpoint as Connection::endpoint() writes it.)
    const std::string key = (o.via_ssh ? o.ssh.url() : o.host) + ":" + std::to_string(o.port);
    o.auth = auth_for(key, command_line);
    if (const auto it = auth_by_endpoint_.find(key); it != auth_by_endpoint_.end()) {
        if (other_producer(it->second, key))
            log(key + ": not the producer the stored credentials were given to (pid " + std::to_string(it->second.pid) +
                "): their password or token is sent only after asking");
        else if (hold_secrets(it->second, key))
            log(key +
                ": the stored credentials were not accepted yet: their password or token is sent only after "
                "asking");
    }
    auto conn = std::make_shared<Connection>(o);
    auth::wipe(o.auth.password);  // (the connection has its own copy)
    auth::wipe(o.auth.token);
    if (!conn->start()) {
        log("cannot start connection to " + endpoint);
        return false;
    }
    SessionUi s;
    s.conn = conn;
    s.endpoint = conn->endpoint();
    s.command_line = command_line;
    s.source = model_.add_connection(conn);
    s.last_ns = monotonic_ns();
    sessions_.push_back(std::move(s));
    log("connecting to " + conn->endpoint());
    if (!timeline_.user_navigated()) timeline_.follow_live = true;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Authentication: credentials per endpoint, the prompt
// ---------------------------------------------------------------------------------------------------------------
const AuthOptions* App::stored_auth(const std::string& endpoint) const {
    const auto it = auth_by_endpoint_.find(endpoint);
    return it == auth_by_endpoint_.end() ? nullptr : &it->second.auth;
}

std::vector<std::pair<uint64_t, uint32_t>> App::discovered_instances(const std::string& endpoint) const {
    std::vector<std::pair<uint64_t, uint32_t>> out;
    if (discovery_) {
        for (const ProducerInfo& p : discovery_->producers())
            if (p.endpoint() == endpoint) out.emplace_back(p.ann.instance_id, p.ann.pid);
    }
    for (const RemoteHostUi& h : remote_hosts_) {
        if (!h.listing) continue;
        for (const Announcement& a : h.listing->producers())
            if (h.listing->endpoint(a) == endpoint) out.emplace_back(a.instance_id, a.pid);
    }
    return out;
}

bool App::other_producer(const AuthEntry& e, const std::string& endpoint) const {
    if (!e.bound) return false;  // (see hold_secrets)
    const auto rows = discovered_instances(endpoint);
    // No row now: the producer that had one when it accepted is gone, and what listens there now is not known. (One
    // that never had a row, e.g. a typed-in network address, is not checked: there is nothing to check against.)
    if (rows.empty()) return e.discovered;
    for (const auto& [instance, pid] : rows)
        if (instance != e.instance_id) return true;
    return false;
}

bool App::hold_secrets(const AuthEntry& e, const std::string& endpoint) const {
    return e.bound ? other_producer(e, endpoint) : e.handed_out;
}

AuthOptions App::auth_for(const std::string& endpoint, bool command_line) const {
    // What was entered for this endpoint is all that counts for it.
    if (const auto it = auth_by_endpoint_.find(endpoint); it != auth_by_endpoint_.end()) {
        AuthOptions a = it->second.auth;
        // A password or token goes by itself only to the producer it belongs to (as far as discovery tells): the
        // port may be another process's now. (A key is not a secret the producer learns.) Without them the session
        // ends with NoCredentials, and the prompt, prefilled, asks.
        if (hold_secrets(it->second, endpoint)) {
            auth::wipe(a.password);
            auth::wipe(a.token);
        }
        return a;
    }
    AuthOptions a;
    // The command line's and the environment's credentials go only to the endpoints named on the command line,
    // never by themselves to a discovered or typed-in one (which may be a fake producer): those prompt.
    if (command_line) a = cli_auth_;
    if (a.key_file.empty()) a.key_file = timeline_.settings.auth_key_file;
    a.use_default_keys = true;
    return a;
}

void App::take_auth_outcome(SessionUi& s, const ConnectionStatus& st) {
    if (st.auth.outcome == AuthOutcome::Accepted) {
        s.auth_done = true;
        const auto it = auth_by_endpoint_.find(s.endpoint);
        if (it == auth_by_endpoint_.end()) return;
        AuthEntry& entry = it->second;
        AuthOptions& e = entry.auth;
        // From now on only the method that worked (Reconnect does not try a key that is refused first, every time).
        if (e.method == 0) e.method = st.auth.used;
        // The producer that accepted the password or token: they go by themselves only to it. (Not after a key alone
        // worked: the password and token were not sent there, and stay with the row the prompt showed, or held. Nor
        // after Busy, which ends the session without a Hello.)
        if (st.have_hello && st.auth.used != uint8_t(proto::AuthMethod::Ed25519)) {
            entry.bound = true;
            entry.instance_id = st.hello.instance_id;
            entry.pid = st.hello.pid;
            entry.discovered = false;
            for (const auto& [instance, pid] : discovered_instances(s.endpoint))
                entry.discovered = entry.discovered || instance == entry.instance_id;
        }
        // A key file entered in the prompt that worked is remembered in the settings: the one credential that is.
        if (st.auth.used == uint8_t(proto::AuthMethod::Ed25519) && !st.auth.automatic && !e.key_file.empty())
            timeline_.settings.auth_key_file = e.key_file;
        return;
    }
    if (st.auth.outcome == AuthOutcome::Refused && !session_running(st)) {
        s.auth_done = true;
        // A refused password or token is not sent again: the entry and the prompt's last values lose them (the user
        // name and the key file stay). (One that was not sent, e.g. held back for another producer, stays.)
        const auto it = auth_by_endpoint_.find(s.endpoint);
        if (it == auth_by_endpoint_.end()) return;
        AuthOptions& e = it->second.auth;
        const bool pw = st.auth.tried & (1u << unsigned(proto::AuthMethod::Password));
        const bool tok = st.auth.tried & (1u << unsigned(proto::AuthMethod::Token));
        if (pw && auth_entered_ && !e.password.empty() && e.password == auth_last_entered_.password)
            auth::wipe(auth_last_entered_.password);
        if (tok && auth_entered_ && !e.token.empty() && e.token == auth_last_entered_.token)
            auth::wipe(auth_last_entered_.token);
        if (pw) auth::wipe(e.password);
        if (tok) auth::wipe(e.token);
        e.method = 0;
    }
}

AuthPrompt::Request App::auth_request(const SessionUi& s, const ConnectionStatus& st) const {
    AuthPrompt::Request r;
    r.endpoint = s.endpoint;
    r.offered = st.auth.offered;
    r.outcome = st.auth.outcome;
    r.automatic = st.auth.automatic;
    r.network = st.auth.cleartext_blocked || endpoint_is_network(s.endpoint);
    // Why a credential that was set could not be used (a key file that does not load, ...): else the prompt would
    // come back with the same values and no hint.
    if (st.auth.outcome == AuthOutcome::NoCredentials && st.auth.credential_unusable) r.error = st.error;
    // Which process it is, from its discovery row (on this machine, the network or a remote host's listing).
    if (discovery_) {
        for (const ProducerInfo& p : discovery_->producers())
            if (p.endpoint() == s.endpoint) {
                r.process = p.ann.process_name;
                r.pid = p.ann.pid;
                r.row = true;
                r.instance_id = p.ann.instance_id;
            }
    }
    for (const RemoteHostUi& h : remote_hosts_) {
        if (!h.listing) continue;
        for (const Announcement& a : h.listing->producers())
            if (h.listing->endpoint(a) == s.endpoint) {
                r.process = a.process_name;
                r.pid = a.pid;
                r.row = true;
                r.instance_id = a.instance_id;
            }
    }
    // Prefilled: what was entered for this endpoint, else in the last prompt, else the command line's and the
    // environment's (for any endpoint: shown here, sent only when the user confirms). Sending in clear is allowed per
    // endpoint, never carried over.
    const AuthOptions* stored = stored_auth(s.endpoint);
    if (stored) {
        const AuthEntry& e = auth_by_endpoint_.find(s.endpoint)->second;
        r.other_process = other_producer(e, s.endpoint);
        r.accepted_pid = e.pid;
        r.not_accepted = !e.bound && e.handed_out;
    }
    r.values = stored ? *stored : auth_entered_ ? auth_last_entered_ : cli_auth_;
    if (!stored) r.values.allow_cleartext_network = false;
    if (r.values.key_file.empty()) r.values.key_file = timeline_.settings.auth_key_file;
    // A password or token that was just refused is not offered again.
    if (st.auth.outcome == AuthOutcome::Refused) {
        if (st.auth.tried & (1u << unsigned(proto::AuthMethod::Password))) auth::wipe(r.values.password);
        if (st.auth.tried & (1u << unsigned(proto::AuthMethod::Token))) auth::wipe(r.values.token);
    }
    return r;
}

void App::open_auth_prompt(SessionUi& s, const ConnectionStatus& st) {
    s.prompted = true;
    auth_prompt_source_ = s.source;
    auth_prompt_.open(auth_request(s, st));
}

bool App::prompt_credentials(const std::string& endpoint) {
    if (!opt_.auth_prompt || auth_prompt_.is_open()) return false;
    for (size_t i = sessions_.size(); i-- > 0;) {
        SessionUi& s = sessions_[i];
        if (s.endpoint != endpoint) continue;
        const ConnectionStatus st = s.conn->status();
        if (session_running(st) || st.auth.offered == 0) return false;
        open_auth_prompt(s, st);
        return true;
    }
    return false;
}

void App::update_auth_prompt() {
    // (Not on top of the file dialog: opening a second modal at the same level would close it.)
    if (opt_.auth_prompt && !auth_prompt_.is_open() && !dialog_.is_open()) {
        // The first session that ended for want of credentials, or with refused ones, and was not prompted for yet;
        // after a prompt also one the producer could not check in time (throttled: try again).
        for (SessionUi& s : sessions_) {
            if (s.prompted) continue;
            const ConnectionStatus st = s.conn->status();
            if (session_running(st)) continue;
            const AuthOutcome o = st.auth.outcome;
            if (o == AuthOutcome::NoCredentials || o == AuthOutcome::Refused ||
                (o == AuthOutcome::Unavailable && s.from_prompt)) {
                open_auth_prompt(s, st);
                break;
            }
        }
    }
    if (auth_prompt_.draw() != AuthPrompt::Result::Connect) return;
    AuthOptions v = auth_prompt_.take_values();
    const std::string endpoint = auth_prompt_.request().endpoint;
    // The values prefill the next prompt (without the permission to send in clear: that is per endpoint).
    auth::wipe(auth_last_entered_.password);
    auth::wipe(auth_last_entered_.token);
    auth_last_entered_ = v;
    auth_last_entered_.allow_cleartext_network = false;
    auth_entered_ = true;
    AuthEntry& entry = auth_by_endpoint_[endpoint];
    auth::wipe(entry.auth.password);
    auth::wipe(entry.auth.token);
    entry = AuthEntry{};
    entry.auth = std::move(v);
    // Confirmed for the producer the prompt showed (its discovery row; a Hello that accepts the password or token
    // overrides it), when the endpoint's rows now all show that instance. Without a row, or with rows of different
    // instances (a restarted producer's stale row next to the new one, until it expires; or the shown one replaced
    // while the prompt was open), for the connection made now only, until a Hello accepts them: bound to the shown
    // row next to another one, the confirm would send nothing (other_producer) and the prompt would come back.
    const AuthPrompt::Request& shown = auth_prompt_.request();
    bool one_instance = shown.row;
    if (one_instance) {
        const auto rows = discovered_instances(endpoint);
        one_instance = !rows.empty();
        for (const auto& [instance, pid] : rows) one_instance = one_instance && instance == shown.instance_id;
    }
    if (one_instance) {
        entry.bound = true;
        entry.instance_id = shown.instance_id;
        entry.pid = shown.pid;
        entry.discovered = true;
    }
    // The session is replaced by a new connection, as Reconnect does (its data stays; new data joins the process).
    bool command_line = false;
    for (size_t i = 0; i < sessions_.size(); ++i)
        if (sessions_[i].source == auth_prompt_source_) {
            command_line = sessions_[i].command_line;
            sessions_.erase(sessions_.begin() + static_cast<ptrdiff_t>(i));
            break;
        }
    auth_prompt_source_ = kNone;
    if (connect(endpoint, command_line)) sessions_.back().from_prompt = true;
    entry.handed_out = !entry.bound;  // (after connect(): its connection has them; no other until a Hello binds them)
}

size_t App::session_index(const std::string& endpoint) const {
    for (size_t i = sessions_.size(); i-- > 0;)
        if (sessions_[i].endpoint == endpoint) return i;
    return SIZE_MAX;
}

std::optional<ConnectionStatus> App::session_status(const std::string& endpoint) const {
    const size_t i = session_index(endpoint);
    if (i == SIZE_MAX) return std::nullopt;
    return sessions_[i].conn->status();
}

void App::disconnect_session(SessionUi& s) {
    model_.close_source(s.source);
    log("disconnected " + s.endpoint);
}

void App::reconnect_session(size_t i) {
    const std::string ep = sessions_[i].endpoint;
    const bool command_line = sessions_[i].command_line;
    sessions_.erase(sessions_.begin() + static_cast<ptrdiff_t>(i));
    connect(ep, command_line);
}

bool App::disconnect(const std::string& endpoint) {
    const size_t i = session_index(endpoint);
    if (i == SIZE_MAX || !session_running(sessions_[i].conn->status())) return false;
    disconnect_session(sessions_[i]);
    return true;
}

bool App::reconnect(const std::string& endpoint) {
    const size_t i = session_index(endpoint);
    if (i == SIZE_MAX || session_running(sessions_[i].conn->status())) return false;
    reconnect_session(i);
    return true;
}

bool App::add_remote_host(const std::string& url) {
    SshTarget t;
    uint16_t port = 0;
    std::string err;
    if (!parse_ssh_endpoint(url, t, port, &err)) {
        log("invalid remote host '" + url + "': " + err);
        return false;
    }
    // The settings' list is what counts (and what is saved); sync_remote_hosts follows it.
    std::vector<std::string>& hosts = timeline_.settings.remote_hosts;
    const std::string u = t.url();
    if (std::find(hosts.begin(), hosts.end(), u) == hosts.end()) {
        hosts.push_back(u);
        log("remote host " + u + " added");
    }
    return true;
}

void App::remove_remote_host(const std::string& url) {
    std::vector<std::string>& hosts = timeline_.settings.remote_hosts;
    hosts.erase(std::remove(hosts.begin(), hosts.end(), url), hosts.end());
}

bool App::connect_or_add(const std::string& typed) {
    const size_t b = typed.find_first_not_of(" \t"), e = typed.find_last_not_of(" \t");
    const std::string text = b == std::string::npos ? std::string() : typed.substr(b, e - b + 1);
    SshTarget t;
    uint16_t port = 0;
    if (is_ssh_endpoint(text) && parse_ssh_endpoint(text, t, port) && port == 0) return add_remote_host(t.url());
    return connect(text);  // (reports a malformed address)
}

void App::sync_remote_hosts() {
    std::vector<std::string>& hosts = timeline_.settings.remote_hosts;
    const bool same = hosts.size() == remote_hosts_.size() &&
                      std::equal(hosts.begin(), hosts.end(), remote_hosts_.begin(),
                                 [](const std::string& u, const RemoteHostUi& h) { return u == h.url; });
    if (same) return;
    // An entry names a machine. One that also names a producer's port (a settings file edited by hand) is reduced to
    // its host, and each host is kept once; the tidied list is what gets saved.
    std::vector<std::string> tidy;
    for (const std::string& u : hosts) {
        SshTarget t;
        uint16_t port = 0;
        std::string v = parse_ssh_endpoint(u, t, port) ? t.url() : u;
        if (std::find(tidy.begin(), tidy.end(), v) == tidy.end()) tidy.push_back(std::move(v));
    }
    if (tidy != hosts) hosts = std::move(tidy);
    std::vector<RemoteHostUi> next;
    for (const std::string& u : hosts) {
        const auto old =
            std::find_if(remote_hosts_.begin(), remote_hosts_.end(), [&](const RemoteHostUi& h) { return h.url == u; });
        if (old != remote_hosts_.end()) {
            next.push_back(std::move(*old));
            old->url.clear();  // (taken: its moved-from text must not match a later entry)
            continue;
        }
        RemoteHostUi h;
        uint16_t port = 0;
        // (An entry that does not parse is shown, and never passed to ssh.)
        if (parse_ssh_endpoint(u, h.target, port) && opt_.remote_listing) {
            h.listing = std::make_unique<SshDiscovery>(h.target);
            h.listing->start();
        }
        h.url = u;
        next.push_back(std::move(h));
    }
    remote_hosts_ = std::move(next);  // (the listings of removed hosts end here)
}

void App::add_synthetic(const SynthOptions& o) {
    SynthUi s;
    s.source = model_.add_manual_source(o.realtime ? "synthetic (realtime)" : "synthetic");
    const SourceId src = s.source;
    s.gen = std::make_unique<SynthGenerator>(
        o, [this, src](uint32_t sid, std::vector<uint8_t>&& b) { model_.feed(src, sid, b.data(), b.size()); });
    s.start_ns = monotonic_ns();
    if (o.realtime) timeline_.follow_live = true;
    synths_.push_back(std::move(s));
    log(o.realtime ? "started realtime synthetic data (demo)"
                   : "generating " + format_count(o.zones) + " synthetic zones in " + std::to_string(o.streams) +
                         " processes");
}

bool App::is_endless_source(SourceId id) const {
    if (id < model_.sources().size() && model_.sources()[id].kind == SourceKind::Live) return true;
    for (const SynthUi& s : synths_)
        if (s.source == id && s.gen->options().realtime) return true;
    return false;
}

uint64_t App::stream_events(const SourceInfo& si) const {
    uint64_t n = 0;
    for (uint32_t s : si.streams)
        if (s < model_.streams().size()) n += model_.stream(s).event_count();
    return n;
}

void App::pump_sources() {
    const uint64_t now = monotonic_ns();
    sync_remote_hosts();
    // Synthetic generators: batch mode produces a slice per frame (about 3 ms of work), realtime mode everything
    // up to "now".
    for (SynthUi& s : synths_) {
        if (s.finished) continue;
        if (s.gen->options().realtime) {
            s.gen->step_until(static_cast<int64_t>(now - s.start_ns));
            continue;
        }
        const uint64_t t0 = monotonic_ns();
        const bool more = s.gen->step(s.zones_per_frame);
        const double ms = double(monotonic_ns() - t0) / 1e6;
        if (ms > 0.05)
            s.zones_per_frame = std::clamp<uint64_t>(uint64_t(double(s.zones_per_frame) * 3.0 / ms), 2000, 2000000);
        if (!more) {
            s.gen->finish();
            model_.end_manual_source(s.source);
            s.finished = true;
            log("synthetic data complete: " + format_count(s.gen->zones()) + " zones");
        }
    }
    // A row that shows the instance an entry is bound to, also one that appears only after the Hello (a producer's
    // announcement can come later): from then on, no row means that producer is gone (other_producer).
    for (auto& [endpoint, e] : auth_by_endpoint_) {
        if (!e.bound || e.discovered) continue;
        for (const auto& [instance, pid] : discovered_instances(endpoint))
            e.discovered = e.discovered || instance == e.instance_id;
    }
    // Connection responses and rates.
    for (SessionUi& s : sessions_) {
        if (!s.auth_done) take_auth_outcome(s, s.conn->status());
        for (auto& r : s.conn->take_responses()) {
            const char* st = r.status == proto::ResponseStatus::Ok        ? "ok"
                             : r.status == proto::ResponseStatus::Refused ? "refused"
                                                                          : "failed";
            // Bounded: a peer may send any number of responses, each with up to 64 KiB of text (the panel shows the
            // last 3; the log keeps 5000 lines).
            constexpr size_t kMaxMessage = 512, kKeep = 8;
            std::string_view msg = r.message;
            bool cut = false;
            if (msg.size() > kMaxMessage) {
                size_t n = kMaxMessage;
                while (n > 0 && (static_cast<unsigned char>(msg[n]) & 0xC0) == 0x80) --n;  // (between characters)
                msg = msg.substr(0, n);
                cut = true;
            }
            std::string line = "save request #" + std::to_string(r.request_id) + " " + st + ": " + std::string(msg) +
                               (cut ? " ..." : "");
            log(s.endpoint + ": " + line);
            s.responses.push_back(std::move(line));
            if (s.responses.size() > kKeep) s.responses.erase(s.responses.begin());
        }
        if (now - s.last_ns >= 1000000000ull && s.source < model_.sources().size()) {
            const SourceInfo& si = model_.sources()[s.source];
            const uint64_t ev = stream_events(si);
            const double dt = double(now - s.last_ns) / 1e9;
            s.events_per_s = double(ev - std::min(ev, s.last_events)) / dt;
            s.bytes_per_s = double(si.bytes - std::min(si.bytes, s.last_bytes)) / dt;
            s.last_events = ev;
            s.last_bytes = si.bytes;
            s.last_ns = now;
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Sources panel
// ---------------------------------------------------------------------------------------------------------------
void App::draw_producer_row(const Announcement& ann, const std::string& endpoint, const char* via) {
    bool connected = false;
    for (const auto& s : sessions_) {
        const ConnState st = s.conn->status().state;
        if (s.endpoint == endpoint && st != ConnState::Closed && st != ConnState::Failed) connected = true;
    }
    ImGui::BeginDisabled(connected);
    if (ImGui::SmallButton(connected ? "connected" : "connect")) connect(endpoint);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip(connected ? "Already connected: see Live sessions below."
                          : ann.busy
                              ? "Connect and stream its data live. It is busy: it already serves as many viewers\n"
                                "as it allows, so this connection is refused unless one of them has gone silent."
                              : "Connect and stream its data live (recorded history first).");
    ImGui::SameLine();
    text_tip(nullptr, "%s", ann.process_name.c_str());
    ImGui::SameLine();
    // (Under a remote host the port is enough: the host is the line above, and the panel is narrow.)
    if (is_ssh_endpoint(endpoint))
        ImGui::TextDisabled("pid %u  port %u%s", ann.pid, ann.tcp_port, ann.busy ? "  (busy)" : "");
    else ImGui::TextDisabled("pid %u  %s%s", ann.pid, endpoint.c_str(), ann.busy ? "  (busy)" : "");
    if (ImGui::IsItemHovered())  // (with the pid and address: the panel may cut the line off)
        ImGui::SetTooltip(
            "pid %u  %s\nhost %s\ninstance %016" PRIx64 "\nclock domain %s\nvia %s%s", ann.pid, endpoint.c_str(),
            ann.host_name.c_str(), ann.instance_id, ann.clock_domain_id.c_str(), via,
            ann.busy ? "\nbusy: every consumer slot is taken (max_consumers in the producer's config)" : "");
}

void App::draw_sources_panel() {
    const float fs = ImGui::GetFontSize();
    // ---- discovery ----
    const bool discovered_open = ImGui::CollapsingHeader("Discovered producers", ImGuiTreeNodeFlags_DefaultOpen);
    ImGui::SetItemTooltip(
        "Traced processes on this machine (local registry), those announcing themselves on the network\n"
        "(multicast), and those of the remote hosts you added (listed over ssh). Connect to stream their\n"
        "trace data live.");
    if (discovered_open) {
        if (!discovery_) {
            ImGui::TextDisabled("discovery disabled");
            ImGui::SetItemTooltip("Turned off (--no-discovery or an automated mode): connect by address below.");
        } else {
            const auto list = discovery_->producers();
            if (list.empty())
                text_disabled_tip(nullptr, "none found (multicast + %s)", discovery_->registry_dir().c_str());
            for (size_t i = 0; i < list.size(); ++i) {
                const ProducerInfo& p = list[i];
                ImGui::PushID(static_cast<int>(i));
                draw_producer_row(p.ann, p.endpoint(),
                                  p.via_multicast && p.via_registry ? "multicast registry"
                                  : p.via_multicast                 ? "multicast"
                                                                    : "registry");
                ImGui::PopID();
            }
            const std::string err = discovery_->multicast_error();
            if (!err.empty()) text_disabled_tip(nullptr, "multicast: %s", err.c_str());
        }
        // ---- remote hosts: their producers, listed over ssh ----
        std::string forget;
        for (size_t i = 0; i < remote_hosts_.size(); ++i) {
            const RemoteHostUi& h = remote_hosts_[i];
            ImGui::PushID(static_cast<int>(i) + 5000);
            const SshDiscovery::Status st = h.listing ? h.listing->status() : SshDiscovery::Status{};
            const std::vector<Announcement> list = h.listing ? h.listing->producers() : std::vector<Announcement>{};
            const bool failed = h.listing && st.state == SshDiscovery::State::Failed;
            ImGui::TextUnformatted(h.url.c_str());
            const bool host_hovered = ImGui::IsItemHovered();
            if (ImGui::BeginPopupContextItem("##host")) {
                if (ImGui::MenuItem("Forget this host")) forget = h.url;
                ImGui::EndPopup();
            }
            ImGui::SameLine();
            if (!h.listing) ImGui::TextDisabled("not listed");
            else if (failed) ImGui::TextColored(ImVec4(1, 0.5f, 0.5f, 1), "failed");
            else if (st.listings == 0) ImGui::TextDisabled("logging in...");
            else ImGui::TextDisabled("%zu producer%s", list.size(), list.size() == 1 ? "" : "s");
            if (host_hovered || ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "A remote host: its traced processes are listed over ssh (its registry, read every %d s through\n"
                    "one ssh login), and connecting to one opens an ssh tunnel to it. ssh runs without a terminal:\n"
                    "the login must work without a password prompt (a key loaded in ssh-agent).\n"
                    "%s%s\nRight-click to forget this host.",
                    SshOptions{}.list_interval_s,
                    !h.listing          ? "Not listed in this run."
                    : failed            ? "Failed, trying again: "
                    : st.listings == 0  ? "Logging in..."
                    : st.system.empty() ? "Listed."
                                        : "Listed; system: ",
                    failed        ? st.error.c_str()
                    : st.listings ? st.system.c_str()
                                  : "");
            }
            if (failed) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.5f, 0.5f, 1));
                ImGui::TextWrapped("%s", st.error.c_str());
                ImGui::PopStyleColor();
            }
            for (size_t k = 0; k < list.size(); ++k) {
                ImGui::PushID(static_cast<int>(k));
                draw_producer_row(list[k], h.listing->endpoint(list[k]), "ssh");
                ImGui::PopID();
            }
            ImGui::PopID();
        }
        if (!forget.empty()) remove_remote_host(forget);
        ImGui::SetNextItemWidth(-fs * 5.5f);
        const bool enter = ImGui::InputTextWithHint("##endpoint", "host:port or ssh://user@host", connect_buf_,
                                                    sizeof(connect_buf_), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SetItemTooltip(
            "host[:port] connects to a producer by address (default port %u).\n"
            "ssh://[user@]host adds a remote host: its producers are listed above, over ssh, and the host is\n"
            "remembered. ssh://[user@]host:port connects to the producer on that port there right away,\n"
            "through an ssh tunnel. Producers listen on their own machine only, so ssh is the way to one\n"
            "on another machine (unless it was set up to listen on the network). The ssh login itself\n"
            "(another ssh port, key, jump host) is configured in ~/.ssh/config.",
            unsigned(proto::kDefaultPort));
        ImGui::SameLine();
        if (ImGui::Button("Connect") || enter) connect_or_add(connect_buf_);
        ImGui::SetItemTooltip("Connect to the address on the left, or add that ssh:// host (Enter).");
    }

    // ---- live sessions ----
    size_t reconnect = SIZE_MAX, remove = SIZE_MAX;
    if (!sessions_.empty() && ImGui::CollapsingHeader("Live sessions", ImGuiTreeNodeFlags_DefaultOpen)) {
        for (size_t i = 0; i < sessions_.size(); ++i) {
            SessionUi& s = sessions_[i];
            ImGui::PushID(static_cast<int>(i) + 1000);
            const ConnectionStatus st = s.conn->status();
            const bool active = session_running(st);
            const ImVec4 sc = st.state == ConnState::Streaming ? ImVec4(0.4f, 0.9f, 0.4f, 1)
                              : st.state == ConnState::Failed  ? ImVec4(1, 0.4f, 0.4f, 1)
                                                               : ImVec4(0.9f, 0.8f, 0.4f, 1);
            ImGui::BeginGroup();
            ImGui::TextColored(sc, "%s", conn_state_name(st.state));
            if (st.auth.outcome == AuthOutcome::Accepted)
                ImGui::SetItemTooltip("authenticated (%s)", auth_method_name(st.auth.used));
            ImGui::SameLine();
            text_tip(nullptr, "%s", st.have_hello ? st.hello.process_name.c_str() : "?");
            ImGui::SameLine();
            text_disabled_tip(nullptr, "%s", s.endpoint.c_str());
            ImGui::EndGroup();
            if (ImGui::BeginPopupContextItem("##session_ctx")) {
                // Credentials: for a session that ended, of a producer that asked for them.
                const bool can = !active && st.auth.offered != 0 && opt_.auth_prompt && !auth_prompt_.is_open();
                if (ImGui::MenuItem("Credentials...", nullptr, false, can)) open_auth_prompt(s, st);
                ImGui::SetItemTooltip("%s", can      ? "Enter the credentials for this producer and connect again."
                                            : active ? "The session is still running."
                                            : st.auth.offered == 0
                                                ? "This producer did not ask for authentication."
                                                : "Not now (another prompt is open, or an automated run).");
                ImGui::EndPopup();
            }
            if (!st.error.empty()) text_colored_tip(ImVec4(1, 0.5f, 0.5f, 1), nullptr, "%s", st.error.c_str());
            if (st.goodbye) ImGui::TextDisabled("producer shut down (Goodbye)");
            ImGui::Text("%s ev/s  %s/s", format_count(uint64_t(s.events_per_s)).c_str(),
                        format_bytes(uint64_t(s.bytes_per_s)).c_str());
            if (!st.history_done && active) {
                ImGui::SameLine();
                ImGui::TextDisabled("(receiving history)");
            }
            const float fill = st.queue_capacity ? float(double(st.queue_bytes) / double(st.queue_capacity)) : 0.0f;
            char qb[64];
            std::snprintf(qb, sizeof(qb), "queue %s", format_bytes(st.queue_bytes).c_str());
            ImGui::ProgressBar(fill, ImVec2(-1, fs * 0.9f), qb);
            ImGui::SetItemTooltip(
                "Data received but not yet processed by the viewer. When it is full the viewer stops reading\n"
                "(backpressure) and the producer may drop data: raise the ingest budget (View > Settings).");
            uint64_t dropped = 0;
            const SourceInfo& si = model_.sources()[s.source];
            for (uint32_t sx : si.streams)
                if (sx < model_.streams().size()) dropped += model_.stream(sx).dropped_count();
            if (dropped || st.backpressure_events) {
                text_colored_tip(ImVec4(1, 0.6f, 0.4f, 1),
                                 "dropped: records the producer could not deliver (lost; marked red on the tracks)\n"
                                 "backpressure: times the viewer paused reading because its queue was full",
                                 "dropped %s, backpressure x%" PRIu64, format_count(dropped).c_str(),
                                 st.backpressure_events);
            }
            if (st.offset_valid) {
                text_disabled_tip(
                    "Clock offset of the producer to this viewer, measured with ping / pong messages:\n"
                    "taken from the ping with the shortest round trip (rtt). Settling: not enough pongs yet.",
                    "ping offset %s, rtt %s%s (%zu pongs)", format_duration_precise(st.offset_ns).c_str(),
                    format_duration(int64_t(st.rtt_ns)).c_str(), st.offset_frozen ? "" : " (settling)", st.pongs);
            }
            for (uint32_t sx : si.streams) {
                if (sx >= model_.streams().size()) continue;
                const Stream& sm = model_.stream(sx);
                text_disabled_tip(kAlignmentHelp, "alignment: %s%s", align_method_name(sm.alignment.method),
                                  sm.alignment.approximate ? " (approx.)" : "");
                if (st.refinement_available) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("apply refined offset")) model_.apply_alignment_refinement(sx);
                    ImGui::SetItemTooltip(
                        "A later ping had a much shorter round trip, so its offset is more accurate.\n"
                        "Apply it (shifts this process slightly; the change is logged).");
                }
            }
            if (active) {
                if (ImGui::SmallButton("Disconnect")) disconnect_session(s);
                ImGui::SetItemTooltip("Stop streaming. The data received so far stays loaded.");
                const bool can_save = st.have_hello && (st.hello.capabilities & proto::caps::SaveRequest);
                const bool can_level = st.have_hello && (st.hello.capabilities & proto::caps::SetStreamLevel);
                static constexpr const char* kNoSave = "This producer does not accept save requests.";
                ImGui::BeginDisabled(!can_save);
                ImGui::SetNextItemWidth(fs * 6);
                ImGui::InputTextWithHint("##tag", "tag", s.tag, sizeof(s.tag));
                ImGui::SetItemTooltip(
                    "%s", can_save ? "Optional text appended to the file name (letters, digits, _ and -)." : kNoSave);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(fs * 6);
                ImGui::Combo("##fmt", &s.format, ".svkt\0JSON\0");
                ImGui::SetItemTooltip("%s", can_save ? "File format: native .svkt or Chrome trace JSON." : kNoSave);
                ImGui::SameLine();
                if (ImGui::SmallButton("Save on producer")) {
                    uint32_t rid = 0;
                    if (s.conn->save_request(s.format == 0 ? proto::SaveFormat::Native : proto::SaveFormat::ChromeJson,
                                             s.tag, &rid))
                        log(s.endpoint + ": save request #" + std::to_string(rid) + " sent");
                    else log(s.endpoint + ": save request not possible");
                }
                ImGui::SetItemTooltip("%s", can_save ? "Ask the producer to save its trace to a file in its own save "
                                                       "directory, on its machine.\nThe answer (with the file's path) "
                                                       "appears below and in the Log."
                                                     : kNoSave);
                ImGui::EndDisabled();
                ImGui::BeginDisabled(!can_level);
                ImGui::SetNextItemWidth(fs * 8);
                if (ImGui::Combo("stream level", &s.level, "Detail\0Normal\0Important\0Critical\0"))
                    s.conn->set_stream_level(static_cast<uint8_t>(s.level));
                ImGui::EndDisabled();
                ImGui::SetItemTooltip("%s", can_level
                                                ? "Ask the producer to send only events at or above this level over "
                                                  "this connection.\nIt still records everything; reset on disconnect."
                                                : "This producer does not support a stream level.");
            } else {
                if (ImGui::SmallButton("Reconnect")) reconnect = i;
                ImGui::SetItemTooltip("Connect again; new data is added to the same process.");
                ImGui::SameLine();
                if (ImGui::SmallButton("Remove")) remove = i;
                ImGui::SetItemTooltip("Remove this entry from the list. Its data stays loaded.");
            }
            for (size_t k = s.responses.size() > 3 ? s.responses.size() - 3 : 0; k < s.responses.size(); ++k)
                ImGui::TextWrapped("%s", s.responses[k].c_str());
            ImGui::Separator();
            ImGui::PopID();
        }
    }
    // A finished session is replaced by its reconnection (the model merges the new data into the same process
    // because the producer's instance id is unchanged) or removed from the list (its data stays in the model).
    if (reconnect != SIZE_MAX) {
        reconnect_session(reconnect);
    } else if (remove != SIZE_MAX) {
        sessions_.erase(sessions_.begin() + static_cast<ptrdiff_t>(remove));
    }

    // ---- files / other sources ----
    bool any_file = false;
    for (const auto& si : model_.sources())
        if (si.kind != SourceKind::Live) any_file = true;
    if (any_file && ImGui::CollapsingHeader("Files", ImGuiTreeNodeFlags_DefaultOpen)) {
        for (const auto& si : model_.sources()) {
            if (si.kind == SourceKind::Live) continue;
            ImGui::PushID(static_cast<int>(si.id) + 2000);
            const size_t slash = si.name.find_last_of("/\\");
            const std::string base = slash == std::string::npos ? si.name : si.name.substr(slash + 1);
            ImGui::TextUnformatted(base.c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", si.name.c_str());
            if (!si.done && si.total_bytes) {
                ImGui::ProgressBar(float(double(si.bytes) / double(si.total_bytes)), ImVec2(-1, fs * 0.9f));
            } else {
                ImGui::SameLine();
                text_disabled_tip("Size read, and the number of processes (streams) in it.", "%s, %zu stream%s%s",
                                  format_bytes(si.bytes).c_str(), si.streams.size(), si.streams.size() == 1 ? "" : "s",
                                  si.done                    ? ""
                                  : is_endless_source(si.id) ? " (streaming)"
                                                             : " (loading)");
            }
            if (!si.error.empty()) text_colored_tip(ImVec4(1, 0.6f, 0.4f, 1), nullptr, "%s", si.error.c_str());
            ImGui::PopID();
        }
    }

    // ---- processes (streams): visibility, alignment, offsets ----
    if (!model_.streams().empty() && ImGui::CollapsingHeader("Processes", ImGuiTreeNodeFlags_DefaultOpen)) {
        for (uint32_t si : timeline_.stream_order()) {
            if (si >= model_.streams().size()) continue;
            const Stream& s = model_.stream(si);
            ImGui::PushID(static_cast<int>(si) + 3000);
            bool vis = timeline_.stream_visible(si);
            if (ImGui::Checkbox("##vis", &vis)) timeline_.set_stream_visible(si, vis);
            ImGui::SetItemTooltip("Show this process in the timeline.");
            ImGui::SameLine();
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, p.y + 3), ImVec2(p.x + 4, p.y + fs + 1),
                                                      col32(timeline_.stream_color(si)));
            ImGui::Dummy(ImVec2(6, 1));
            ImGui::SameLine();
            // The node spans the panel width whatever its label's: whether the name fits is measured.
            const std::string proc_name = s.display_name();
            const bool name_cut = ImGui::GetTreeNodeToLabelSpacing() + ImGui::CalcTextSize(proc_name.c_str()).x >
                                  ImGui::GetContentRegionAvail().x;
            const bool open = ImGui::TreeNodeEx("##proc", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", proc_name.c_str());
            ImGui::SetItemTooltip("%s%sHost, counts, clock alignment, time offset and order of this process.",
                                  name_cut ? proc_name.c_str() : "", name_cut ? "\n" : "");
            if (open) {
                text_disabled_tip(nullptr, "%s  |  %s", s.info.host_name.c_str(), s.info.client_library.c_str());
                if (const std::string sys = Timeline::system_summary(s.info); !sys.empty())
                    text_disabled_tip(
                        "The producer's machine, then the entries its application added "
                        "(set_system_info: version, configuration, ...).",
                        "%s", sys.c_str());
                text_disabled_tip(nullptr, "%s zones, %s events%s", format_count(s.zone_count()).c_str(),
                                  format_count(s.event_count()).c_str(), s.live ? ", live" : "");
                if (s.dropped_count()) {
                    text_colored_tip(
                        ImVec4(1, 0.6f, 0.4f, 1),
                        "Records the producer recorded but could not deliver (viewer too slow, or its buffer\n"
                        "was reused first). The gaps are marked red on the affected tracks.",
                        "%s records dropped by the producer", format_count(s.dropped_count()).c_str());
                }
                if (s.malformed_count()) {
                    text_colored_tip(
                        ImVec4(1, 0.4f, 0.4f, 1),
                        "Records the viewer could not decode (damaged or inconsistent data); they are left out.",
                        "%s malformed records skipped", format_count(s.malformed_count()).c_str());
                }
                text_tip(kAlignmentHelp, "alignment: %s", align_method_name(s.alignment.method));
                ImGui::SameLine();
                text_disabled_tip("Offset of this process's clock from the timeline's reference clock.", "%s%s",
                                  format_duration_precise(s.alignment.offset_ns).c_str(),
                                  s.alignment.approximate ? " approx." : "");
                if (s.alignment.method == proto::AlignMethod::Ping) {
                    ImGui::SameLine();
                    text_disabled_tip(
                        "Round trip of the ping the offset was taken from: the offset is\n"
                        "accurate to about half of it.",
                        "rtt %s", format_duration(int64_t(s.alignment.rtt_ns)).c_str());
                }
                if (!s.synchronized()) {
                    ImGui::TextColored(ImVec4(1, 0.7f, 0.3f, 1), "clock unsynchronised");
                    ImGui::SetItemTooltip(
                        "Fewer than two clock samples: timestamps are converted at the nominal tick rate,\n"
                        "without drift correction. Long spans and the alignment with other processes\n"
                        "may be slightly off (the offset below can correct the alignment).");
                }
                double off_us = double(s.user_offset_ns) / 1e3;
                ImGui::SetNextItemWidth(fs * 9);
                if (ImGui::DragScalar("offset (us)", ImGuiDataType_Double, &off_us,
                                      float(std::max(0.001, timeline_.ns_per_px() / 1e3)), nullptr, nullptr, "%.3f"))
                    model_.set_user_offset(si, static_cast<int64_t>(std::llround(off_us * 1e3)));
                ImGui::SetItemTooltip(
                    "Your own shift of this process in time, to line it up with the others.\n"
                    "Drag (a pixel here moves it by a pixel of the timeline) or double-click to type.\n"
                    "Also: Ctrl+drag the process header in the timeline.");
                ImGui::SameLine();
                if (ImGui::SmallButton("reset")) model_.set_user_offset(si, 0);
                ImGui::SetItemTooltip("Set your offset back to 0.");
                if (ImGui::SmallButton("up")) timeline_.move_stream(si, -1);
                ImGui::SetItemTooltip("Move this process up in the timeline.");
                ImGui::SameLine();
                if (ImGui::SmallButton("down")) timeline_.move_stream(si, +1);
                ImGui::SetItemTooltip("Move this process down in the timeline.");
                if (s.alignment.method == proto::AlignMethod::Manual) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("auto alignment")) model_.reset_alignment(si);
                    ImGui::SetItemTooltip("Drop the fixed offset from the file and align this process automatically.");
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    }

    // ---- threads and fibers: show / hide by name ----
    apply_track_filter_click(false);  // (also while the list is closed)
    if (!model_.streams().empty() && ImGui::CollapsingHeader("Threads and fibers", ImGuiTreeNodeFlags_DefaultOpen))
        draw_track_filter();
}

void App::apply_track_filter_click(bool now) {
    // (The second click of a double-click ends: its release no longer needs skipping.)
    if (track_filter_skip_release_ && !ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
        !ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        track_filter_skip_release_ = false;
    if (!track_filter_click_) return;
    // Another click that does not make a double-click (anywhere): the pending one was a single click.
    if ((ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) ||
        ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        now = true;
    if (!now && ImGui::GetTime() - track_filter_click_t_ <= double(ImGui::GetIO().MouseDoubleClickTime)) return;
    track_filter_click_ = false;
    Timeline& tl = timeline_;
    tl.set_name_hidden(track_filter_click_fiber_, track_filter_click_name_,
                       !tl.name_hidden(track_filter_click_fiber_, track_filter_click_name_));
}

void App::draw_track_filter() {
    Timeline& tl = timeline_;
    const auto& rel = tl.filter_relevance();  // (refreshes the entries first)
    const auto& entries = tl.filter_entries();
    const float fs = ImGui::GetFontSize();
    ImGui::PushID("track_filter");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##text", "filter names: a, b, -c", track_filter_.InputBuf,
                                 IM_ARRAYSIZE(track_filter_.InputBuf)))
        track_filter_.Build();
    ImGui::SetItemTooltip(
        "Case-insensitive substrings. Comma-separated terms: a name matching any is listed;\n"
        "a term starting with - excludes names containing it.");
    ImGui::RadioButton("all", &track_filter_kind_, 0);
    ImGui::SetItemTooltip("List thread names and fiber groups.");
    ImGui::SameLine();
    ImGui::RadioButton("threads", &track_filter_kind_, 1);
    ImGui::SetItemTooltip("List thread names only (threads with the same name share an entry).");
    ImGui::SameLine();
    ImGui::RadioButton("fibers", &track_filter_kind_, 2);
    ImGui::SetItemTooltip("List fiber groups only (fibers grouped by coroutine function).");
    ImGui::SameLine();
    ImGui::Checkbox("hidden", &track_filter_hidden_only_);
    ImGui::SetItemTooltip("List only hidden names.");

    // Matching entries, rebuilt when the entries, the hidden names, which of them change the timeline or the filter
    // inputs changed. The names that change the timeline when toggled come first (each part sorted by name).
    auto kind_ok = [&](const Timeline::FilterEntry& e) {
        return track_filter_kind_ == 0 || (track_filter_kind_ == 2) == e.fiber;
    };
    auto relevant = [&](uint32_t i) { return i >= rel.size() || rel[i] != 0; };
    uint64_t key = tl.filter_version() * 1099511628211ull ^ entries.size();
    key = (key ^ tl.filter_relevance_version()) * 1099511628211ull;
    key = key * 31 + uint64_t(track_filter_kind_) * 2 + (track_filter_hidden_only_ ? 1 : 0);
    for (const char* c = track_filter_.InputBuf; *c; ++c) key = key * 131 + uint8_t(*c);
    if (key != track_filter_key_) {
        track_filter_key_ = key;
        track_filter_rows_.clear();
        std::vector<uint32_t> others;
        for (uint32_t i = 0; i < entries.size(); ++i) {
            const Timeline::FilterEntry& e = entries[i];
            if (!kind_ok(e) || (track_filter_hidden_only_ && !e.hidden)) continue;
            if (!track_filter_.PassFilter(e.name.data(), e.name.data() + e.name.size())) continue;
            (relevant(i) ? track_filter_rows_ : others).push_back(i);
        }
        track_filter_split_ = track_filter_rows_.size();
        track_filter_rows_.insert(track_filter_rows_.end(), others.begin(), others.end());
    }
    size_t hidden_all = 0;
    for (const auto& e : entries) hidden_all += e.hidden ? 1 : 0;

    // Bulk actions on the listed names (set_name_hidden does not touch the entries; their flags follow next frame).
    const size_t n = track_filter_rows_.size();
    ImGui::BeginDisabled(n == 0);
    if (ImGui::SmallButton("show listed")) {
        for (uint32_t i : track_filter_rows_) tl.set_name_hidden(entries[i].fiber, entries[i].name, false);
    }
    ImGui::SetItemTooltip("Show the %zu names listed.", n);
    ImGui::SameLine();
    if (ImGui::SmallButton("hide listed")) {
        for (uint32_t i : track_filter_rows_) tl.set_name_hidden(entries[i].fiber, entries[i].name, true);
    }
    ImGui::SetItemTooltip("Hide the %zu names listed.", n);
    ImGui::SameLine();
    if (ImGui::SmallButton("only listed")) {
        std::vector<uint8_t> listed(entries.size(), 0);
        for (uint32_t i : track_filter_rows_) listed[i] = 1;
        for (uint32_t i = 0; i < entries.size(); ++i)
            if (kind_ok(entries[i]))  // the other kind is left alone
                tl.set_name_hidden(entries[i].fiber, entries[i].name, !listed[i]);
    }
    ImGui::SetItemTooltip("Show the %zu names listed and hide every other %s.", n,
                          track_filter_kind_ == 1   ? "thread name"
                          : track_filter_kind_ == 2 ? "fiber group"
                                                    : "thread name and fiber group");
    ImGui::EndDisabled();
    text_disabled_tip(nullptr, "%zu of %zu listed, %zu hidden", n, entries.size(), hidden_all);
    if (tl.hidden_name_count() > 0) {
        ImGui::SameLine();
        if (ImGui::SmallButton("show all")) tl.show_all_names();
        ImGui::SetItemTooltip("Show every hidden thread name and fiber group again.");
    }

    // Why toggling a name can leave the timeline unchanged (the divider row and the tooltips).
    std::string why;
    if (tl.focus_active()) why = "not among the arranged tracks ('only these')";
    else if (tl.settings.hide_idle_tracks) why = "nothing of them in the view ('Hide idle tracks')";
    bool any_hidden_process = false;
    for (uint32_t si = 0; si < model_.streams().size(); ++si)
        any_hidden_process = any_hidden_process || !tl.stream_visible(si);
    if (any_hidden_process) why += why.empty() ? "in hidden processes" : ", or in hidden processes";

    // The list: a checkbox per name (visible = checked), clipped to the rows on screen. The names that change the
    // timeline when toggled come first, on a tinted background, then a divider row and the others, dimmed.
    const size_t split = std::min(track_filter_split_, n);
    const bool divided = split < n;
    // Height: all rows if they fit, else down to the bottom of the Sources panel (the list is its last section), but
    // at least a few rows (then the panel scrolls). The space left is measured without the panel's scroll offset,
    // so scrolling the panel does not grow the list.
    const float row_h = ImGui::GetFrameHeightWithSpacing();
    const size_t n_rows = n + (divided ? 1 : 0);
    const float pad_y = ImGui::GetStyle().WindowPadding.y;
    const float all_h = row_h * float(std::max<size_t>(n_rows, 3)) + pad_y * 2;
    const float min_h = row_h * 6 + pad_y * 2;
    const float room_h = ImGui::GetWindowHeight() - ImGui::GetCursorPosY() - pad_y;
    const float list_h = std::min(all_h, std::max(min_h, std::floor(room_h)));
    if (ImGui::BeginChild("##list", ImVec2(0, list_h), ImGuiChildFlags_Borders)) {
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(n_rows), row_h);
        while (clip.Step()) {
            for (int k = clip.DisplayStart; k < clip.DisplayEnd; ++k) {
                if (divided && size_t(k) == split) {
                    // Divider: a line with a caption, aligned with the rows' frame height.
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    const float w = ImGui::GetContentRegionAvail().x;
                    const char* caption = "not in the timeline now";
                    const ImVec2 ts = ImGui::CalcTextSize(caption);
                    const float cy = p.y + ImGui::GetFrameHeight() * 0.5f;
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const ImU32 dim = ImGui::GetColorU32(ImGuiCol_TextDisabled);
                    dl->AddText(ImVec2(p.x, cy - ts.y * 0.5f), dim, caption);
                    if (p.x + ts.x + fs * 0.5f < p.x + w)
                        dl->AddLine(ImVec2(p.x + ts.x + fs * 0.5f, cy), ImVec2(p.x + w, cy),
                                    ImGui::GetColorU32(ImGuiCol_Separator));
                    ImGui::Dummy(ImVec2(w, ImGui::GetFrameHeight()));
                    ImGui::SetItemTooltip(
                        "Showing or hiding the names below changes nothing in the timeline right now:\n%s.\n"
                        "Those above have tracks in the timeline (or would have, if shown).",
                        why.empty() ? "none of their tracks is laid out" : why.c_str());
                    continue;
                }
                const size_t idx = divided && size_t(k) > split ? size_t(k) - 1 : size_t(k);
                const uint32_t i = track_filter_rows_[idx];
                if (i >= entries.size()) continue;
                const Timeline::FilterEntry& e = entries[i];
                const bool in_timeline = idx < split;
                if (divided && in_timeline) {
                    // Tint behind the row (the names that matter now).
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    const float w = ImGui::GetContentRegionAvail().x;
                    ImVec4 tint = ImGui::GetStyleColorVec4(ImGuiCol_Header);
                    tint.w *= 0.45f;
                    ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + w, p.y + ImGui::GetFrameHeight()),
                                                              ImGui::ColorConvertFloat4ToU32(tint),
                                                              ImGui::GetStyle().FrameRounding);
                }
                ImGui::PushID(k);
                // The names below the divider dimmed as a whole (checkbox, name, count); hidden ones stay darker.
                const bool dim = divided && !in_timeline;
                if (dim) ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.55f);
                // A click on the name waiting for the double-click time: shown as done already.
                const bool click_pending =
                    track_filter_click_ && track_filter_click_fiber_ == e.fiber && track_filter_click_name_ == e.name;
                const bool hidden = e.hidden != click_pending;
                bool vis = !hidden;
                if (ImGui::Checkbox("##vis", &vis)) {
                    if (click_pending) track_filter_click_ = false;
                    tl.set_name_hidden(e.fiber, e.name, !vis);
                }
                ImGui::SameLine();
                // Name (fiber groups drop leading scopes first) and the count, the rest of the row toggles too.
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float w = std::max(fs * 4, ImGui::GetContentRegionAvail().x);
                char cnt[48];
                if (e.processes > 1) std::snprintf(cnt, sizeof(cnt), "x%u / %u proc", e.tracks, e.processes);
                else std::snprintf(cnt, sizeof(cnt), "x%u", e.tracks);
                const float cw = ImGui::CalcTextSize(cnt).x;
                // (The icon tells thread names from fiber groups, as in the timeline's labels.)
                const float icon_w = track_icon_advance();
                const float name_w = std::max(fs, w - icon_w - cw - fs * 0.8f);
                const ImU32 col = hidden    ? ImGui::GetColorU32(ImGuiCol_TextDisabled)
                                  : e.async ? kAsyncNameCol
                                  : e.fiber ? kFiberNameCol
                                            : ImGui::GetColorU32(ImGuiCol_Text);
                const std::string shown =
                    e.fiber ? elide_scopes(e.name.size() <= 256 ? std::string_view(e.name)
                                                                : std::string_view(e.name).substr(0, 256),
                                           name_w)
                            : e.name;
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float ty = p.y + ImGui::GetStyle().FramePadding.y;
                draw_track_icon(dl, p.x, ty,
                                e.async   ? TrackIcon::Async
                                : e.fiber ? TrackIcon::Fiber
                                          : TrackIcon::Thread,
                                e.fiber && !hidden ? col : ImGui::GetColorU32(ImGuiCol_TextDisabled));
                const float nx = p.x + icon_w;
                ImGui::PushStyleColor(ImGuiCol_Text, col);
                ImGui::RenderTextEllipsis(dl, ImVec2(nx, ty), ImVec2(nx + name_w, ty + fs), nx + name_w, nx + name_w,
                                          shown.data(), shown.data() + shown.size(), nullptr);
                ImGui::PopStyleColor();
                dl->AddText(ImVec2(p.x + w - cw, ty), ImGui::GetColorU32(ImGuiCol_TextDisabled), cnt);
                // Click: show / hide (once it is no double-click); double-click: go to it in the timeline.
                const bool pressed = ImGui::InvisibleButton("##row", ImVec2(w, ImGui::GetFrameHeight()));
                const bool row_hovered = ImGui::IsItemHovered();
                if (row_hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    if (click_pending) track_filter_click_ = false;  // (its first click)
                    else apply_track_filter_click(true);             // (another row's: a single click)
                    track_filter_skip_release_ = true;
                    tl.go_to_name(e.fiber, e.name);
                } else if (pressed && track_filter_skip_release_) {
                    track_filter_skip_release_ = false;
                } else if (pressed) {
                    apply_track_filter_click(true);
                    track_filter_click_ = true;
                    track_filter_click_fiber_ = e.fiber;
                    track_filter_click_name_ = e.name;
                    track_filter_click_t_ = ImGui::GetTime();
                }
                if (dim) ImGui::PopStyleVar();  // (not for the tooltip and the menu)
                if (ImGui::BeginPopupContextItem("##row_ctx")) {
                    const std::string_view title = std::string_view(e.name).substr(0, utf8_prefix_bytes(e.name, 80));
                    ImGui::TextUnformatted(title.data(), title.data() + title.size());
                    if (title.size() < e.name.size()) {
                        ImGui::SameLine(0, 0);
                        ImGui::TextUnformatted("...");
                    }
                    ImGui::Separator();
                    if (ImGui::MenuItem("Go to in timeline", "double-click")) tl.go_to_name(e.fiber, e.name);
                    ImGui::SetItemTooltip(
                        "Scroll the timeline to %s (the time range stays).\n"
                        "Again: the next one below it.",
                        e.fiber ? "this group" : "a thread of this name");
                    if (ImGui::MenuItem(hidden ? "Show" : "Hide")) tl.set_name_hidden(e.fiber, e.name, !hidden);
                    ImGui::EndPopup();
                } else if (row_hovered) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(fs * 40);
                    ImGui::TextUnformatted(e.name.c_str());
                    ImGui::PopTextWrapPos();
                    if (e.async)
                        ImGui::TextDisabled("async group: %u operations in %u process%s", e.tracks, e.processes,
                                            e.processes == 1 ? "" : "es");
                    else if (e.fiber)
                        ImGui::TextDisabled("fiber group: %u fibers in %u process%s", e.tracks, e.processes,
                                            e.processes == 1 ? "" : "es");
                    else
                        ImGui::TextDisabled("thread name: %u track%s in %u process%s", e.tracks,
                                            e.tracks == 1 ? "" : "s", e.processes, e.processes == 1 ? "" : "es");
                    ImGui::TextDisabled("%s; click to %s, double-click to go to it in the timeline",
                                        hidden ? "hidden" : "shown", hidden ? "show" : "hide");
                    if (divided && !in_timeline)
                        ImGui::TextDisabled("Not in the timeline now (%s):\ntoggling it changes nothing there yet.",
                                            why.empty() ? "no track laid out" : why.c_str());
                    ImGui::EndTooltip();
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopID();
}

}  // namespace svkt::viewer
