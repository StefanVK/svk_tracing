// App: frame orchestration, main layout, menus, toolbar, status bar, shortcuts, dialogs, jobs.
#include "app.hpp"

#include "format.hpp"
#include "timeline_util.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // ClosePopupsExceptModals
#include <svkt/auth.hpp>
#include <svkt/reader/export.hpp>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <utility>

namespace svkt::viewer {

extern const unsigned char kFontRoboto[];
extern const size_t kFontRobotoSize;

using namespace svkt::reader;

namespace {

// Bytes of a memory budget given in MiB (the settings field): NaN / negative -> 0 (none); clamped so the byte count
// fits size_t (a float of SIZE_MAX >> 20 rounds up to 2^44, whose byte count would not fit: clamp in double).
uint64_t budget_mib_to_bytes(float mib) {
    if (!(mib > 0)) return 0;
    const double b = std::min(double(mib), double(SIZE_MAX >> 20)) * 1048576.0;
    return b < 1.0 ? 1 : static_cast<uint64_t>(b);
}

// Tooltips shared by the View menu and the toolbar.
constexpr const char* kFollowLiveHelp =
    "Keep the newest data at the right edge while live sources stream (L).\n"
    "Zooming with the wheel or W/S keeps following;\n"
    "panning, zoom to range, zoom to zone and fit all stop it.";
constexpr const char* kAllFlowsHelp =
    "Draw the flow arrows of every zone in the visible range (G), up to 'max flows in view' (View > Settings).\n"
    "Off: only the arrows of the hovered or selected zone.";
constexpr const char* kHideIdleHelp =
    "Show only threads, fibers and depth rows with something in the visible time range (H).\n"
    "The selected zone's track and arranged tracks stay. While you pan or zoom, rows that go\n"
    "idle stay for a moment (View > Settings, 'keep idle tracks').";
constexpr const char* kMsgWindowHelp =
    "A movable window with the log messages of the selected time range,\n"
    "or while there is none, of the time the timeline shows (M).";
constexpr const char* kBackHelp =
    "Back to the previous selection (Alt+Left, the mouse's back button), as in a browser:\n"
    "selects it again and brings it into view. Clearing the selection is not a step.";
constexpr const char* kForwardHelp =
    "Forward to the next selection again after going back (Alt+Right, the mouse's forward button).";
constexpr const char* kNoRangeHelp = "No time range selected: right-drag or Shift+drag in the timeline to select one.";
constexpr const char* kNextProblemHelp =
    "Go to the next warning or error (E): after the selected zone or problem, else from the start of the view.\n"
    "Selects it and centres the view on it.";
constexpr const char* kPrevProblemHelp =
    "Go to the previous warning or error (Shift+E): before the selected zone or problem, else from the end of the "
    "view.\nSelects it and centres the view on it.";
constexpr const char* kErrorsOnlyHelp = "Next / previous problem (E / Shift+E) skip warnings and go to errors only.";
constexpr const char* kThisTrackHelp =
    "Next / previous problem (E / Shift+E) stay on the track of the selected zone or problem.";

// Scripts the embedded Roboto covers: Latin (incl. extended and Vietnamese), Greek, Cyrillic, punctuation, symbols.
const ImWchar kRobotoRanges[] = {0x0020, 0x024F, 0x0370, 0x03FF, 0x0400, 0x052F, 0x1E00, 0x1EFF, 0x2000, 0x206F, 0x20A0,
                                 0x20CF, 0x2100, 0x214F, 0x2190, 0x21FF, 0x2200, 0x22FF, 0xFFFD, 0xFFFD, 0};
// Merged from a system font when one is installed: Hebrew, Arabic (drawn left to right, without shaping).
const ImWchar kRtlRanges[] = {0x0590, 0x05FF, 0x0600, 0x06FF, 0};

bool readable_font_file(const char* path) {
    // Only reasonably sized regular files (ImGui loads the whole file and asserts on a missing one).
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    const bool ok = std::fseek(f, 0, SEEK_END) == 0 && std::ftell(f) > 1024 && std::ftell(f) < (64l << 20);
    std::fclose(f);
    return ok;
}

const char* first_font(std::initializer_list<const char*> candidates) {
    for (const char* c : candidates)
        if (readable_font_file(c)) return c;
    return nullptr;
}

void add_ui_fonts(float px, bool system_fallbacks) {
    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;  // the TTF lives in static storage
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    ImFont* f = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(kFontRoboto),
                                               static_cast<int>(kFontRobotoSize), px, &cfg, kRobotoRanges);
    if (!f) {
        ImFontConfig dc;
        dc.SizePixels = px;
        io.Fonts->AddFontDefault(&dc);
        return;
    }
    if (!system_fallbacks) return;
    // Names (threads, zones, messages) are UTF-8 in any script: merge glyphs for scripts Roboto lacks from fonts the
    // system already has, so such names are readable instead of "????" (best effort; missing fonts are skipped).
    ImFontConfig merge;
    merge.MergeMode = true;
    merge.OversampleH = 1;
    merge.OversampleV = 1;
    if (const char* cjk = first_font(
            {"C:/Windows/Fonts/msyh.ttc", "C:/Windows/Fonts/msyh.ttf", "C:/Windows/Fonts/YuGothM.ttc",
             "C:/Windows/Fonts/simsun.ttc", "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
             "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
             "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
             "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc", "/System/Library/Fonts/Hiragino Sans GB.ttc"}))
        io.Fonts->AddFontFromFileTTF(cjk, px, &merge, io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    if (const char* rtl = first_font({"C:/Windows/Fonts/segoeui.ttf", "C:/Windows/Fonts/arial.ttf",
                                      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                      "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                                      "/System/Library/Fonts/Supplemental/Arial.ttf"}))
        io.Fonts->AddFontFromFileTTF(rtl, px, &merge, kRtlRanges);
}

}  // namespace

bool setup_fonts_and_style(float scale) {
    if (!(scale > 0.25f && scale < 8.0f)) scale = 1.0f;
    ImGuiIO& io = ImGui::GetIO();
    const float px = std::round(15.0f * scale);
    io.Fonts->Clear();
    add_ui_fonts(px, true);
    if (!io.Fonts->Build()) {
        // A system font that stb_truetype cannot use must not cost the UI its font.
        io.Fonts->Clear();
        add_ui_fonts(px, false);
        io.Fonts->Build();
    }
    io.Fonts->ClearInputData();  // the glyphs are in the atlas now: drop the loaded font files (tens of MB for CJK)
    const bool f = !io.Fonts->Fonts.empty();
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.WindowRounding = 4;
    style.ChildRounding = 0;
    style.FrameRounding = 3;
    style.PopupRounding = 4;
    style.GrabRounding = 3;
    style.TabRounding = 3;
    style.ScrollbarRounding = 4;
    style.FramePadding = ImVec2(6, 3);
    style.ItemSpacing = ImVec2(7, 4);
    style.WindowPadding = ImVec2(8, 6);
    style.ScrollbarSize = 13;
    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.105f, 0.11f, 0.13f, 1.0f);
    c[ImGuiCol_ChildBg] = ImVec4(0.09f, 0.095f, 0.11f, 1.0f);
    c[ImGuiCol_PopupBg] = ImVec4(0.13f, 0.135f, 0.16f, 0.98f);
    c[ImGuiCol_MenuBarBg] = ImVec4(0.14f, 0.145f, 0.17f, 1.0f);
    c[ImGuiCol_Header] = ImVec4(0.22f, 0.32f, 0.48f, 0.65f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.26f, 0.40f, 0.60f, 0.80f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.16f, 0.24f, 0.38f, 1.0f);
    c[ImGuiCol_Tab] = ImVec4(0.15f, 0.17f, 0.21f, 1.0f);
    c[ImGuiCol_TabSelected] = ImVec4(0.22f, 0.32f, 0.48f, 1.0f);
    c[ImGuiCol_TabHovered] = ImVec4(0.28f, 0.42f, 0.62f, 1.0f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    style.ScaleAllSizes(scale);
    ImGui::GetStyle() = style;
    return f;
}

// ---------------------------------------------------------------------------------------------------------------
App::App(const AppOptions& opt) : opt_(opt), model_(ModelOptions{}), timeline_(model_) {
    start_ns_ = monotonic_ns();
    if (opt_.memory_budget_bytes) model_.set_memory_budget(opt_.memory_budget_bytes);
    // The starting values of the settings (the settings file, read later, may change them: App::draw_dialogs).
    timeline_.settings.ingest_budget_ms = float(opt_.ingest_budget_ms);
    timeline_.settings.memory_budget_mib = memory_budget_mb_ = memory_budget_applied_mb_ =
        float(double(opt_.memory_budget_bytes) / 1048576.0);
    cli_auth_ = opt_.command_line_auth;
    auth_from_environment(cli_auth_);  // (fills only what the command line left unset)
    cli_auth_.use_default_keys = true;
    if (opt_.discovery) {
        DiscoveryOptions d;
        d.multicast = opt_.multicast;
        d.registry_dir = opt_.registry_dir;
        discovery_ = std::make_unique<Discovery>(d);
        if (!discovery_->start() && opt_.multicast)
            log("discovery: multicast unavailable (" + discovery_->multicast_error() +
                "); using the local registry only");
    }
}

App::~App() {
    if (discovery_) discovery_->stop();
    for (auto& [endpoint, e] : auth_by_endpoint_) {
        auth::wipe(e.auth.password);
        auth::wipe(e.auth.token);
    }
    for (AuthOptions* a : {&auth_last_entered_, &cli_auth_}) {
        auth::wipe(a->password);
        auth::wipe(a->token);
    }
}

void App::log(std::string line) {
    char ts[32];
    std::snprintf(ts, sizeof(ts), "[%8.3f] ", double(monotonic_ns() - start_ns_) / 1e9);
    log_.push_back(ts + std::move(line));
    while (log_.size() > 5000) log_.pop_front();
}

void App::find(const std::string& query, proto::Severity min_severity) {
    std::snprintf(find_query_, sizeof(find_query_), "%s", query.c_str());
    find_severity_ = int(min_severity);  // ("Find all with this name": all of them)
    start_find();
    pending_tab_ = Tab::Find;
    tab_pending_ = true;
}

void App::find_name(const std::string& name) {
    // The field shows the name (cut to fit, between characters); the search uses all of it. Editing the field, or
    // the exact / args options, goes back to a text search.
    size_t n = std::min(name.size(), sizeof(find_query_) - 1);
    if (n < name.size())
        while (n > 0 && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) --n;
    std::memcpy(find_query_, name.data(), n);
    find_query_[n] = 0;
    find_pending_ = false;
    find_severity_ = 0;
    find_.start_name(model_, name, find_fibers_, find_keep_, find_skip_streams());
    pending_tab_ = Tab::Find;
    tab_pending_ = true;
}

bool App::needs_redraw() const {
    if (timeline_.animating() || timeline_.flashing() || timeline_.follow_live || last_ingest_.pending ||
        timeline_.related_busy())
        return true;
    if (stats_.running() || find_.running() || find_pending_ || msgs_.building() || pending_save_frames_ > 0)
        return true;
    if (name_stats_.running() || (name_stats_wanted_ns_ != 0 && !name_stats_.has_results())) return true;
    for (const auto& s : synths_)
        if (!s.finished) return true;
    for (const auto& si : model_.sources())
        if (!si.done) return true;
    return model_.any_live();
}

// ---------------------------------------------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------------------------------------------
void App::background_tick() {
    // Window minimised: keep pulling live data (so producers are not throttled) without building any UI.
    pump_sources();
    if (!ingest_paused_) last_ingest_ = model_.ingest(IngestBudget{timeline_.settings.ingest_budget_ms, ~0ull});
    for (auto& l : model_.take_log()) log(std::move(l));
}

void App::frame() {
    const uint64_t t_frame = monotonic_ns();
    do_pending_save();
    pump_sources();
    if (!ingest_paused_) {
        last_ingest_ = model_.ingest(IngestBudget{timeline_.settings.ingest_budget_ms, ~0ull});
        max_ingest_ms_ = std::max(max_ingest_ms_, last_ingest_.ms);
        rate_bytes_ += last_ingest_.bytes;
    } else {
        last_ingest_ = IngestStats{};
    }
    if (t_frame - rate_last_ns_ >= 1000000000ull) {
        const double dt = double(t_frame - rate_last_ns_) / 1e9;
        ingest_rate_bps_ = rate_last_ns_ ? double(rate_bytes_) / dt : 0;
        rate_bytes_ = 0;
        rate_last_ns_ = t_frame;
    }
    // Memory accounting walks all tracks and lanes: refresh it once per second, or sooner (100 ms) while data is
    // arriving - but never spend more than ~2 % of the time on it (models with very many tracks).
    const uint64_t mem_gap =
        std::max<uint64_t>(last_ingest_.bytes > 0 ? 100000000ull : 1000000000ull, memory_cost_ns_ * 50);
    if (t_frame - memory_ns_ >= mem_gap) {
        const uint64_t t_mem = monotonic_ns();  // the walk alone: not the save / ingest work of this frame
        memory_usage_ = model_.memory_usage();
        memory_ns_ = monotonic_ns();
        memory_cost_ns_ = memory_ns_ - t_mem;
    }
    for (auto& l : model_.take_log()) log(std::move(l));
    if (std::optional<std::string> req = timeline_.take_find_request()) find_name(*req);
    handle_shortcuts();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##main", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_MenuBar |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse |
                     ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar(2);
    draw_menu_bar();
    draw_toolbar();
    const float fs = ImGui::GetFontSize();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float status_h = ImGui::GetFrameHeight();
    const float main_h = std::max(50.0f, avail.y - status_h - ImGui::GetStyle().ItemSpacing.y);
    if (sources_w_ <= 0) sources_w_ = std::round(fs * 21);
    if (bottom_h_ <= 0) bottom_h_ = std::round(std::max(fs * 12, avail.y * 0.28f));
    if (show_sources_) {
        ImGui::BeginChild("##sources", ImVec2(sources_w_, main_h), ImGuiChildFlags_Borders);
        draw_sources_panel();
        ImGui::EndChild();
        ImGui::SameLine(0, 0);
        splitter("##split_src", true, 6, main_h, &sources_w_, fs * 12, avail.x * 0.6f, false);
        ImGui::SameLine(0, 0);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##right", ImVec2(0, main_h), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    {
        const ImVec2 ra = ImGui::GetContentRegionAvail();
        const float split = 6;
        const float tl_h = show_bottom_ ? std::max(fs * 6, ra.y - bottom_h_ - split) : ra.y;
        timeline_.draw(ImVec2(ra.x, tl_h));
        if (timeline_.selection_changed() && timeline_.selected().valid()) {
            pending_tab_ = Tab::Selection;
            tab_pending_ = true;
            if (!show_bottom_) show_bottom_ = true;
        }
        if (show_bottom_) {
            splitter("##split_bottom", false, split, ra.x, &bottom_h_, fs * 5, ra.y - fs * 8, true);
            splitter_line(false);
            if (!ImGui::IsItemActive() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                ImGui::SetTooltip("Drag to resize the panel below.");
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6, 4));
            ImGui::BeginChild("##bottom", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
            draw_bottom_panel();
            ImGui::EndChild();
            ImGui::PopStyleVar();
        }
    }
    ImGui::EndChild();
    draw_status_bar();
    ImGui::End();

    draw_message_window();
    update_jobs();
    draw_dialogs();
    if (show_metrics_) ImGui::ShowMetricsWindow(&show_metrics_);
}

void App::handle_shortcuts() {
    ImGuiIO& io = ImGui::GetIO();
    if (dialog_.is_open() || auth_prompt_.is_open()) return;
    const bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    // The mouse's back / forward buttons (X1 / X2; ImGui buttons 3 / 4), also while typing in a text field.
    if (!popup && ImGui::IsMouseClicked(3)) go_back_forward(false);
    if (!popup && ImGui::IsMouseClicked(4)) go_back_forward(true);
    if (io.WantTextInput) return;
    // Escape closes context menus (ImGui only does this itself with keyboard navigation enabled, which would
    // conflict with the arrow-key panning).
    if (popup) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::ClosePopupsExceptModals();
        return;
    }
    if (io.KeyAlt && !io.KeyCtrl && !io.KeyShift) {
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false)) go_back_forward(false);
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false)) go_back_forward(true);
    }
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_O, false)) {
        dialog_.open(FileDialog::Mode::Open, "Open trace", ".svkt");
        dialog_purpose_ = DialogPurpose::Open;
        return;
    }
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
        dialog_.open(FileDialog::Mode::Save, "Save session", ".svkt", "session.svkt");
        dialog_purpose_ = DialogPurpose::SaveSession;
        return;
    }
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false)) {
        focus_find_ = true;
        pending_tab_ = Tab::Find;
        tab_pending_ = true;
        show_bottom_ = true;
        return;
    }
    if (io.KeyCtrl || io.KeyAlt) return;
    Timeline& tl = timeline_;
    const float w = tl.area_width();
    if (ImGui::IsKeyPressed(ImGuiKey_F, false)) {
        tl.follow_live = false;
        tl.fit_all(true);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_L, false)) tl.follow_live = !tl.follow_live;
    if (ImGui::IsKeyPressed(ImGuiKey_G, false)) tl.settings.all_flows_in_view = !tl.settings.all_flows_in_view;
    if (ImGui::IsKeyPressed(ImGuiKey_N, false)) tl.settings.flow_labels = !tl.settings.flow_labels;
    if (ImGui::IsKeyPressed(ImGuiKey_H, false)) tl.settings.hide_idle_tracks = !tl.settings.hide_idle_tracks;
    if (ImGui::IsKeyPressed(ImGuiKey_M, false)) show_msg_window_ = !show_msg_window_;
    if (ImGui::IsKeyPressed(ImGuiKey_O, false)) tl.set_arrange_focus(!tl.arrange_focus());
    if (ImGui::IsKeyPressed(ImGuiKey_R, false)) {
        if (io.KeyShift) tl.clear_arrangement();
        else tl.arrange_related();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Z, false) && tl.has_range()) tl.zoom_to_range();
    if (ImGui::IsKeyPressed(ImGuiKey_E, false)) goto_problem(!io.KeyShift);
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        tl.clear_range();
        tl.clear_selection();
    }
    if (ImGui::IsKeyDown(ImGuiKey_W)) tl.zoom_at(std::pow(0.97, 60.0 * io.DeltaTime * 1.5), tl.zoom_anchor_x());
    if (ImGui::IsKeyDown(ImGuiKey_S)) tl.zoom_at(std::pow(1.0 / 0.97, 60.0 * io.DeltaTime * 1.5), tl.zoom_anchor_x());
    if (ImGui::IsKeyDown(ImGuiKey_A) || ImGui::IsKeyDown(ImGuiKey_LeftArrow)) tl.pan_px(w * 1.2 * io.DeltaTime);
    if (ImGui::IsKeyDown(ImGuiKey_D) || ImGui::IsKeyDown(ImGuiKey_RightArrow)) tl.pan_px(-w * 1.2 * io.DeltaTime);
}

void App::draw_menu_bar() {
    if (!ImGui::BeginMenuBar()) return;
    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("Open trace...", "Ctrl+O")) {
            dialog_.open(FileDialog::Mode::Open, "Open trace", ".svkt");
            dialog_purpose_ = DialogPurpose::Open;
        }
        if (ImGui::MenuItem("Save session...", "Ctrl+S", false, !model_.streams().empty())) {
            dialog_.open(FileDialog::Mode::Save, "Save session", ".svkt", "session.svkt");
            dialog_purpose_ = DialogPurpose::SaveSession;
        }
        ImGui::SetItemTooltip("Write everything loaded (files and live data) into one .svkt file.");
        if (ImGui::MenuItem("Export Chrome JSON...", nullptr, false, !model_.streams().empty())) {
            dialog_.open(FileDialog::Mode::Save, "Export Chrome trace JSON", ".json", "trace.json");
            dialog_purpose_ = DialogPurpose::ExportChrome;
        }
        ImGui::SetItemTooltip("Write the loaded data as Chrome trace-event JSON (for Perfetto or chrome://tracing).");
        ImGui::Separator();
        if (ImGui::MenuItem("Close all sources and clear", nullptr, false, !model_.sources().empty())) {
            sessions_.clear();
            synths_.clear();
            model_.clear();
            stats_ = StatsJob{};
            find_.clear();
            log("cleared all data");
        }
        ImGui::SetItemTooltip("Disconnect live sessions, close all files and discard everything loaded.");
        ImGui::Separator();
        if (ImGui::MenuItem("Quit")) quit_ = true;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        Timeline& tl = timeline_;
        if (ImGui::MenuItem("Back", "Alt+Left", false, tl.can_go_back())) go_back_forward(false);
        ImGui::SetItemTooltip("%s", kBackHelp);
        if (ImGui::MenuItem("Forward", "Alt+Right", false, tl.can_go_forward())) go_back_forward(true);
        ImGui::SetItemTooltip("%s", kForwardHelp);
        ImGui::Separator();
        if (ImGui::MenuItem("Fit all", "F")) {
            tl.follow_live = false;
            tl.fit_all(true);
        }
        ImGui::SetItemTooltip("%s", kFollowLiveHelp);
        if (ImGui::MenuItem("Zoom to range", "Z", false, tl.has_range())) tl.zoom_to_range();
        if (!tl.has_range()) ImGui::SetItemTooltip("%s", kNoRangeHelp);
        ImGui::Separator();
        ImGui::MenuItem("All flows in view", "G", &tl.settings.all_flows_in_view);
        ImGui::SetItemTooltip("%s", kAllFlowsHelp);
        ImGui::MenuItem("Flow point names", "N", &tl.settings.flow_labels);
        ImGui::SetItemTooltip(
            "Write next to each flow point what it is (N): for coroutines 'create', 'await', 'suspend',\n"
            "'wake', 'done' and 'resume'. For every flow arrow drawn; points recorded without a name get none.");
        if (ImGui::MenuItem("Arrange related tracks", "R", false, tl.selected().valid())) tl.arrange_related();
        ImGui::SetItemTooltip(tl.selected().valid()
                                  ? "Move the threads and fibers of the selected zone's related zones to the top."
                                  : "Select a zone first: its related zones' tracks are moved to the top.");
        if (ImGui::MenuItem("Clear arrangement", "Shift+R", false, !tl.arranged_tracks().empty()))
            tl.clear_arrangement();
        ImGui::SetItemTooltip("Put the arranged tracks back into their processes.");
        if (ImGui::MenuItem("Only arranged tracks", "O", tl.arrange_focus())) tl.set_arrange_focus(!tl.arrange_focus());
        ImGui::SetItemTooltip("While tracks are arranged, hide everything else.");
        ImGui::Separator();
        if (ImGui::MenuItem("Next problem", "E")) goto_problem(true);
        ImGui::SetItemTooltip("%s", kNextProblemHelp);
        if (ImGui::MenuItem("Previous problem", "Shift+E")) goto_problem(false);
        ImGui::SetItemTooltip("%s", kPrevProblemHelp);
        ImGui::MenuItem("Problems: errors only", nullptr, &tl.settings.problems_errors_only);
        ImGui::SetItemTooltip("%s", kErrorsOnlyHelp);
        ImGui::MenuItem("Problems: this track only", nullptr, &tl.settings.problems_this_track);
        ImGui::SetItemTooltip("%s", kThisTrackHelp);
        ImGui::Separator();
        ImGui::MenuItem("Animate highlights", nullptr, &tl.settings.animate_highlights);
        ImGui::SetItemTooltip(
            "The selection, the hovered zone and the hovered flow pulse in brightness.\n"
            "Off: they stay steady and the viewer redraws only on input and new data.");
        ImGui::MenuItem("Fiber slices on threads", nullptr, &tl.settings.show_fiber_slices);
        ImGui::SetItemTooltip("On thread tracks, show which fiber (coroutine) the thread was running, and when.");
        ImGui::MenuItem("Hide idle tracks", "H", &tl.settings.hide_idle_tracks);
        ImGui::SetItemTooltip("%s", kHideIdleHelp);
        ImGui::MenuItem("Show empty tracks", nullptr, &tl.settings.show_empty_tracks);
        ImGui::SetItemTooltip("Also show threads and fibers that have recorded nothing (yet).");
        ImGui::MenuItem("Sticky process headers", nullptr, &tl.settings.sticky_process_headers);
        ImGui::SetItemTooltip(
            "A process's header bar (its name and message markers) stays at the top of the tracks\n"
            "while its threads are scrolled past, until the next process's header comes up.");
        if (ImGui::BeginMenu("Time axis")) {
            if (ImGui::MenuItem("Seconds from origin", nullptr, tl.settings.time_axis == TimeAxis::Relative))
                tl.settings.time_axis = TimeAxis::Relative;
            if (ImGui::MenuItem("Wall clock, local time", nullptr, tl.settings.time_axis == TimeAxis::LocalTime))
                tl.settings.time_axis = TimeAxis::LocalTime;
            if (ImGui::MenuItem("Wall clock, UTC", nullptr, tl.settings.time_axis == TimeAxis::Utc))
                tl.settings.time_axis = TimeAxis::Utc;
            ImGui::EndMenu();
        }
        ImGui::Separator();
        ImGui::MenuItem("Sources panel", nullptr, &show_sources_);
        ImGui::MenuItem("Details panel", nullptr, &show_bottom_);
        ImGui::MenuItem("Messages in view window", "M", &show_msg_window_);
        ImGui::SetItemTooltip("%s", kMsgWindowHelp);
        if (ImGui::BeginMenu("Processes")) {
            for (uint32_t si : tl.stream_order()) {
                if (si >= model_.streams().size()) continue;
                bool vis = tl.stream_visible(si);
                if (ImGui::MenuItem(model_.stream(si).display_name().c_str(), nullptr, &vis))
                    tl.set_stream_visible(si, vis);
            }
            ImGui::EndMenu();
        }
        ImGui::Separator();
        ImGui::MenuItem("Settings...", nullptr, &show_settings_);
        ImGui::SetItemTooltip("Ingest budget, level of detail, depth and flow limits, memory budget.");
        ImGui::MenuItem("ImGui metrics", nullptr, &show_metrics_);
        ImGui::SetItemTooltip("Dear ImGui's debug window: frame times, windows, draw calls (for diagnosing the UI).");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
        ImGui::MenuItem("Controls", nullptr, &show_help_);
        ImGui::SetItemTooltip("Mouse and keyboard controls of the timeline.");
        ImGui::EndMenu();
    }
    ImGui::EndMenuBar();
}

void App::draw_toolbar() {
    Timeline& tl = timeline_;
    ImGui::BeginDisabled(!tl.can_go_back());
    if (ImGui::ArrowButton("##back", ImGuiDir_Left)) go_back_forward(false);
    ImGui::SetItemTooltip("%s", kBackHelp);
    ImGui::EndDisabled();
    ImGui::SameLine(0, 2);
    ImGui::BeginDisabled(!tl.can_go_forward());
    if (ImGui::ArrowButton("##forward", ImGuiDir_Right)) go_back_forward(true);
    ImGui::SetItemTooltip("%s", kForwardHelp);
    ImGui::EndDisabled();
    ImGui::SameLine(0, ImGui::GetFontSize() * 1.5f);
    if (ImGui::Button("Open")) {
        dialog_.open(FileDialog::Mode::Open, "Open trace", ".svkt");
        dialog_purpose_ = DialogPurpose::Open;
    }
    ImGui::SetItemTooltip("Open .svkt trace files (Ctrl+O). Dropping files onto the window opens them too.");
    ImGui::SameLine();
    ImGui::BeginDisabled(model_.streams().empty());
    if (ImGui::Button("Save session")) {
        dialog_.open(FileDialog::Mode::Save, "Save session", ".svkt", "session.svkt");
        dialog_purpose_ = DialogPurpose::SaveSession;
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip(model_.streams().empty()
                              ? "Nothing to save yet: open a file or connect to a producer."
                              : "Write everything loaded (files and live data) into one .svkt file (Ctrl+S).");
    ImGui::SameLine(0, ImGui::GetFontSize() * 1.5f);
    if (ImGui::Button("Fit")) {
        tl.follow_live = false;
        tl.fit_all(true);
    }
    ImGui::SetItemTooltip("Zoom out to show the whole trace (F). Stops following live.");
    ImGui::SameLine();
    ImGui::Checkbox("Follow live", &tl.follow_live);
    ImGui::SetItemTooltip("%s", kFollowLiveHelp);
    ImGui::SameLine();
    ImGui::Checkbox("All flows in view", &tl.settings.all_flows_in_view);
    ImGui::SetItemTooltip("%s", kAllFlowsHelp);
    ImGui::SameLine();
    ImGui::Checkbox("Hide idle tracks", &tl.settings.hide_idle_tracks);
    ImGui::SetItemTooltip("%s", kHideIdleHelp);
    ImGui::SameLine();
    ImGui::BeginDisabled(!tl.has_range());
    if (ImGui::Button("Zoom to range")) tl.zoom_to_range();
    ImGui::SetItemTooltip("%s", tl.has_range() ? "Zoom to the selected time range (Z)." : kNoRangeHelp);
    ImGui::SameLine();
    if (ImGui::Button("Clear range")) tl.clear_range();
    ImGui::SetItemTooltip("%s", tl.has_range()
                                    ? "Remove the selected time range (Esc clears the range and the selection)."
                                    : kNoRangeHelp);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("Messages window", &show_msg_window_);
    ImGui::SetItemTooltip("%s", kMsgWindowHelp);
    draw_problem_toolbar();
    // Hidden thread names / fiber groups (Threads and fibers panel): never hidden without a visible hint.
    if (const size_t hidden = tl.hidden_name_count()) {
        ImGui::SameLine(0, ImGui::GetFontSize() * 1.5f);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1), "%zu name%s hidden", hidden, hidden == 1 ? "" : "s");
        ImGui::SetItemTooltip(
            "Thread names and fiber groups hidden in the Threads and fibers list (Sources panel)\n"
            "or with a right-click on a track label.");
        ImGui::SameLine();
        if (ImGui::Button("Show all")) tl.show_all_names();
        ImGui::SetItemTooltip("Show every hidden thread name and fiber group again.");
    }
    // Loading progress for files still being read.
    uint64_t done = 0, total = 0;
    for (const auto& si : model_.sources()) {
        if (si.kind != SourceKind::File || si.done) continue;
        done += si.bytes;
        total += si.total_bytes;
    }
    if (total > 0) {
        ImGui::SameLine(0, ImGui::GetFontSize() * 1.5f);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "loading %s / %s", format_bytes(done).c_str(), format_bytes(total).c_str());
        ImGui::ProgressBar(float(double(done) / double(total)), ImVec2(ImGui::GetFontSize() * 14, 0), buf);
        ImGui::SetItemTooltip(
            "Files still being read: the timeline fills in while they load (Files in the Sources panel).");
    }
}

bool App::go_back_forward(bool forward) {
    if (!(forward ? timeline_.go_forward() : timeline_.go_back())) return false;
    pending_tab_ = Tab::Selection;
    tab_pending_ = true;
    show_bottom_ = true;
    return true;
}

bool App::goto_problem(bool forward) {
    Timeline& tl = timeline_;
    if (tl.goto_problem(forward)) {
        problem_note_.clear();
        pending_tab_ = Tab::Selection;
        tab_pending_ = true;
        show_bottom_ = true;
        return true;
    }
    const bool errors = tl.settings.problems_errors_only;
    const bool track = tl.settings.problems_this_track && (tl.selected().valid() || tl.current_problem().valid());
    problem_note_ = std::string("no ") + (forward ? "next " : "previous ") + (errors ? "error" : "warning or error") +
                    (track ? " on this track" : "");
    problem_note_ns_ = monotonic_ns();
    return false;
}

void App::draw_problem_toolbar() {
    // Shown while the data holds warnings or errors (or a note about the last search is up).
    Timeline& tl = timeline_;
    const Timeline::ProblemCounts pc = tl.problem_counts();
    const bool note = !problem_note_.empty() && monotonic_ns() - problem_note_ns_ < 2500000000ull;
    if (pc.total() == 0 && !note) return;
    const float fs = ImGui::GetFontSize();
    ImGui::SameLine(0, fs * 1.5f);
    ImGui::AlignTextToFramePadding();
    bool first = true;
    for (const auto& [n, sev] :
         {std::pair(pc.errors, proto::Severity::Error), std::pair(pc.warnings, proto::Severity::Warning)}) {
        if (!n) continue;
        if (!first) ImGui::SameLine();
        first = false;
        ImGui::TextColored(severity_col4(sev), "%s %s%s", format_count(n).c_str(),
                           sev == proto::Severity::Error ? "error" : "warning", n == 1 ? "" : "s");
        if (ImGui::BeginItemTooltip()) {
            // The first of them, then what they are.
            tl.problem_list_tooltip_body(kNone, kNone, sev, n);
            ImGui::Separator();
            ImGui::TextDisabled(
                "Records marked as %s by the program (SVKT_%s and the like):\n"
                "zones, instants, messages, counter samples, frames and flow points.\n"
                "The timeline marks them in %s; the chips on process and track labels count them there.",
                sev == proto::Severity::Error ? "errors" : "warnings", sev == proto::Severity::Error ? "ERROR" : "WARN",
                sev == proto::Severity::Error ? "red" : "orange");
            ImGui::EndTooltip();
        }
    }
    if (pc.total() > 0) {
        ImGui::SameLine();
        if (ImGui::ArrowButton("##prev_problem", ImGuiDir_Left)) goto_problem(false);
        ImGui::SetItemTooltip("%s", kPrevProblemHelp);
        ImGui::SameLine(0, 2);
        if (ImGui::ArrowButton("##next_problem", ImGuiDir_Right)) goto_problem(true);
        ImGui::SetItemTooltip("%s", kNextProblemHelp);
        ImGui::SameLine();
        ImGui::BeginDisabled(pc.errors == 0 && !tl.settings.problems_errors_only);
        ImGui::Checkbox("errors only", &tl.settings.problems_errors_only);
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s", pc.errors == 0 && !tl.settings.problems_errors_only
                                        ? "There are no errors, only warnings."
                                        : kErrorsOnlyHelp);
    }
    if (note) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("(%s)", problem_note_.c_str());
    }
}

void App::draw_status_bar() {
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::Separator();
    char buf[512];
    uint64_t live = 0;
    for (const auto& s : model_.streams())
        if (s->live) ++live;
    char fps[64] = "";
    if (show_frame_rate_)
        std::snprintf(fps, sizeof(fps), "%.0f fps (%.1f ms)  |  ", double(io.Framerate),
                      io.Framerate > 0 ? 1000.0 / double(io.Framerate) : 0.0);
    std::snprintf(
        buf, sizeof(buf),
        "%zu processes (%llu live)  |  %s zones  |  %s events  |  model %s%s  |  ingest %s/s, %.1f ms/frame%s  |  "
        "%s%u rows, %u items",
        model_.streams().size(), static_cast<unsigned long long>(live), format_count(model_.total_zones()).c_str(),
        format_count(model_.total_events()).c_str(), format_bytes(memory_usage_).c_str(),
        model_.options().memory_budget_bytes > 0 ? (" / " + format_bytes(model_.options().memory_budget_bytes)).c_str()
                                                 : "",
        format_bytes(uint64_t(ingest_rate_bps_)).c_str(), last_ingest_.ms, last_ingest_.pending ? " (behind)" : "", fps,
        timeline_.stats().rows_drawn, timeline_.stats().items);
    ImGui::TextDisabled("%s", buf);
    ImGui::SetItemTooltip(
        "processes: loaded processes (live: still streaming)\n"
        "zones / events: everything loaded\n"
        "model: viewer memory for the trace data / memory budget (View > Settings)\n"
        "ingest: data decoded per second, and time spent on it per frame (behind: data is waiting;\n"
        "  raise the ingest budget in View > Settings to catch up faster)\n"
        "fps: frames per second (frame time)\n"
        "rows, items: timeline rows and items drawn in this frame");
}

// ---------------------------------------------------------------------------------------------------------------
// Jobs
// ---------------------------------------------------------------------------------------------------------------
void App::update_jobs() {
    const uint64_t now = monotonic_ns();
    // Statistics: restart when the requested range / scope changes (debounced while the view moves) or, throttled,
    // when new data arrived.
    if (stats_visible_) {
        StatsJob::Params p;
        const Timeline& tl = timeline_;
        int mode = stats_range_mode_;
        if (mode == 1 && !tl.has_range()) mode = 0;
        if (mode == 0) {
            p.t0 = tl.view_begin();
            p.t1 = tl.view_end();
        } else if (mode == 1) {
            p.t0 = tl.range_begin();
            p.t1 = tl.range_end();
        } else {
            p.t0 = kTimeMin;
            p.t1 = kTimeMax;
        }
        if (stats_scope_ >= 0 && static_cast<size_t>(stats_scope_) < model_.streams().size())
            p.stream = static_cast<uint32_t>(stats_scope_);  // not a copy of its track list (every frame)
        p.include_fiber_slices = stats_fibers_;
        p.clip = stats_clip_;
        if (!(p == stats_desired_)) {
            stats_desired_ = p;
            stats_desired_ns_ = now;
            stats_stable_frames_ = 0;
        } else {
            ++stats_stable_frames_;
        }
        const bool params_changed =
            !(stats_desired_ == stats_.params()) || (!stats_.has_results() && !stats_.running());
        const bool settled = now - stats_desired_ns_ >= 150000000ull || stats_stable_frames_ >= 8;
        const bool data_changed = stats_data_version(model_) != stats_.data_version();
        // While the range changes continuously (follow-live, a long pan) the debounce never settles: then an idle
        // job is restarted at most once per second so the numbers still track the view.
        const bool throttle_ok = now - stats_started_ns_ >= 1000000000ull;
        if (!stats_.running() || params_changed) {
            if ((params_changed && (settled || (!stats_.running() && throttle_ok))) ||
                (!params_changed && data_changed && throttle_ok)) {
                stats_.start(model_, stats_desired_);
                stats_started_ns_ = now;
            }
        }
    }
    if (stats_.running() && stats_.advance(model_, 3.0)) stats_sort_dirty_ = true;
    // Whole-trace statistics for the name tooltips (whole_trace_stats): only while one asked in the last second.
    if (name_stats_wanted_ns_ != 0 && now - name_stats_wanted_ns_ < 1000000000ull && !name_stats_.running()) {
        const bool stale = name_stats_.has_results() && stats_data_version(model_) != name_stats_.data_version();
        if (!name_stats_.has_results() || (stale && now - name_stats_started_ns_ >= 2000000000ull)) {
            StatsJob::Params p;
            p.t0 = kTimeMin;
            p.t1 = kTimeMax;
            name_stats_.start(model_, p);
            name_stats_started_ns_ = now;
        }
    }
    if (name_stats_.running() && name_stats_.advance(model_, 3.0)) {
        name_stats_index_.clear();
        const auto& res = name_stats_.results();
        for (uint32_t i = 0; i < res.size(); ++i) name_stats_index_.emplace(res[i].name, i);
    }
    if (!stats_.running()) stats_busy_ns_ = 0;
    else if (stats_busy_ns_ == 0) stats_busy_ns_ = now;
    if (find_pending_ && now - find_edit_ns_ >= kFindDebounceNs) start_find();
    // A process hidden or shown since the search: search again over the processes now shown (same query and
    // options; an unsubmitted edit of the query field stays pending).
    else if (find_.active() && !find_hidden_ && find_.skip_streams() != find_skip_streams())
        find_.restart(model_, find_.keep(), find_skip_streams());
    if (find_.running()) find_.advance(model_, 3.0);
    if (msgs_visible_ || show_msg_window_ || msgs_.building()) {
        msgs_.set_filter(msg_filter_, static_cast<uint8_t>(msg_level_), static_cast<proto::Severity>(msg_severity_));
        msgs_.update(model_, 2.0);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Dialogs and saving
// ---------------------------------------------------------------------------------------------------------------
bool App::request_save(const std::string& path, bool chrome, std::string* why) {
    if (std::string problem = save_target_problem(path); !problem.empty()) {
        log("save refused: " + problem);
        if (why) *why = std::move(problem);
        return false;
    }
    pending_save_path_ = path;
    pending_save_chrome_ = chrome;
    pending_save_frames_ = 2;  // show the "saving" note for one frame, then save (blocking) at the next frame start
    return true;
}

std::string App::save_target_problem(const std::string& path) const {
    // The reader holds such a file open: on POSIX a save would truncate it under the reader (the rest of the trace
    // lost, the reader then reading the new bytes). Compared as files, not as names (relative paths, links).
    const std::filesystem::path target = FileDialog::from_utf8(path);
    for (const SourceInfo& si : model_.sources()) {
        if (si.kind != SourceKind::File || si.done) continue;
        std::error_code ec;  // (no such file, or a name that is not a path: not this one)
        if (std::filesystem::equivalent(FileDialog::from_utf8(si.name), target, ec) && !ec)
            return path + " is still being loaded; save to another file, or once it has loaded";
    }
    return {};
}

void App::do_pending_save() {
    if (pending_save_frames_ <= 0) return;
    if (--pending_save_frames_ > 0) return;
    // (Checked again: a file may have been opened since the request.)
    if (std::string problem = save_target_problem(pending_save_path_); !problem.empty()) {
        log("save refused: " + problem);
        return;
    }
    const uint64_t t0 = monotonic_ns();
    // A file that is still being read would be saved cut off at what was read so far (and end like a complete
    // one): read the rest first. Without a time budget ingest() reads every file source to its end in one call;
    // live sources contribute what has arrived (they never end, so ingest_all() would not return).
    auto file_loading = [this] {
        for (const SourceInfo& si : model_.sources())
            if (si.kind == SourceKind::File && !si.done) return true;
        return false;
    };
    if (file_loading()) {
        log("save: reading the rest of the files that are still loading first");
        for (int i = 0; i < 64 && file_loading(); ++i) model_.ingest(IngestBudget{1e9, ~0ull});  // (one call does)
        if (file_loading()) log("save: a file is still loading: it is saved as far as it was read");
    }
    model_.flush_pending();  // include data that is still staged for the time-sliced merge
    std::string err;
    bool ok;
    if (pending_save_chrome_) {
        ChromeJsonExporter ex(model_);
        ok = ex.write(pending_save_path_, {}, &err);
    } else {
        ok = save_svkt(model_, pending_save_path_, &err);
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), " (%.0f ms)", double(monotonic_ns() - t0) / 1e6);
    log(std::string(ok ? "saved " : "save FAILED: ") + pending_save_path_ + (ok ? buf : ": " + err));
}

void App::draw_dialogs() {
    bool budget_editing = false;  // the memory budget field (Settings) is being edited
    if (dialog_.draw()) {
        const auto& paths = dialog_.paths();
        bool again = false;  // the dialog is shown again (same purpose)
        switch (dialog_purpose_) {
            case DialogPurpose::Open:
                for (const auto& p : paths) open_file(p);
                break;
            case DialogPurpose::SaveSession:
            case DialogPurpose::ExportChrome:
                if (std::string why;
                    !paths.empty() && !request_save(paths[0], dialog_purpose_ == DialogPurpose::ExportChrome, &why)) {
                    dialog_.reject(why);  // (with the reason)
                    again = true;
                }
                break;
            case DialogPurpose::None: break;
        }
        if (!again) dialog_purpose_ = DialogPurpose::None;
    }
    update_auth_prompt();
    if (pending_save_frames_ > 0) {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::Begin(
            "##saving", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
        ImGui::Text("Saving %s ...", pending_save_path_.c_str());
        ImGui::End();
    }
    if (show_help_) {
        ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 34, 0), ImGuiCond_Appearing);
        if (ImGui::Begin("Controls", &show_help_, ImGuiWindowFlags_NoSavedSettings)) {
            static const char* rows[][2] = {
                {"Mouse wheel (tracks or time ruler)", "zoom around the cursor"},
                {"Shift/Ctrl + wheel, wheel on labels", "scroll vertically"},
                {"Left drag", "pan (horizontal and vertical)"},
                {"Right drag / Shift + left drag", "select a time range (measurement + statistics)"},
                {"Click zone", "select (details panel)"},
                {"Mouse back / forward, Alt+Left / Alt+Right",
                 "previous / next selection, as in a browser: select it again and bring it into view"},
                {"Double-click zone / frame", "zoom to it"},
                {"Right-click zone", "context menu"},
                {"Ctrl + drag process header", "adjust that process's time offset"},
                {"Click track / process label", "collapse / expand"},
                {"Right-click track / fiber group label",
                 "pin it to the top (this thread or every thread of its name; a fiber group in this process or in "
                 "all), or hide that thread name / fiber group (Sources panel: Threads and fibers lists and "
                 "filters all names)"},
                {"Right-click counter / metric label",
                 "pin it to the top in this process or in all (it stays in view while scrolling), or hide it"},
                {"Right-click counters / metrics header", "show, hide or pin each of its plots"},
                {"Drag a label in the pinned band", "reorder the band (also: right-click > Move up / down)"},
                {"Pinned band: drag its bottom edge", "resize it (double-click: default height)"},
                {"Pinned band: wheel over its labels", "scroll it when its items need more room (or its scrollbar)"},
                {"Click \"+N pinned\" in the band", "list of all pins: go to one, unpin, reorder"},
                {"F / L / G / Z / Esc",
                 "fit all / follow live / all flows / zoom to range / clear range and selection"},
                {"H", "hide idle tracks: only rows with something in the visible time range (on / off)"},
                {"M", "messages window: the log messages of the selected range, else of the visible time (on / off)"},
                {"R / Shift+R", "arrange the tracks of the selection's related zones at the top / clear"},
                {"O", "only the arranged tracks: hide everything else while tracks are arranged (on / off)"},
                {"E / Shift+E",
                 "next / previous warning or error: select it and centre the view (View menu: errors only, this "
                 "track only)"},
                {"W / S", "zoom in / out around the cursor (the center when it is elsewhere)"},
                {"A / D, arrows", "pan"},
                {"Ctrl+O / Ctrl+S / Ctrl+F", "open / save session / find"},
                {"Drop .svkt files", "open them"},
                {"Hold the mouse still over a control", "a tooltip explains it"},
            };
            if (ImGui::BeginTable("##help", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                for (auto& r : rows) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), "%s", r[0]);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(r[1]);
                }
                ImGui::EndTable();
            }
        }
        ImGui::End();
    }
    if (show_settings_) {
        if (ImGui::Begin("Settings", &show_settings_,
                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
            Timeline& tl = timeline_;
            float& ingest = tl.settings.ingest_budget_ms;
            if (ImGui::SliderFloat("ingest budget (ms/frame)", &ingest, 1.0f, 30.0f, "%.1f"))
                ingest = std::isfinite(ingest) ? std::clamp(ingest, 0.5f, 100.0f) : 6.0f;  // (Ctrl+click typing)
            ImGui::SetItemTooltip(
                "Time per frame spent decoding incoming data. Higher catches up faster with heavy\n"
                "live streams or large files; lower keeps the UI smoother. Ctrl+click to type a value.");
            ImGui::SliderFloat("merge zones below (px)", &tl.settings.lod_px, 1.0f, 6.0f, "%.1f");
            ImGui::SetItemTooltip(
                "Zones narrower than this on screen are drawn merged into one block (hover it for the count).\n"
                "Lower shows more individual zones but draws slower.");
            int fib_open = int(tl.settings.fiber_group_auto_open);
            if (ImGui::SliderInt("expand fiber groups up to N alive", &fib_open, 0, 64))
                tl.settings.fiber_group_auto_open = uint32_t(fib_open);
            ImGui::SetItemTooltip(
                "Fiber groups with at most this many fibers alive at once start expanded.\n"
                "Clicking a group's header expands or collapses it regardless.");
            int depth = int(tl.settings.max_depth_shown);
            if (ImGui::SliderInt("max depth shown (0 = all)", &depth, 0, 64))
                tl.settings.max_depth_shown = uint32_t(depth);
            ImGui::SetItemTooltip(
                "Rows per thread: deeper nesting levels are not drawn, and the track label\n"
                "shows how many rows are left out (\"+N rows\"). 0 shows every depth.");
            ImGui::SliderFloat("keep idle tracks (s)", &tl.settings.idle_linger_s, 0.0f, 5.0f, "%.1f");
            ImGui::SetItemTooltip(
                "With 'Hide idle tracks' (H): while you pan or zoom, a thread, depth row or fiber row\n"
                "that goes idle stays this long before it is hidden, so that panning back and forth\n"
                "does not make rows flicker. Fit and zoom to range / zone show the new view at once.\n"
                "0 hides idle rows at once.");
            int flows = int(tl.settings.max_flows_in_view);
            if (ImGui::SliderInt("max flows in view", &flows, 10, 5000))
                tl.settings.max_flows_in_view = uint32_t(flows);
            ImGui::SetItemTooltip("With 'All flows in view' (G): draw the arrows of at most this many flows.");
            // Applied below once the field is left, not per keystroke: typing 2048 over 0 must not evict down to
            // 2 MiB on the way.
            ImGui::InputFloat("memory budget (MiB, 0 = none)", &memory_budget_mb_, 64, 1024, "%.0f");
            budget_editing = ImGui::IsItemActive();  // the text field or a held step button (the group's active id)
            ImGui::SetItemTooltip(
                "Upper limit for the trace data the viewer keeps in memory (current use: status bar, 'model').\n"
                "0: no limit. A typed value applies on Enter or when the field loses focus.");
            ImGui::TextDisabled(
                "The memory budget is enforced while live sources are attached: the oldest data\n"
                "is evicted first, at the same time on every track (the last second always stays).\n"
                "Below Important it goes earlier: the older half of what is kept may hold\n"
                "Important+ only. The timeline shades both ranges.");
            // The key file for producers that require authentication. The field follows the setting (a key file
            // that worked in the prompt is put there too); each edit goes to the setting at once.
            std::string& key_file = tl.settings.auth_key_file;
            if (key_file != auth_key_buf_) FileDialog::copy_utf8(auth_key_buf_, sizeof(auth_key_buf_), key_file);
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 22);
            if (ImGui::InputTextWithHint("key file (authentication)", "the default key file", auth_key_buf_,
                                         sizeof(auth_key_buf_)))
                key_file = auth_key_buf_;
            const std::string def = default_key_path();
            ImGui::SetItemTooltip(
                "Private key file for producers that require authentication with a key: OpenSSH Ed25519\n"
                "without a passphrase (ssh-keygen -t ed25519 -N \"\"). Used for every producer; empty: the\n"
                "default key file, if it exists:\n%s",
                def.empty() ? "(none: no configuration directory)" : def.c_str());
        }
        ImGui::End();
    }
    // The memory budget. Values are compared with the last applied one, not with the model's bytes: a
    // --memory-budget-mb that is no whole float of MiB must not be rounded and re-applied on the first frame.
    float& setting = timeline_.settings.memory_budget_mib;
    if (!(setting == memory_budget_applied_mb_)) {
        // Changed outside the field (the settings file, read after the App was made): applied, and shown unless the
        // user is typing.
        setting = std::isfinite(setting) ? std::clamp(setting, 0.0f, float(SIZE_MAX >> 20)) : 0.0f;
        memory_budget_applied_mb_ = setting;
        if (!budget_editing) memory_budget_mb_ = setting;
        model_.set_memory_budget(budget_mib_to_bytes(setting));
    } else if (!budget_editing && !(memory_budget_mb_ == memory_budget_applied_mb_)) {
        // The field is committed once it is not being edited: after Enter, Tab or a click elsewhere, a released step
        // button, or the settings window closed or collapsed mid-edit. Escape restores the old value: no change.
        // NaN and negative values become 0 (std::max returns its first argument for NaN); huge ones are clamped where
        // the byte count still fits.
        memory_budget_mb_ = std::min(std::max(0.0f, memory_budget_mb_), float(SIZE_MAX >> 20));
        setting = memory_budget_applied_mb_ = memory_budget_mb_;
        model_.set_memory_budget(budget_mib_to_bytes(memory_budget_mb_));
    }
}

}  // namespace svkt::viewer
