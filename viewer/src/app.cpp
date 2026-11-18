// App: frame orchestration, main layout, menus, toolbar, status bar, shortcuts, dialogs, jobs.
#include "app.hpp"

#include "format.hpp"
#include "timeline_util.hpp"

#include <imgui.h>
#include <imgui_internal.h>  // ClosePopupsExceptModals
#include <svkt/reader/export.hpp>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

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
    memory_budget_mb_ = float(double(opt_.memory_budget_bytes) / 1048576.0);
    if (opt_.discovery) {
        DiscoveryOptions d;
        d.multicast = opt_.multicast;
        discovery_ = std::make_unique<Discovery>(d);
        if (!discovery_->start() && opt_.multicast)
            log("discovery: multicast unavailable (" + discovery_->multicast_error() +
                "); using the local registry only");
    }
}

App::~App() {
    if (discovery_) discovery_->stop();
}

void App::log(std::string line) {
    char ts[32];
    std::snprintf(ts, sizeof(ts), "[%8.3f] ", double(monotonic_ns() - start_ns_) / 1e9);
    log_.push_back(ts + line);
    while (log_.size() > 5000) log_.pop_front();
}

void App::find(const std::string& query) {
    std::snprintf(find_query_, sizeof(find_query_), "%s", query.c_str());
    start_find();
    pending_tab_ = Tab::Find;
    tab_pending_ = true;
}

bool App::needs_redraw() const {
    if (timeline_.animating() || timeline_.follow_live || last_ingest_.pending || timeline_.related_busy()) return true;
    if (stats_.running() || find_.running() || find_pending_ || msgs_.building() || pending_save_frames_ > 0)
        return true;
    for (const auto& s : synths_)
        if (!s.finished) return true;
    for (const auto& si : model_.sources())
        if (!si.done) return true;
    return model_.any_live();
}

// ---------------------------------------------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------------------------------------------
static void splitter(const char* id, bool vertical, float thickness, float length, float* size, float min_v,
                     float max_v, bool invert) {
    ImGui::InvisibleButton(id, vertical ? ImVec2(thickness, length) : ImVec2(length, thickness));
    const bool active = ImGui::IsItemActive();
    if (active) {
        const float d = vertical ? ImGui::GetIO().MouseDelta.x : ImGui::GetIO().MouseDelta.y;
        *size += invert ? -d : d;
    }
    *size = std::clamp(*size, min_v, std::max(min_v, max_v));
    if (active || ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(vertical ? ImGuiMouseCursor_ResizeEW : ImGuiMouseCursor_ResizeNS);
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRectFilled(a, b, IM_COL32(90, 130, 200, active ? 200 : 120));
    }
}

void App::background_tick() {
    // Window minimised: keep pulling live data (so producers are not throttled) without building any UI.
    pump_sources();
    if (!ingest_paused_) last_ingest_ = model_.ingest(IngestBudget{opt_.ingest_budget_ms, ~0ull});
    for (auto& l : model_.take_log()) log(std::move(l));
}

void App::frame() {
    const uint64_t t_frame = monotonic_ns();
    do_pending_save();
    pump_sources();
    if (!ingest_paused_) {
        last_ingest_ = model_.ingest(IngestBudget{opt_.ingest_budget_ms, ~0ull});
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
    if (std::string req = timeline_.take_find_request(); !req.empty()) find(req);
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

    update_jobs();
    draw_dialogs();
    if (show_metrics_) ImGui::ShowMetricsWindow(&show_metrics_);
}

void App::handle_shortcuts() {
    ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || dialog_.is_open()) return;
    // Escape closes context menus (ImGui only does this itself with keyboard navigation enabled, which would
    // conflict with the arrow-key panning).
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::ClosePopupsExceptModals();
        return;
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
    if (ImGui::IsKeyPressed(ImGuiKey_H, false)) tl.settings.hide_idle_tracks = !tl.settings.hide_idle_tracks;
    if (ImGui::IsKeyPressed(ImGuiKey_O, false)) tl.set_arrange_focus(!tl.arrange_focus());
    if (ImGui::IsKeyPressed(ImGuiKey_R, false)) {
        if (io.KeyShift) tl.clear_arrangement();
        else tl.arrange_related();
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Z, false) && tl.has_range()) tl.zoom_to(tl.range_begin(), tl.range_end(), true);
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
        if (ImGui::MenuItem("Export Chrome JSON...", nullptr, false, !model_.streams().empty())) {
            dialog_.open(FileDialog::Mode::Save, "Export Chrome trace JSON", ".json", "trace.json");
            dialog_purpose_ = DialogPurpose::ExportChrome;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Close all sources and clear", nullptr, false, !model_.sources().empty())) {
            sessions_.clear();
            synths_.clear();
            model_.clear();
            stats_ = StatsJob{};
            find_.clear();
            log("cleared all data");
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Quit")) quit_ = true;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        Timeline& tl = timeline_;
        if (ImGui::MenuItem("Fit all", "F")) {
            tl.follow_live = false;
            tl.fit_all(true);
        }
        ImGui::MenuItem("Follow live", "L", &tl.follow_live);
        if (ImGui::MenuItem("Zoom to range", "Z", false, tl.has_range()))
            tl.zoom_to(tl.range_begin(), tl.range_end(), true);
        ImGui::Separator();
        ImGui::MenuItem("All flows in view", "G", &tl.settings.all_flows_in_view);
        if (ImGui::MenuItem("Arrange related tracks", "R", false, tl.selected().valid())) tl.arrange_related();
        if (ImGui::MenuItem("Clear arrangement", "Shift+R", false, !tl.arranged_tracks().empty()))
            tl.clear_arrangement();
        if (ImGui::MenuItem("Only arranged tracks", "O", tl.arrange_focus())) tl.set_arrange_focus(!tl.arrange_focus());
        ImGui::MenuItem("Fiber slices on threads", nullptr, &tl.settings.show_fiber_slices);
        ImGui::MenuItem("Hide idle tracks", "H", &tl.settings.hide_idle_tracks);
        ImGui::MenuItem("Show empty tracks", nullptr, &tl.settings.show_empty_tracks);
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
        ImGui::MenuItem("ImGui metrics", nullptr, &show_metrics_);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
        ImGui::MenuItem("Controls", nullptr, &show_help_);
        ImGui::EndMenu();
    }
    ImGui::EndMenuBar();
}

void App::draw_toolbar() {
    Timeline& tl = timeline_;
    if (ImGui::Button("Open")) {
        dialog_.open(FileDialog::Mode::Open, "Open trace", ".svkt");
        dialog_purpose_ = DialogPurpose::Open;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(model_.streams().empty());
    if (ImGui::Button("Save session")) {
        dialog_.open(FileDialog::Mode::Save, "Save session", ".svkt", "session.svkt");
        dialog_purpose_ = DialogPurpose::SaveSession;
    }
    ImGui::EndDisabled();
    ImGui::SameLine(0, ImGui::GetFontSize() * 1.5f);
    if (ImGui::Button("Fit")) {
        tl.follow_live = false;
        tl.fit_all(true);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Show everything (F)");
    ImGui::SameLine();
    ImGui::Checkbox("Follow live", &tl.follow_live);
    ImGui::SameLine();
    ImGui::Checkbox("All flows in view", &tl.settings.all_flows_in_view);
    ImGui::SameLine();
    ImGui::Checkbox("Hide idle tracks", &tl.settings.hide_idle_tracks);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(
            "Show only threads, fibers and depth rows with something in the visible time range (H).\n"
            "The selected zone's track and arranged tracks stay.");
    ImGui::SameLine();
    ImGui::BeginDisabled(!tl.has_range());
    if (ImGui::Button("Zoom to range")) tl.zoom_to(tl.range_begin(), tl.range_end(), true);
    ImGui::SameLine();
    if (ImGui::Button("Clear range")) tl.clear_range();
    ImGui::EndDisabled();
    // Hidden thread names / fiber groups (Threads and fibers panel): never hidden without a visible hint.
    if (const size_t hidden = tl.hidden_name_count()) {
        ImGui::SameLine(0, ImGui::GetFontSize() * 1.5f);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.4f, 1), "%zu name%s hidden", hidden, hidden == 1 ? "" : "s");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(
                "Thread names and fiber groups hidden in the Threads and fibers panel (Sources panel)\n"
                "or with a right-click on a track label.");
        ImGui::SameLine();
        if (ImGui::Button("Show all")) tl.show_all_names();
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
    }
}

void App::draw_status_bar() {
    const ImGuiIO& io = ImGui::GetIO();
    ImGui::Separator();
    char buf[512];
    uint64_t live = 0;
    for (const auto& s : model_.streams())
        if (s->live) ++live;
    std::snprintf(
        buf, sizeof(buf),
        "%zu processes (%llu live)  |  %s zones  |  %s events  |  model %s%s  |  ingest %s/s, %.1f ms/frame%s  |  "
        "%.0f fps (%.1f ms)  |  %u rows, %u items",
        model_.streams().size(), static_cast<unsigned long long>(live), format_count(model_.total_zones()).c_str(),
        format_count(model_.total_events()).c_str(), format_bytes(memory_usage_).c_str(),
        memory_budget_mb_ > 0 ? (" / " + format_bytes(budget_mib_to_bytes(memory_budget_mb_))).c_str() : "",
        format_bytes(uint64_t(ingest_rate_bps_)).c_str(), last_ingest_.ms, last_ingest_.pending ? " (behind)" : "",
        double(io.Framerate), io.Framerate > 0 ? 1000.0 / double(io.Framerate) : 0.0, timeline_.stats().rows_drawn,
        timeline_.stats().items);
    ImGui::TextDisabled("%s", buf);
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
    if (find_pending_ && now - find_edit_ns_ >= kFindDebounceNs) start_find();
    if (find_.running()) find_.advance(model_, 3.0);
    if (msgs_visible_ || msgs_.building()) {
        msgs_.set_filter(msg_filter_, static_cast<uint8_t>(msg_level_));
        msgs_.update(model_, 2.0);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Dialogs and saving
// ---------------------------------------------------------------------------------------------------------------
void App::start_save(bool chrome) {
    pending_save_chrome_ = chrome;
    pending_save_frames_ = 2;  // show the "saving" note for one frame, then save (blocking) at the next frame start
}

void App::do_pending_save() {
    if (pending_save_frames_ <= 0) return;
    if (--pending_save_frames_ > 0) return;
    const uint64_t t0 = monotonic_ns();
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
    if (dialog_.draw()) {
        const auto& paths = dialog_.paths();
        switch (dialog_purpose_) {
            case DialogPurpose::Open:
                for (const auto& p : paths) open_file(p);
                break;
            case DialogPurpose::SaveSession:
            case DialogPurpose::ExportChrome:
                if (!paths.empty()) {
                    pending_save_path_ = paths[0];
                    start_save(dialog_purpose_ == DialogPurpose::ExportChrome);
                }
                break;
            case DialogPurpose::None: break;
        }
        dialog_purpose_ = DialogPurpose::None;
    }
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
                {"Double-click zone / frame", "zoom to it"},
                {"Right-click zone", "context menu"},
                {"Ctrl + drag process header", "adjust that process's time offset"},
                {"Click track / process label", "collapse / expand"},
                {"Right-click track / fiber group label",
                 "hide that thread name / fiber group (Sources panel: "
                 "Threads and fibers lists and filters all names)"},
                {"F / L / G / Z / Esc", "fit all / follow live / all flows / zoom to range / clear"},
                {"H", "hide idle tracks: only rows with something in the visible time range (on / off)"},
                {"R / Shift+R", "arrange the tracks of the selection's related zones at the top / clear"},
                {"O", "only the arranged tracks: hide everything else while tracks are arranged (on / off)"},
                {"W / S", "zoom in / out around the cursor (the center when it is elsewhere)"},
                {"A / D, arrows", "pan"},
                {"Ctrl+O / Ctrl+S / Ctrl+F", "open / save session / find"},
                {"Drop .svkt files", "open them"},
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
            float budget = float(opt_.ingest_budget_ms);
            if (ImGui::SliderFloat("ingest budget (ms/frame)", &budget, 1.0f, 30.0f, "%.1f"))
                opt_.ingest_budget_ms = budget;
            ImGui::SliderFloat("merge zones below (px)", &tl.settings.lod_px, 1.0f, 6.0f, "%.1f");
            int fib_open = int(tl.settings.fiber_group_auto_open);
            if (ImGui::SliderInt("expand fiber groups up to N alive", &fib_open, 0, 64))
                tl.settings.fiber_group_auto_open = uint32_t(fib_open);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "Fiber groups with at most this many fibers alive at once start expanded.\n"
                    "Clicking a group's header expands or collapses it regardless.");
            int depth = int(tl.settings.max_depth_shown);
            if (ImGui::SliderInt("max depth shown (0 = all)", &depth, 0, 64))
                tl.settings.max_depth_shown = uint32_t(depth);
            int flows = int(tl.settings.max_flows_in_view);
            if (ImGui::SliderInt("max flows in view", &flows, 10, 5000))
                tl.settings.max_flows_in_view = uint32_t(flows);
            if (ImGui::InputFloat("memory budget (MiB, 0 = none)", &memory_budget_mb_, 64, 1024, "%.0f")) {
                // NaN and negative values become 0 (std::max returns its first argument for NaN); huge ones are
                // clamped where the byte count still fits.
                memory_budget_mb_ = std::min(std::max(0.0f, memory_budget_mb_), float(SIZE_MAX >> 20));
                model_.set_memory_budget(budget_mib_to_bytes(memory_budget_mb_));
            }
            ImGui::TextDisabled(
                "The memory budget is enforced while live sources are attached:\nlow-level data is evicted first, then "
                "the oldest.");
        }
        ImGui::End();
    }
}

}  // namespace svkt::viewer
