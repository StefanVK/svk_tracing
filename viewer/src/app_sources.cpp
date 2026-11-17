// App: sources (files, live connections, discovery, synthetic data) and the Sources panel.
#include "app.hpp"

#include "format.hpp"
#include "timeline_util.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // RenderTextEllipsis
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace svkt::viewer {

using namespace svkt::reader;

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

bool App::connect(const std::string& endpoint) {
    std::string host;
    uint16_t port = 0;
    if (!parse_host_port(endpoint, host, port)) {
        log("invalid endpoint '" + endpoint + "' (expected host[:port])");
        return false;
    }
    ConnectionOptions o;
    o.host = host;
    o.port = port;
    auto conn = std::make_shared<Connection>(o);
    if (!conn->start()) {
        log("cannot start connection to " + endpoint);
        return false;
    }
    SessionUi s;
    s.conn = conn;
    s.endpoint = conn->endpoint();
    s.source = model_.add_connection(conn);
    s.last_ns = monotonic_ns();
    sessions_.push_back(std::move(s));
    log("connecting to " + conn->endpoint());
    if (!timeline_.user_navigated()) timeline_.follow_live = true;
    return true;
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
    // Connection responses and rates.
    for (SessionUi& s : sessions_) {
        for (auto& r : s.conn->take_responses()) {
            const char* st = r.status == proto::ResponseStatus::Ok        ? "ok"
                             : r.status == proto::ResponseStatus::Refused ? "refused"
                                                                          : "failed";
            std::string line = "save request #" + std::to_string(r.request_id) + " " + st + ": " + r.message;
            s.responses.push_back(line);
            log(s.endpoint + ": " + line);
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
void App::draw_sources_panel() {
    const float fs = ImGui::GetFontSize();
    // ---- discovery ----
    if (ImGui::CollapsingHeader("Discovered producers", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (!discovery_) {
            ImGui::TextDisabled("discovery disabled");
        } else {
            const auto list = discovery_->producers();
            if (list.empty()) ImGui::TextDisabled("none found (multicast + %s)", discovery_->registry_dir().c_str());
            for (size_t i = 0; i < list.size(); ++i) {
                const ProducerInfo& p = list[i];
                ImGui::PushID(static_cast<int>(i));
                bool connected = false;
                for (const auto& s : sessions_) {
                    const ConnState st = s.conn->status().state;
                    if (s.endpoint == p.endpoint() && st != ConnState::Closed && st != ConnState::Failed)
                        connected = true;
                }
                ImGui::BeginDisabled(connected);
                if (ImGui::SmallButton(connected ? "connected" : "connect")) connect(p.endpoint());
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::Text("%s", p.ann.process_name.c_str());
                ImGui::SameLine();
                ImGui::TextDisabled("pid %u  %s%s", p.ann.pid, p.endpoint().c_str(), p.ann.busy ? "  (busy)" : "");
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("host %s\ninstance %016" PRIx64 "\nclock domain %s\nvia %s%s",
                                      p.ann.host_name.c_str(), p.ann.instance_id, p.ann.clock_domain_id.c_str(),
                                      p.via_multicast ? "multicast " : "", p.via_registry ? "registry" : "");
                ImGui::PopID();
            }
            const std::string err = discovery_->multicast_error();
            if (!err.empty()) ImGui::TextDisabled("multicast: %s", err.c_str());
        }
        ImGui::SetNextItemWidth(-fs * 5.5f);
        const bool enter =
            ImGui::InputText("##endpoint", connect_buf_, sizeof(connect_buf_), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (ImGui::Button("Connect") || enter) connect(connect_buf_);
    }

    // ---- live sessions ----
    size_t reconnect = SIZE_MAX, remove = SIZE_MAX;
    if (!sessions_.empty() && ImGui::CollapsingHeader("Live sessions", ImGuiTreeNodeFlags_DefaultOpen)) {
        for (size_t i = 0; i < sessions_.size(); ++i) {
            SessionUi& s = sessions_[i];
            ImGui::PushID(static_cast<int>(i) + 1000);
            const ConnectionStatus st = s.conn->status();
            const bool active = st.state == ConnState::Connecting || st.state == ConnState::Handshake ||
                                st.state == ConnState::Streaming;
            const ImVec4 sc = st.state == ConnState::Streaming ? ImVec4(0.4f, 0.9f, 0.4f, 1)
                              : st.state == ConnState::Failed  ? ImVec4(1, 0.4f, 0.4f, 1)
                                                               : ImVec4(0.9f, 0.8f, 0.4f, 1);
            ImGui::TextColored(sc, "%s", conn_state_name(st.state));
            ImGui::SameLine();
            ImGui::Text("%s", st.have_hello ? st.hello.process_name.c_str() : "?");
            ImGui::SameLine();
            ImGui::TextDisabled("%s", s.endpoint.c_str());
            if (!st.error.empty()) ImGui::TextColored(ImVec4(1, 0.5f, 0.5f, 1), "%s", st.error.c_str());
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
            uint64_t dropped = 0;
            const SourceInfo& si = model_.sources()[s.source];
            for (uint32_t sx : si.streams)
                if (sx < model_.streams().size()) dropped += model_.stream(sx).dropped_count();
            if (dropped || st.backpressure_events)
                ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "dropped %s, backpressure x%" PRIu64,
                                   format_count(dropped).c_str(), st.backpressure_events);
            if (st.offset_valid)
                ImGui::TextDisabled(
                    "ping offset %s, rtt %s%s (%zu pongs)", format_duration_precise(st.offset_ns).c_str(),
                    format_duration(int64_t(st.rtt_ns)).c_str(), st.offset_frozen ? "" : " (settling)", st.pongs);
            for (uint32_t sx : si.streams) {
                if (sx >= model_.streams().size()) continue;
                const Stream& sm = model_.stream(sx);
                ImGui::TextDisabled("alignment: %s%s", align_method_name(sm.alignment.method),
                                    sm.alignment.approximate ? " (approx.)" : "");
                if (st.refinement_available) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("apply refined offset")) model_.apply_alignment_refinement(sx);
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("A later ping had a much lower round trip; apply its offset (logged).");
                }
            }
            if (active) {
                if (ImGui::SmallButton("Disconnect")) {
                    model_.close_source(s.source);
                    log("disconnected " + s.endpoint);
                }
                const bool can_save = st.have_hello && (st.hello.capabilities & proto::caps::SaveRequest);
                const bool can_level = st.have_hello && (st.hello.capabilities & proto::caps::SetStreamLevel);
                ImGui::BeginDisabled(!can_save);
                ImGui::SetNextItemWidth(fs * 6);
                ImGui::InputTextWithHint("##tag", "tag", s.tag, sizeof(s.tag));
                ImGui::SameLine();
                ImGui::SetNextItemWidth(fs * 6);
                ImGui::Combo("##fmt", &s.format, ".svkt\0JSON\0");
                ImGui::SameLine();
                if (ImGui::SmallButton("Save on producer")) {
                    uint32_t rid = 0;
                    if (s.conn->save_request(s.format == 0 ? proto::SaveFormat::Native : proto::SaveFormat::ChromeJson,
                                             s.tag, &rid))
                        log(s.endpoint + ": save request #" + std::to_string(rid) + " sent");
                    else log(s.endpoint + ": save request not possible");
                }
                ImGui::EndDisabled();
                if (!can_save && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip("the producer does not advertise SaveRequest");
                ImGui::BeginDisabled(!can_level);
                ImGui::SetNextItemWidth(fs * 8);
                if (ImGui::Combo("stream level", &s.level, "Detail\0Normal\0Important\0Critical\0"))
                    s.conn->set_stream_level(static_cast<uint8_t>(s.level));
                ImGui::EndDisabled();
            } else {
                if (ImGui::SmallButton("Reconnect")) reconnect = i;
                ImGui::SameLine();
                if (ImGui::SmallButton("Remove")) remove = i;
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
        const std::string ep = sessions_[reconnect].endpoint;
        sessions_.erase(sessions_.begin() + static_cast<ptrdiff_t>(reconnect));
        connect(ep);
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
                ImGui::TextDisabled("%s, %zu stream%s%s", format_bytes(si.bytes).c_str(), si.streams.size(),
                                    si.streams.size() == 1 ? "" : "s",
                                    si.done                    ? ""
                                    : is_endless_source(si.id) ? " (streaming)"
                                                               : " (loading)");
            }
            if (!si.error.empty()) ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "%s", si.error.c_str());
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
            ImGui::SameLine();
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, p.y + 3), ImVec2(p.x + 4, p.y + fs + 1),
                                                      col32(timeline_.stream_color(si)));
            ImGui::Dummy(ImVec2(6, 1));
            ImGui::SameLine();
            const bool open =
                ImGui::TreeNodeEx("##proc", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", s.display_name().c_str());
            if (open) {
                ImGui::TextDisabled("%s  |  %s", s.info.host_name.c_str(), s.info.client_library.c_str());
                ImGui::TextDisabled("%s zones, %s events%s", format_count(s.zone_count()).c_str(),
                                    format_count(s.event_count()).c_str(), s.live ? ", live" : "");
                if (s.dropped_count())
                    ImGui::TextColored(ImVec4(1, 0.6f, 0.4f, 1), "%s records dropped by the producer",
                                       format_count(s.dropped_count()).c_str());
                if (s.malformed_count())
                    ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s malformed records skipped",
                                       format_count(s.malformed_count()).c_str());
                ImGui::Text("alignment: %s", align_method_name(s.alignment.method));
                ImGui::SameLine();
                ImGui::TextDisabled("%s%s", format_duration_precise(s.alignment.offset_ns).c_str(),
                                    s.alignment.approximate ? " approx." : "");
                if (s.alignment.method == proto::AlignMethod::Ping) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("rtt %s", format_duration(int64_t(s.alignment.rtt_ns)).c_str());
                }
                if (!s.synchronized()) ImGui::TextColored(ImVec4(1, 0.7f, 0.3f, 1), "clock unsynchronised");
                double off_us = double(s.user_offset_ns) / 1e3;
                ImGui::SetNextItemWidth(fs * 9);
                if (ImGui::DragScalar("offset (us)", ImGuiDataType_Double, &off_us,
                                      float(std::max(0.001, timeline_.ns_per_px() / 1e3)), nullptr, nullptr, "%.3f"))
                    model_.set_user_offset(si, static_cast<int64_t>(std::llround(off_us * 1e3)));
                ImGui::SameLine();
                if (ImGui::SmallButton("reset")) model_.set_user_offset(si, 0);
                if (ImGui::SmallButton("up")) timeline_.move_stream(si, -1);
                ImGui::SameLine();
                if (ImGui::SmallButton("down")) timeline_.move_stream(si, +1);
                ImGui::SameLine();
                if (s.alignment.method == proto::AlignMethod::Manual && ImGui::SmallButton("auto alignment"))
                    model_.reset_alignment(si);
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    }

    // ---- threads and fibers: show / hide by name ----
    if (!model_.streams().empty() && ImGui::CollapsingHeader("Threads and fibers", ImGuiTreeNodeFlags_DefaultOpen))
        draw_track_filter();
}

void App::draw_track_filter() {
    Timeline& tl = timeline_;
    const auto& entries = tl.filter_entries();
    const float fs = ImGui::GetFontSize();
    ImGui::PushID("track_filter");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##text", "filter names: a, b, -c", track_filter_.InputBuf,
                                 IM_ARRAYSIZE(track_filter_.InputBuf)))
        track_filter_.Build();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "Case-insensitive substrings. Comma-separated terms: a name matching any is listed;\n"
            "a term starting with - excludes names containing it.");
    ImGui::RadioButton("all", &track_filter_kind_, 0);
    ImGui::SameLine();
    ImGui::RadioButton("threads", &track_filter_kind_, 1);
    ImGui::SameLine();
    ImGui::RadioButton("fibers", &track_filter_kind_, 2);
    ImGui::SameLine();
    ImGui::Checkbox("hidden", &track_filter_hidden_only_);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("List only hidden names");

    // Matching entries, rebuilt when the entries, the hidden names or the filter inputs changed.
    auto kind_ok = [&](const Timeline::FilterEntry& e) {
        return track_filter_kind_ == 0 || (track_filter_kind_ == 2) == e.fiber;
    };
    uint64_t key = tl.filter_version() * 1099511628211ull ^ entries.size();
    key = key * 31 + uint64_t(track_filter_kind_) * 2 + (track_filter_hidden_only_ ? 1 : 0);
    for (const char* c = track_filter_.InputBuf; *c; ++c) key = key * 131 + uint8_t(*c);
    if (key != track_filter_key_) {
        track_filter_key_ = key;
        track_filter_rows_.clear();
        for (uint32_t i = 0; i < entries.size(); ++i) {
            const Timeline::FilterEntry& e = entries[i];
            if (!kind_ok(e) || (track_filter_hidden_only_ && !e.hidden)) continue;
            if (!track_filter_.PassFilter(e.name.data(), e.name.data() + e.name.size())) continue;
            track_filter_rows_.push_back(i);
        }
    }
    size_t hidden_all = 0;
    for (const auto& e : entries) hidden_all += e.hidden ? 1 : 0;

    // Bulk actions on the listed names (set_name_hidden does not touch the entries; their flags follow next frame).
    const size_t n = track_filter_rows_.size();
    ImGui::BeginDisabled(n == 0);
    if (ImGui::SmallButton("show listed")) {
        for (uint32_t i : track_filter_rows_) tl.set_name_hidden(entries[i].fiber, entries[i].name, false);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Show the %zu names listed", n);
    ImGui::SameLine();
    if (ImGui::SmallButton("hide listed")) {
        for (uint32_t i : track_filter_rows_) tl.set_name_hidden(entries[i].fiber, entries[i].name, true);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Hide the %zu names listed", n);
    ImGui::SameLine();
    if (ImGui::SmallButton("only listed")) {
        std::vector<uint8_t> listed(entries.size(), 0);
        for (uint32_t i : track_filter_rows_) listed[i] = 1;
        for (uint32_t i = 0; i < entries.size(); ++i)
            if (kind_ok(entries[i]))  // the other kind is left alone
                tl.set_name_hidden(entries[i].fiber, entries[i].name, !listed[i]);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Show the %zu names listed and hide every other %s", n,
                          track_filter_kind_ == 1   ? "thread name"
                          : track_filter_kind_ == 2 ? "fiber group"
                                                    : "thread name and fiber group");
    ImGui::EndDisabled();
    ImGui::TextDisabled("%zu of %zu listed, %zu hidden", n, entries.size(), hidden_all);
    if (tl.hidden_name_count() > 0) {
        ImGui::SameLine();
        if (ImGui::SmallButton("show all")) tl.show_all_names();
    }

    // The list: a checkbox per name (visible = checked), clipped to the rows on screen.
    const float row_h = ImGui::GetFrameHeightWithSpacing();
    const float list_h = row_h * float(std::clamp<size_t>(n, 3, 14)) + ImGui::GetStyle().WindowPadding.y * 2;
    if (ImGui::BeginChild("##list", ImVec2(0, list_h), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeY)) {
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(n), row_h);
        while (clip.Step()) {
            for (int k = clip.DisplayStart; k < clip.DisplayEnd; ++k) {
                const uint32_t i = track_filter_rows_[size_t(k)];
                if (i >= entries.size()) continue;
                const Timeline::FilterEntry& e = entries[i];
                ImGui::PushID(k);
                bool vis = !e.hidden;
                if (ImGui::Checkbox("##vis", &vis)) tl.set_name_hidden(e.fiber, e.name, !vis);
                ImGui::SameLine();
                // Name (fiber groups drop leading scopes first) and the count, the rest of the row toggles too.
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float w = std::max(fs * 4, ImGui::GetContentRegionAvail().x);
                char cnt[48];
                if (e.processes > 1) std::snprintf(cnt, sizeof(cnt), "x%u / %u proc", e.tracks, e.processes);
                else std::snprintf(cnt, sizeof(cnt), "x%u", e.tracks);
                const float cw = ImGui::CalcTextSize(cnt).x;
                const float name_w = std::max(fs, w - cw - fs * 0.8f);
                const ImU32 col = e.hidden  ? ImGui::GetColorU32(ImGuiCol_TextDisabled)
                                  : e.fiber ? IM_COL32(170, 200, 240, 255)
                                            : ImGui::GetColorU32(ImGuiCol_Text);
                const std::string shown =
                    e.fiber ? elide_scopes(e.name.size() <= 256 ? std::string_view(e.name)
                                                                : std::string_view(e.name).substr(0, 256),
                                           name_w)
                            : e.name;
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float ty = p.y + ImGui::GetStyle().FramePadding.y;
                ImGui::PushStyleColor(ImGuiCol_Text, col);
                ImGui::RenderTextEllipsis(dl, ImVec2(p.x, ty), ImVec2(p.x + name_w, ty + fs), p.x + name_w,
                                          p.x + name_w, shown.data(), shown.data() + shown.size(), nullptr);
                ImGui::PopStyleColor();
                dl->AddText(ImVec2(p.x + w - cw, ty), ImGui::GetColorU32(ImGuiCol_TextDisabled), cnt);
                if (ImGui::InvisibleButton("##row", ImVec2(w, ImGui::GetFrameHeight())))
                    tl.set_name_hidden(e.fiber, e.name, !e.hidden);
                if (ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(fs * 40);
                    ImGui::TextUnformatted(e.name.c_str());
                    ImGui::PopTextWrapPos();
                    if (e.fiber)
                        ImGui::TextDisabled("fiber group: %u fibers in %u process%s", e.tracks, e.processes,
                                            e.processes == 1 ? "" : "es");
                    else
                        ImGui::TextDisabled("thread name: %u track%s in %u process%s", e.tracks,
                                            e.tracks == 1 ? "" : "s", e.processes, e.processes == 1 ? "" : "es");
                    ImGui::TextDisabled("%s; click to %s", e.hidden ? "hidden" : "shown", e.hidden ? "show" : "hide");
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
