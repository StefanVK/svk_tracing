// Timeline drawing: ruler, overview, rows (process headers, frames, tracks, lanes, fibers, counters), shading,
// flows and tooltips. Everything iterates only what is visible; see the LOD notes in timeline.hpp.
#include "timeline.hpp"

#include "timeline_util.hpp"

#include <imgui_internal.h>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace svkt::viewer {

using namespace svkt::reader;

namespace {

constexpr ImU32 kTextCol = IM_COL32(230, 230, 230, 255);
constexpr ImU32 kDimText = IM_COL32(150, 150, 160, 255);
constexpr ImU32 kSelCol = IM_COL32(255, 214, 0, 255);
constexpr ImU32 kFiberCol = kFiberNameCol;  // fiber names and the fiber icon (async ones: kAsyncNameCol)

// A colour on the highlight wave (Timeline::glow_): g = 0 is `lo`, 0.5 the colour itself, 1 close to white. `lo`
// defaults to the colour dimmed to a third; a different hue there makes the wave change hue as well.
uint32_t pulse_rgb(uint32_t rgb, float g, uint32_t lo = ~0u) {
    if (lo == ~0u) lo = scale_rgb(rgb, 0.35f);
    return g < 0.5f ? mix_rgb(lo, rgb, 2.0f * g) : mix_rgb(rgb, 0xffffff, 1.7f * (g - 0.5f));
}
constexpr uint32_t kSelLo = 0x8a4a00;    // selection: dark amber -> yellow -> white
constexpr uint32_t kHoverLo = 0x2f6cb0;  // hovered zones: steel blue -> light grey -> white

bool in_rect(const ImVec2& p, float x0, float y0, float x1, float y1) {
    return p.x >= x0 && p.x < x1 && p.y >= y0 && p.y < y1;
}

void draw_arrow_icon(ImDrawList* dl, float x, float y, float sz, bool open, ImU32 col) {
    if (open)
        dl->AddTriangleFilled(ImVec2(x, y - sz * 0.3f), ImVec2(x + sz, y - sz * 0.3f),
                              ImVec2(x + sz * 0.5f, y + sz * 0.45f), col);
    else
        dl->AddTriangleFilled(ImVec2(x + sz * 0.15f, y - sz * 0.5f), ImVec2(x + sz * 0.15f, y + sz * 0.5f),
                              ImVec2(x + sz * 0.85f, y), col);
}

void dashed_hline(ImDrawList* dl, float x0, float x1, float y, ImU32 col, float dash = 5, float gap = 4) {
    for (float x = x0; x < x1; x += dash + gap) dl->AddLine(ImVec2(x, y), ImVec2(std::min(x + dash, x1), y), col);
}

void dashed_vline(ImDrawList* dl, float x, float y0, float y1, ImU32 col, float dash = 4, float gap = 3) {
    for (float y = y0; y < y1; y += dash + gap) dl->AddLine(ImVec2(x, y), ImVec2(x, std::min(y + dash, y1)), col);
}

// One line of text (up to a control character in it: names come from producers, one_line).
void text_at(ImDrawList* dl, float x, float y, ImU32 col, std::string_view s) {
    s = one_line(s);
    dl->AddText(ImVec2(x, y), col, s.data(), s.data() + s.size());
}

// A warning / error band ("caution tape"): diagonal stripes of the severity colour on black over [x0, x1] x [y0, y1],
// drawn only where visible (clip_x0 .. clip_x1). Unlike a tint it reads the same on zones of any colour (red ones
// too).
void caution_band(ImDrawList* dl, float x0, float x1, float y0, float y1, uint32_t rgb, float clip_x0, float clip_x1) {
    const float a = std::max(x0, clip_x0 - 2), b = std::min(x1, clip_x1 + 2);
    if (b <= a || y1 <= y0) return;
    dl->PushClipRect(ImVec2(a, y0), ImVec2(b, y1), true);
    dl->AddRectFilled(ImVec2(a, y0), ImVec2(b, y1), IM_COL32(18, 16, 16, 255));
    const float h = y1 - y0, period = std::max(6.0f, h * 1.6f), w = period * 0.5f;
    const ImU32 col = col32(rgb);
    // Stripes on a fixed grid (in screen x) so they do not crawl as zones are clipped differently.
    for (float x = std::floor((a - h) / period) * period; x < b; x += period)
        dl->AddQuadFilled(ImVec2(x, y1), ImVec2(x + w, y1), ImVec2(x + w + h, y0), ImVec2(x + h, y0), col);
    dl->PopClipRect();
}

constexpr uint32_t kBandEdgeRgb = 0x5a8fe0;  // the pinned band's bottom edge (and its "+N pinned" badge)

// Tooltips of the "Pin to top" menu entries (pinned band).
constexpr const char* kPinTip =
    "Keep it in a band at the top of the timeline that does not scroll, so that it\n"
    "stays in view while threads and fibers come and go (until the viewer closes).\n"
    "Drag the labels in the band to reorder them.";
constexpr const char* kPinAllTip =
    "The same in every process that has it, also processes that connect later\n"
    "(kept for the next start).";

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Frame orchestration
// ---------------------------------------------------------------------------------------------------------------
void Timeline::draw(const ImVec2& size) {
    const uint64_t t_begin = monotonic_ns();
    ++frame_;
    if (frame_ == 0) frame_ = 1;
    selection_changed_ = false;
    // The fiber whose row label is marked: a slice hovered in the last frame (labels are drawn before this frame's
    // hover is known), in the timeline or a panel, else the selected slice.
    hover_slice_prev_ =
        hover_.kind == Hover::Kind::Zone && (hover_.zone.flags & zflags::FiberSlice) ? hover_.ref : ZoneRef{};
    link_fiber_ = kNone;
    for (const ZoneRef& r : {hover_slice_prev_, panel_mark_ == PanelMark::Zone ? panel_zone_ : ZoneRef{}, selected_}) {
        const Zone* z = r.valid() ? m_.resolve(r) : nullptr;
        if (!z || !(z->flags & zflags::FiberSlice) || z->loc >= m_.tracks().size()) continue;
        link_fiber_ = z->loc;
        link_rgb_ = m_.zone_color(*z);
        break;
    }
    hover_ = Hover{};
    stats_ = DrawStats{};
    slices_drawn_.clear();
    sev_budget_ = kSeverityBudget;
    update_problem_counts();
    // Highlight animation: one brightness wave (0 -> 1 -> 0 every kGlowPeriodNs) that everything selected or hovered
    // follows in step.
    glow_ = 0.5f;  // (steady, when animation is off: the colours themselves)
    if (settings.animate_highlights) {
        constexpr double kTwoPi = 6.283185307179586;
        glow_ = float(0.5 - 0.5 * std::cos(kTwoPi * double(t_begin % kGlowPeriodNs) / double(kGlowPeriodNs)));
    }
    animated_ = false;
    ensure_groups();
    update_origin();

    const ImGuiStyle& style = ImGui::GetStyle();
    const float fs = ImGui::GetFontSize();
    lane_h_ = std::round(fs + 6);
    header_h_ = std::round(fs + 5);
    proc_h_ = std::round(fs * 1.75f + 8);
    frame_h_ = std::round(fs + 3);
    counter_h_ = std::round(fs * 3.2f);
    label_w_ = std::clamp(label_w_, fs * 8, std::max(fs * 8, size.x * 0.5f));
    if (const ImFont* font = ImGui::GetFont();
        font && (font != glyph_key_ || font->IndexAdvanceX.Size != glyph_key_n_ || fs != glyph_key_fs_)) {
        float mn = font->FallbackAdvanceX;
        for (float a : font->IndexAdvanceX)
            if (a > 0 && a < mn) mn = a;
        min_glyph_w_ = std::max(0.5f, mn * fs / std::max(1.0f, font->FontSize));
        glyph_key_ = font;
        glyph_key_n_ = font->IndexAdvanceX.Size;
        glyph_key_fs_ = fs;
    }

    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float scrollbar = style.ScrollbarSize;
    // (The splitter may change label_w_ during the frame: this frame is drawn with label_w throughout.)
    const float label_w = label_w_;
    area_x0_ = p0.x + label_w;
    area_w_ = std::max(50.0f, size.x - label_w - scrollbar);

    const bool have_data = m_.timeline_first() <= m_.timeline_last();
    step_animation();
    if (have_data) {
        if (!have_view_ || (auto_fit_ && !user_navigated_ && !animating_ && !follow_live)) fit_all(false);
        if (follow_live && !animating_) {
            const int64_t now = m_.any_live() ? m_.timeline_now() : m_.timeline_last();
            int64_t span = sat_sub(view_end(), start_);
            if (!user_navigated_) {
                // Until the user zooms: show all data, growing up to a 10 s window that then scrolls.
                const int64_t extent = sat_sub(now, m_.timeline_first());
                span = std::clamp<int64_t>(sat_add(extent, extent / 20), 1000000, 10000000000ll);
                npp_ = double(span) / std::max(1.0f, area_w_);
            }
            start_ = sat_sub(sat_add(now, span / 50), span);
        }
    }

    ImDrawList* wdl = ImGui::GetWindowDrawList();
    const float ruler_h = std::round(fs * 2.45f);  // tick labels on top, cursor / range readouts below
    const float ov_h = std::round(fs * 0.75f);
    // Top-left corner: span and cursor readout.
    {
        wdl->AddRectFilled(p0, ImVec2(area_x0_, p0.y + ruler_h + ov_h), IM_COL32(28, 30, 36, 255));
        std::string span = "view " + format_duration(sat_sub(view_end(), start_));
        text_at(wdl, p0.x + 6, p0.y + (ruler_h - fs) * 0.5f, kDimText, span);
        if (range_valid_) {
            std::string r = "range " + format_duration(sat_sub(range_t1_, range_t0_));
            text_at(wdl, p0.x + 6, p0.y + ruler_h - 2, IM_COL32(120, 180, 255, 255), r);
        }
    }
    // Keyboard zoom (W/S) anchors on the mouse while it is over the timeline (ruler, overview or tracks), as in
    // chrome://tracing. The wheel zooms around it over the ruler too (the tracks handle their own wheel input).
    {
        const ImGuiIO& io = ImGui::GetIO();
        const ImVec2 mp = io.MousePos;
        const bool over = mp.x >= area_x0_ && mp.x < area_x0_ + area_w_ && mp.y >= p0.y && mp.y < p0.y + size.y &&
                          ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
        zoom_anchor_x_ = over ? mp.x - area_x0_ : area_w_ * 0.5f;
        if (over && mp.y < p0.y + ruler_h && io.MouseWheel != 0.0f) wheel_zoom(io.MouseWheel, mp.x - area_x0_);
    }
    draw_ruler(wdl, ImVec2(area_x0_, p0.y), area_w_, ruler_h);
    draw_overview(wdl, ImVec2(area_x0_, p0.y + ruler_h), area_w_, ov_h);
    // Label column splitter: the divider between the labels and the timeline area, over the corner here and over
    // the tracks below. Highlighted over its whole height while either part is hovered or dragged (this part knows
    // the other's state of the last frame).
    auto draw_divider = [&](ImDrawList* d, float y0, float y1, int state) {
        if (state > 0)
            d->AddRectFilled(ImVec2(area_x0_ - kLabelSplitW, y0), ImVec2(area_x0_, y1),
                             IM_COL32(90, 130, 200, state > 1 ? 200 : 120));
        else
            d->AddLine(ImVec2(area_x0_ - 0.5f, y0), ImVec2(area_x0_ - 0.5f, y1),
                       ImGui::GetColorU32(ImGuiCol_Separator));
    };
    const int corner_split = label_splitter("##label_split_top", p0.x, p0.y, ruler_h + ov_h);
    draw_divider(wdl, p0.y, p0.y + ruler_h + ov_h, std::max(corner_split, label_split_state_));

    // ---- tracks (scrolling child) ----
    const float child_y0 = p0.y + ruler_h + ov_h;
    const float child_h = std::max(10.0f, size.y - ruler_h - ov_h);
    // The scrollbars, in a column right of the child (not ImGui's own, which would span the band too): the pinned
    // band's beside the band (while it scrolls), the rows' below it, each beside what it scrolls. Like ImGui's own
    // they use the last frame's sizes, and they take effect in this frame (the band before it is laid out, the rows
    // through the child's scroll). The wheel over the column scrolls what is beside it.
    const float bars_x0 = p0.x + size.x - scrollbar, bars_x1 = p0.x + size.x;
    {
        const ImGuiIO& io = ImGui::GetIO();
        const ImVec2 mp = io.MousePos;
        const float rows_y0 = child_y0 + pin_h_, rows_y1 = child_y0 + child_h;
        const bool band_scrolls = pin_h_ > 0 && band_content_h_ > band_view_h_ + 0.5f;
        const float band_range = band_content_h_ - band_view_h_;
        band_bar_active_ = false;
        if (band_scrolls) {
            ImS64 v = ImS64(band_scroll_);
            const ImS64 v0 = v;
            band_bar_active_ = ImGui::ScrollbarEx(ImRect(bars_x0, child_y0, bars_x1, child_y0 + band_view_h_),
                                                  ImGui::GetID("##band_bar"), ImGuiAxis_Y, &v, ImS64(band_view_h_),
                                                  ImS64(band_content_h_), ImDrawFlags_RoundCornersNone);
            if (v != v0) band_scroll_ = std::clamp(float(v), 0.0f, band_range);
        }
        float rows_to = -1;  // new scroll of the rows (-1: unchanged)
        if (rows_y1 - rows_y0 >= 1) {
            const float view = rows_y1 - rows_y0;
            ImS64 v = ImS64(rows_scroll_);
            const ImS64 v0 = v;
            ImGui::ScrollbarEx(ImRect(bars_x0, rows_y0, bars_x1, rows_y1), ImGui::GetID("##rows_bar"), ImGuiAxis_Y, &v,
                               ImS64(view), ImS64(view + rows_scroll_max_), ImDrawFlags_RoundCornersNone);
            if (v != v0) rows_to = float(v);
        }
        if (io.MouseWheel != 0.0f && ImGui::IsWindowHovered() && mp.x >= bars_x0 && mp.x < bars_x1 &&
            mp.y >= child_y0 && mp.y < rows_y1) {
            const float step = io.MouseWheel * lane_h_ * 3.0f;
            if (mp.y >= rows_y0) rows_to = std::clamp(rows_scroll_ - step, 0.0f, rows_scroll_max_);
            else if (band_scrolls) band_scroll_ = std::clamp(band_scroll_ - step, 0.0f, band_range);
        }
        if (rows_to >= 0) ImGui::SetNextWindowScroll(ImVec2(-1.0f, rows_to));
    }
    ImGui::SetCursorScreenPos(ImVec2(p0.x, child_y0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::BeginChild("##tracks", ImVec2(bars_x0 - p0.x, child_h), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNavInputs);
    // No padding or spacing for the child itself (taken by BeginChild / EndChild); the default style inside, so that
    // menus and tooltips opened from the rows get their usual padding (items here are placed explicitly).
    ImGui::PopStyleVar(2);
    update_related(2.0);         // (before the layout: it applies a finished arrangement)
    if (pending_scroll_ >= 0) {  // (scroll_tracks_to: takes effect in the next frame)
        ImGui::SetScrollY(pending_scroll_);
        pending_scroll_ = -1;
    }
    float scroll = ImGui::GetScrollY();
    // Rows come and go while panning (hide_idle_tracks), with live data and on collapse: keep an item on screen (the
    // one under the mouse, else the selection's track, else the first one at the top) where it was, unless the view
    // is at the top.
    // (The view height below the pinned band as of the last frame: the band is sized after the layout.)
    float focus_y = -1;
    {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        const float rows_y0 = ImGui::GetWindowPos().y + pin_h_, rows_y1 = ImGui::GetWindowPos().y + child_h;
        const bool drag = drag_button_ >= 0 && dragging_;  // (the dragged rows, also with the mouse outside)
        if ((drag || (ImGui::IsWindowHovered() && mp.x < area_x0_ + area_w_)) && rows_y1 > rows_y0 + 1 &&
            (drag || (mp.y >= rows_y0 && mp.y < rows_y1)))
            focus_y = std::clamp(mp.y, rows_y0, rows_y1 - 1) - rows_y0 + scroll;
    }
    const ScrollAnchors anchors = scroll > 0 ? pick_scroll_anchors(scroll, child_h - pin_h_, focus_y) : ScrollAnchors{};
    const uint32_t gen_before = layout_gen_;
    const float pin_before = pin_h_;
    // A reveal that finishes in this frame (no zoom animation running) needs the rows of the view as it is now: an
    // expensive layout is otherwise rebuilt at a limited rate and can still show the rows of an earlier view.
    if (reveal_.valid() && !animating_) layout_dirty_ = true;
    build_layout();
    // ---- pinned band ----
    // The pinned items sit at the top of the child and do not scroll with the rows; the rows scroll in the view below
    // it (view_h high). The band is as high as its items, at most settings.pinned_band_share of the height (the user
    // drags its bottom edge): beyond that counter plots shrink down to two lines of text, then the band scrolls on its
    // own (band_scroll_). Items out of its view are counted on its last label. No band in a window too low for it.
    size_t pin_shown = 0;
    uint32_t band_gen = 0;  // layout the band was sized for (a reveal below may lay out again)
    auto size_band = [&] {
        band_gen = layout_gen_;
        pin_shown = 0;
        pin_h_ = 0;
        band_tracks_ = false;
        band_content_h_ = band_view_h_ = 0;
        for (BandItem& it : band_items_) it.shown = false;
        if (band_items_.empty()) return;
        const float share = std::isfinite(settings.pinned_band_share) ? settings.pinned_band_share : kDefaultBandShare;
        const float max_h =
            std::min(std::floor(child_h * std::clamp(share, 0.05f, 0.95f)), child_h - lane_h_ * 3) - kBandEdge;
        if (max_h < lane_h_) return;
        float fixed = 0;
        size_t n_counters = 0;
        for (const BandItem& it : band_items_) {
            fixed += it.counter ? 0.0f : it.h;
            n_counters += it.counter ? 1 : 0;
        }
        const float hi = counter_h_, lo = std::min(hi, std::round(fs * 2 + 8));
        const float row_h = n_counters ? std::clamp(std::floor((max_h - fixed) / float(n_counters)), lo, hi) : hi;
        float by = 0;
        for (BandItem& it : band_items_) {
            it.y = by;
            if (it.counter) pinned_rows_[it.first_row].h = row_h;
            by += it.counter ? row_h : it.h;
        }
        band_content_h_ = by;
        band_view_h_ = std::min(by, max_h);
        band_scroll_ = std::clamp(band_scroll_, 0.0f, band_content_h_ - band_view_h_);
        for (BandItem& it : band_items_) {
            const float h = it.counter ? row_h : it.h;
            it.shown = it.y < band_scroll_ + band_view_h_ && it.y + h > band_scroll_;
            pin_shown += it.shown ? 1 : 0;
            band_tracks_ = band_tracks_ || (it.shown && !it.counter);
        }
        pin_h_ = band_view_h_ + kBandEdge;
    };
    size_band();
    pin_left_out_ = pin_h_ > 0 ? band_items_.size() - pin_shown : 0;
    float view_h = child_h - pin_h_;
    // ---- end pinned band ----
    if (anchors.n > 0 && (layout_gen_ != gen_before || pin_h_ != pin_before)) {
        // The anchor keeps its screen position (wpos.y + pin_h_ - scroll + y), also when the band's height changed.
        // The view may then reach past the end of the rows (rows below it went idle): that empty space stays until
        // the user scrolls up, instead of the rows on screen moving down. Nothing left to hold: the rows end at the
        // bottom of the view at most.
        float y = 0, s = std::min(scroll, std::max(0.0f, content_h_ - view_h));
        if (const int k = resolve_scroll_anchor(anchors, y); k >= 0)
            s = std::max(0.0f, scroll + (y - anchors.a[k].y) + (pin_h_ - pin_before));
        if (s != scroll) {
            if (drag_button_ >= 0) drag_start_scroll_ += s - scroll;  // (a drag sets the scroll from its start)
            scroll = s;
            ImGui::SetScrollY(scroll);
        }
    }
    const ImVec2 wpos = ImGui::GetWindowPos();
    // Go to a thread name / fiber group (go_to_name): scroll its next place into view, the time range stays.
    if (goto_pending_) {
        goto_pending_ = false;
        const bool fiber = goto_fiber_;
        const std::string name = std::move(goto_name_);
        goto_name_.clear();
        set_name_hidden(fiber, name, false);  // (the user asked to go there)
        if (layout_dirty_) build_layout();
        std::vector<NameTarget> targets = name_targets(fiber, name);
        if (targets.empty()) {
            // Not laid out: leave the focus on an arrangement; show the first hidden process holding it when no
            // shown one does.
            bool changed = false;
            if (focus_active()) {
                set_arrange_focus(false);
                changed = true;
            }
            const PinKind kind = fiber ? PinKind::Fibers : PinKind::Thread;
            bool in_shown = false;
            for (uint32_t si : order_)
                in_shown = in_shown || (si < groups_.size() && groups_[si].visible && item_in(kind, si, name));
            // (A hidden process may not be classified and packed: its tracks are checked one by one.)
            for (uint32_t si : order_) {
                if (in_shown || si >= groups_.size() || si >= m_.streams().size() || groups_[si].visible) continue;
                bool has = false;
                for (uint32_t ti : m_.stream(si).tracks())
                    if (m_.track(ti).is_fiber() == fiber && filter_key(ti) == name) {
                        has = true;
                        break;
                    }
                if (!has) continue;
                groups_[si].visible = true;
                changed = true;
                break;
            }
            if (changed) {
                layout_dirty_ = true;
                build_layout();
                targets = name_targets(fiber, name);
            }
        }
        if (layout_gen_ != band_gen) {
            size_band();
            view_h = child_h - pin_h_;
        }
        if (!targets.empty()) {
            // The next one below the last one gone to for this name, else the first one.
            size_t k = 0;
            if (goto_last_fiber_ == fiber && goto_last_name_ == name)
                for (size_t i = 0; i < targets.size(); ++i)
                    if (targets[i].same(goto_last_)) {
                        k = (i + 1) % targets.size();
                        break;
                    }
            const NameTarget& t = targets[k];
            goto_last_ = t;
            goto_last_fiber_ = fiber;
            goto_last_name_ = name;
            goto_flash_ = t;
            goto_flash_until_ns_ = monotonic_ns() + kRevealFlashNs;
            if (t.band >= 0 && size_t(t.band) < band_items_.size()) {
                // Pinned: the band scrolls (on its own) to show it, as far as it fits.
                const BandItem& it = band_items_[size_t(t.band)];
                const float h = std::min(it.h, band_view_h_);
                if (it.y < band_scroll_) band_scroll_ = it.y;
                else if (it.y + h > band_scroll_ + band_view_h_) band_scroll_ = it.y + h - band_view_h_;
                size_band();
                view_h = child_h - pin_h_;
            } else {
                // Unless it is well inside the view (below a sticky process header): to the upper third.
                const float top = settings.sticky_process_headers && scroll > 0 ? proc_h_ : 0.0f;
                if (t.y < scroll + top + lane_h_ || t.y > scroll + view_h - lane_h_ * 2) {
                    const float s = std::clamp(t.y - view_h * 0.3f, 0.0f, std::max(0.0f, content_h_ - view_h));
                    if (std::fabs(s - scroll) >= 1.0f) {
                        scroll = s;
                        ImGui::SetScrollY(scroll);
                    }
                }
            }
        }
    }
    // Reveal a zone (selection from a panel, zoom to zone) by scrolling its row into view.
    if (reveal_.valid()) {
        const uint32_t rt = reveal_.track;
        // The user asked to go there: show its process and its name again.
        auto show_track = [&](uint32_t track) {
            if (track < m_.tracks().size()) {
                const uint32_t si = m_.track(track).stream;
                if (si < groups_.size() && !groups_[si].visible) {
                    groups_[si].visible = true;
                    build_layout();
                }
            }
            if (unhide_track(track)) build_layout();
            if (focus_active() && !is_arranged(track)) {  // and leave the focus on the arrangement
                set_arrange_focus(false);
                build_layout();
            }
            for (int k = 0; k < 2 && expand_fiber_group_of(track); ++k) build_layout();
            if (expand_thread_group_of(track)) build_layout();
        };
        show_track(rt);
        if (reveal_also_.valid()) show_track(reveal_also_.track);
        if (layout_gen_ != band_gen) {
            size_band();
            view_h = child_h - pin_h_;
        }
        // A row in the pinned band: the band scrolls (on its own) to show its item, as far as it fits.
        if (const uint32_t bt = track_in_band(rt) ? rt : kNone; bt != kNone) {
            const Track& t = m_.track(bt);
            for (const BandItem& it : band_items_) {
                bool match = it.track == bt;
                if (!match && t.is_fiber() && it.group != kNone && it.stream == t.stream &&
                    it.stream < groups_.size()) {
                    const auto f = groups_[it.stream].fiber_life.find(bt);
                    match = f != groups_[it.stream].fiber_life.end() && f->second.group == it.group;
                }
                if (!match) continue;
                const float h = std::min(it.h, band_view_h_);
                if (it.y < band_scroll_) band_scroll_ = it.y;
                else if (it.y + h > band_scroll_ + band_view_h_) band_scroll_ = it.y + h - band_view_h_;
                size_band();
                break;
            }
        }
        // A row in the pinned band needs no scrolling of the rows: scroll them only for the other one, if any.
        ZoneRef primary = reveal_, toward = reveal_also_;
        if (track_in_band(primary.track)) {
            primary = toward.valid() && !track_in_band(toward.track) ? toward : ZoneRef{};
            toward = {};
        } else if (toward.valid() && track_in_band(toward.track)) {
            toward = {};
        }
        TrackGeom rg;
        if (primary.valid() && geom_of(primary.track, rg)) {
            const float half = lane_h_ * 0.5f;
            // Scrolled, the top of the view can be under a sticky process header: a row there counts as hidden.
            const float top = settings.sticky_process_headers && scroll > 0 ? proc_h_ : 0.0f;
            float y = rg.header_y, s = scroll;
            if (!zone_row_y(primary, y)) {
                // Its row is not laid out (collapsed track or process): the track header goes to the upper third.
                if (y < scroll + top + lane_h_ || y > scroll + view_h - lane_h_ * 2) s = y - view_h * 0.3f;
            } else if (y + half <= scroll + top || y - half >= scroll + view_h) {
                // Off screen: the header goes to the upper third when the row fits below it, else the row to the
                // lower third.
                s = rg.header_y - view_h * 0.3f;
                if (y > s + view_h - lane_h_ * 2) s = y - view_h * 0.7f;
            } else {
                // On screen: nothing moves, except that a row cut off by an edge of the view is brought fully into
                // view (less than a row; below a sticky header).
                s = std::min(y - half - top, std::max(scroll, y + half - view_h));
            }
            // A second row to show "toward" (the other end of a flow): both rows in view when they fit, with a
            // margin (nothing moves when both already are); else the zone's row near the edge away from the other
            // row, so that most of the view shows the direction the flow goes.
            float y2 = 0, y1 = 0;
            if (toward.valid() && zone_row_y(primary, y1) && zone_row_y(toward, y2) && y1 != y2) {
                const float lo = std::min(y1, y2) - half, hi = std::max(y1, y2) + half;
                if (hi - lo <= view_h) {
                    const float m = std::min(lane_h_, (view_h - (hi - lo)) * 0.5f);
                    if (lo - m < scroll) s = lo - m;
                    else if (hi + m > scroll + view_h) s = hi + m - view_h;
                    else s = scroll;
                } else {
                    constexpr float kEdge = 0.15f;  // share of the view left on the zone's far side
                    s = y2 > y1 ? y1 - half - view_h * kEdge : y1 + half - view_h * (1.0f - kEdge);
                }
            }
            if (std::fabs(s - scroll) >= 1.0f) {  // (ImGui keeps whole pixels)
                scroll = std::clamp(s, 0.0f, std::max(0.0f, content_h_ - view_h));
                ImGui::SetScrollY(scroll);
            }
        }
        // While a zoom animation runs, rows come and go (hide_idle_tracks): keep the zone in view until it ends.
        if (!animating_) reveal_ = reveal_also_ = {};
    }
    // The scrolling rows start below the pinned band [band_y0, clip_y0) and pass under it.
    content_top_screen_ = wpos.y + pin_h_ - scroll;
    view_y0_ = scroll;
    view_y1_ = scroll + view_h;
    // Where the band's threads and fiber rows are this frame, in content coordinates as the scrolled rows (screen y
    // = content_top_screen_ + y), for flows, marks and geom_of; those scrolled out of the band's view are not laid
    // out.
    {
        const float to_content = scroll - pin_h_ - band_scroll_;  // item y -> content y
        for (const BandItem& it : band_items_) {
            if (it.track != kNone) {
                TrackGeom& tg = geom_[it.track];
                tg.frame = it.shown ? layout_gen_ : 0;
                tg.header_y = it.y + header_h_ * 0.5f + to_content;
                tg.lanes_y = it.y + header_h_ + to_content;
            } else if (it.group != kNone && it.stream < groups_.size()) {
                GroupState& g = groups_[it.stream];
                if (it.group >= g.fiber_groups.size()) continue;
                GroupState::FiberGroup& fg = g.fiber_groups[it.group];
                fg.band_shown = it.shown;
                fg.y = it.y + to_content;
                for (uint32_t k = it.first_row; k < it.first_row + it.rows; ++k) {
                    const Row& r = pinned_rows_[k];
                    if (r.type == RowType::FiberRow && r.track < g.band_row_y.size())
                        g.band_row_y[r.track] = it.shown ? it.y + r.y + to_content : kNoRowY;
                }
            }
        }
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float band_y0 = wpos.y;
    const float clip_y0 = wpos.y + pin_h_, clip_y1 = wpos.y + child_h;
    const float area_x1 = area_x0_ + area_w_;
    // Hit tests of timeline content only count while the mouse is really over the (unobstructed) timeline area;
    // zones extending left of the view would otherwise be "hovered" through the label column.
    // The splitter's button comes before the row labels: the first item under the mouse gets the hover, so the
    // label buttons it overlaps do not react. While it is dragged nothing else in the timeline is hovered.
    const int tracks_split = label_splitter("##label_split", wpos.x, band_y0, child_h);
    label_split_state_ = std::max(corner_split, tracks_split);
    // The pinned band's bottom edge (a splitter: drag to resize the band, double-click for the default height). Also
    // before the row labels.
    band_edge_state_ = 0;
    band_y0_screen_ = band_y0;
    band_y1_screen_ = pin_h_ > 0 ? clip_y0 - kBandEdge : -1e9f;
    if (pin_h_ > 0) {
        const float ey0 = clip_y0 - kBandEdge - 2, ey1 = clip_y0 + 3;
        ImGui::SetCursorScreenPos(ImVec2(wpos.x, ey0));
        ImGui::InvisibleButton("##band_edge", ImVec2(area_x1 - wpos.x, ey1 - ey0));
        const bool hovered = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
        if (hovered || active) {
            band_edge_state_ = active ? 2 : 1;
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        }
        if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            settings.pinned_band_share = kDefaultBandShare;
        } else if (active && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.0f)) {
            // (The band then is as high as its items, at most this.)
            const float want = ImGui::GetIO().MousePos.y - band_y0 + kBandEdge * 0.5f;
            settings.pinned_band_share = std::clamp(want / child_h, 0.05f, 0.95f);
        }
        if (hovered && !active)
            ImGui::SetTooltip(
                "Pinned band: drag its edge to make it higher or lower, double-click for the default height.\n"
                "It scrolls when its items need more room (wheel over its labels, or its scrollbar).");
    }
    // (Also while the band's scrollbar is dragged and the mouse wanders into the timeline.)
    band_ui_hot_ = band_edge_state_ != 0 || band_bar_active_;
    const bool child_hovered = ImGui::IsWindowHovered() && corner_split < 2 && tracks_split < 2;
    mouse_x_ = ImGui::GetIO().MousePos.x;
    mouse_y_ = ImGui::GetIO().MousePos.y;
    if (!child_hovered || band_ui_hot_ || mouse_x_ < area_x0_ || mouse_x_ >= area_x1 || mouse_y_ < band_y0 ||
        mouse_y_ >= clip_y1)
        mouse_x_ = mouse_y_ = -1e9f;
    // Over the band the mouse is only the band's: rows passing under it are not hovered there (the cursor line
    // follows mouse_x_ in both).
    const float band_mouse_y = mouse_y_;
    if (mouse_y_ < clip_y0) mouse_y_ = -1e9f;

    // Visible rows: binary search the first row ending below the top of the viewport.
    auto first =
        std::lower_bound(rows_.begin(), rows_.end(), view_y0_, [](const Row& r, float y) { return r.y + r.h < y; });
    // Sticky process header (settings.sticky_process_headers): the header of the process whose rows are at the top
    // of the view, once it is scrolled out above, is drawn again at the top of the rows, where the next process's
    // header pushes it out. The rows pass under it [clip_y0, rows_y0): they are clipped and not hovered there.
    const Row* sticky = nullptr;
    float sticky_y = clip_y0, rows_y0 = clip_y0;
    if (settings.sticky_process_headers && first != rows_.end()) {
        auto it = first;
        while (it != rows_.begin() && it->type != RowType::ProcHeader && it->type != RowType::ArrangeHeader) --it;
        if (it->type == RowType::ProcHeader && it->y < view_y0_ && it->stream < groups_.size() &&
            !groups_[it->stream].layout_collapsed) {
            for (auto nx = std::next(it); nx != rows_.end() && nx->y < view_y0_ + proc_h_; ++nx)
                if (nx->type == RowType::ProcHeader) {
                    sticky_y = std::min(sticky_y, content_top_screen_ + nx->y - proc_h_);
                    break;
                }
            if (sticky_y + proc_h_ > clip_y0 + 0.5f) {
                sticky = &*it;
                rows_y0 = sticky_y + proc_h_;
            }
        }
    }
    sticky_h_ = rows_y0 - clip_y0;
    if (mouse_y_ < rows_y0) mouse_y_ = -1e9f;
    std::vector<uint32_t> shade_tracks;
    std::vector<const Row*> shade_rows;
    // A row at screen y, clipped to [cy0, cy1) (the scrolled view or the band).
    auto draw_one = [&](const Row& r, float y, float cy0, float cy1) {
        ++stats_.rows_drawn;
        // Timeline area.
        dl->PushClipRect(ImVec2(area_x0_, cy0), ImVec2(area_x1, cy1), true);
        draw_row_content(dl, r, y);
        dl->PopClipRect();
        // Label column.
        dl->PushClipRect(ImVec2(wpos.x, cy0), ImVec2(area_x0_, cy1), true);
        draw_row_label(dl, r, wpos.x, y, label_w);
        dl->PopClipRect();
    };
    // A row at screen y; of a Lanes row (all lanes of a possibly very deep track) only the lanes visible in [cy0, cy1).
    auto draw_row = [&](const Row& r, float y, float cy0, float cy1) {
        if (r.type != RowType::Lanes) {
            draw_one(r, y, cy0, cy1);
            return;
        }
        const float n = float(r.count);
        const uint32_t l0 = static_cast<uint32_t>(std::clamp(std::floor((cy0 - y) / lane_h_), 0.0f, n));
        const uint32_t l1 = static_cast<uint32_t>(std::clamp(std::ceil((cy1 - y) / lane_h_), 0.0f, n));
        for (uint32_t li = l0; li < l1; ++li) {
            const int32_t lane = int32_t(li) < r.lane ? int32_t(li) : -1 - (int32_t(li) - r.lane);
            const float ly = lane_h_ * float(li);
            draw_one(Row{RowType::Lane, r.y + ly, lane_h_, r.stream, r.track, lane, 0}, y + ly, cy0, cy1);
        }
    };
    // (ImGui's clip rect, not only the draw list's: label buttons of rows under the band must not take the mouse.)
    ImGui::PushClipRect(ImVec2(wpos.x, rows_y0), ImVec2(wpos.x + size.x, clip_y1), true);
    for (auto it = first; it != rows_.end() && it->y < view_y1_; ++it) {
        const Row& r = *it;
        draw_row(r, content_top_screen_ + r.y, rows_y0, clip_y1);
        if ((r.type == RowType::TrackHeader || r.type == RowType::Lanes) &&
            (shade_tracks.empty() || shade_tracks.back() != r.track))
            shade_tracks.push_back(r.track);
        // Rows of a stream outside its track blocks (fiber groups, thread groups, counters, frame sets): the memory
        // budget's horizons are the stream's.
        switch (r.type) {
            case RowType::FiberHeader:
            case RowType::FiberGroup:
            case RowType::FiberRow:
            case RowType::ThreadGroup:
            case RowType::CounterHeader:
            case RowType::Counter:
            case RowType::FrameSet:
                if (r.stream < m_.streams().size() && m_.stream(r.stream).evicted_low_before() != kTimeMin)
                    shade_rows.push_back(&r);
                break;
            default: break;
        }
    }
    ImGui::PopClipRect();
    // Shading of dropped / reduced-detail / evicted ranges over each visible track block.
    dl->PushClipRect(ImVec2(area_x0_, clip_y0), ImVec2(area_x1, clip_y1), true);
    for (uint32_t ti : shade_tracks) {
        const TrackGeom& g = geom_[ti];
        const float y0 = content_top_screen_ + g.header_y - header_h_ * 0.5f;
        const float y1 = content_top_screen_ + g.lanes_y + lane_h_ * float(g.collapsed ? 0 : g.lanes + g.overflow);
        draw_track_shading(dl, ti, y0, y1);
    }
    for (const Row* r : shade_rows) {
        const float y = content_top_screen_ + r->y;
        draw_evicted_shading(dl, m_.stream(r->stream), y, y + r->h,
                             r->type == RowType::FiberHeader || r->type == RowType::CounterHeader);
    }
    // Range selection and flash marker (over the rows and over the band).
    auto time_marks = [&](float y0, float y1) {
        if (range_valid_) {
            const float xa = x_of(range_t0_), xb = x_of(range_t1_);
            dl->AddRectFilled(ImVec2(xa, y0), ImVec2(std::max(xb, xa + 1), y1), IM_COL32(80, 150, 255, 36));
            dl->AddLine(ImVec2(xa, y0), ImVec2(xa, y1), IM_COL32(110, 170, 255, 200));
            dl->AddLine(ImVec2(xb, y0), ImVec2(xb, y1), IM_COL32(110, 170, 255, 200));
        }
        if (flash_until_ns_ > monotonic_ns()) {
            const float x = x_of(flash_t_);
            dl->AddLine(ImVec2(x, y0), ImVec2(x, y1), IM_COL32(255, 120, 60, 230), 2.0f);
        }
    };
    auto cursor_line = [&](float y0, float y1) {
        if (mouse_x_ >= area_x0_ && mouse_x_ < area_x1)
            dl->AddLine(ImVec2(mouse_x_, y0), ImVec2(mouse_x_, y1), IM_COL32(255, 255, 255, 60));
    };
    time_marks(clip_y0, clip_y1);
    dl->PopClipRect();

    // ---- pinned band ----
    // Its rows (before the overlays, which are drawn over the band's rows as over the scrolled ones).
    const float by1 = clip_y0 - kBandEdge;  // (the line at the bottom of the band)
    if (pin_h_ > 0) {
        // (Only above its bottom line: a band row cut off there is drawn, and hit-tested, whole; the part below must
        // not take the mouse from the scrolled rows under it.)
        mouse_y_ = band_mouse_y < by1 ? band_mouse_y : -1e9f;
        ImGui::PushClipRect(ImVec2(wpos.x, band_y0), ImVec2(wpos.x + size.x, clip_y0), true);
        ImGui::PushID("pinned");  // (its rows' label buttons and menus apart from the same item's in a process)
        // Items out of the band's view: a badge at the bottom right of the label column that opens the list of all
        // pins. (Its button goes before the rows' labels: the first item under the mouse takes the hover.)
        const size_t left_out = band_items_.size() - pin_shown;
        char more[64] = "";
        ImVec2 ba, bb;
        if (left_out) {
            std::snprintf(more, sizeof(more), "+%zu pinned", left_out);
            const ImVec2 ts = ImGui::CalcTextSize(more);
            bb = ImVec2(area_x0_ - kLabelSplitW - 1, by1 - 1);
            ba = ImVec2(bb.x - ts.x - 8, bb.y - ts.y - 2);
            ImGui::SetCursorScreenPos(ba);
            if (ImGui::InvisibleButton("##pins_more", ImVec2(bb.x - ba.x, bb.y - ba.y))) open_pinned_list();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "%zu more pinned items are out of the band's view.\n"
                    "Click for the list of all pinned items (go to one, unpin, reorder); or scroll the band\n"
                    "(wheel over its labels, or its scrollbar), or drag its bottom edge down.",
                    left_out);
        }
        for (const BandItem& it : band_items_) {
            if (!it.shown || it.stream >= m_.streams().size()) continue;
            for (uint32_t k = it.first_row; k < it.first_row + it.rows; ++k) {
                const Row& r = pinned_rows_[k];
                const float y = band_y0 + it.y - band_scroll_ + r.y;
                if (y >= by1) break;
                if (y + r.h <= band_y0) continue;  // (scrolled above the band's top)
                if (r.type == RowType::Gap ||
                    (r.type == RowType::Counter && r.track >= m_.stream(r.stream).counters().size()))
                    continue;
                draw_row(r, y, band_y0, by1);
            }
        }
        if (left_out) {
            const bool hot = ImGui::IsMouseHoveringRect(ba, bb) && ImGui::IsWindowHovered();
            dl->AddRectFilled(ba, bb, hot ? IM_COL32(60, 64, 80, 240) : IM_COL32(40, 40, 46, 230), 3.0f);
            dl->AddRect(ba, bb, col32(kBandEdgeRgb, hot ? 255 : 150), 3.0f);
            text_at(dl, ba.x + 4, ba.y + 1, IM_COL32(170, 230, 170, 255), more);
        }
        dl->PushClipRect(ImVec2(area_x0_, band_y0), ImVec2(area_x1, by1), true);
        for (const BandItem& it : band_items_) {
            const float iy = band_y0 + it.y - band_scroll_;
            if (it.shown && it.track != kNone) draw_track_shading(dl, it.track, iy, iy + it.h - 3);
        }
        time_marks(band_y0, by1);
        dl->PopClipRect();
        // The band's bottom edge: a line in an accent colour between dark ones, across labels and timeline (the
        // rows below pass under it; a shadow on them follows), lighter while the mouse is on it (a splitter).
        const uint32_t edge_rgb = band_edge_state_ ? mix_rgb(kBandEdgeRgb, 0xffffff, 0.45f) : kBandEdgeRgb;
        dl->AddRectFilled(ImVec2(wpos.x, by1), ImVec2(wpos.x + size.x, clip_y0), IM_COL32(12, 13, 17, 255));
        dl->AddRectFilled(ImVec2(wpos.x, by1 + 1), ImVec2(wpos.x + size.x, clip_y0 - 1), col32(edge_rgb));
        ImGui::PopID();
        ImGui::PopClipRect();
        mouse_y_ = band_mouse_y < rows_y0 ? -1e9f : band_mouse_y;
    }

    // ---- overlays ----
    // Flows, related and selection marks, fiber links: clipped to the scrolled rows, and while the band holds
    // threads or fiber groups, to the band or both by where they are (set_overlay_clip).
    band_mouse_y_ = band_mouse_y < clip_y0 ? band_mouse_y : -1e9f;
    overlay_rects_[1][0] = ImVec2(area_x0_, clip_y0);
    overlay_rects_[1][1] = ImVec2(area_x1, clip_y1);
    overlay_rects_[2][0] = ImVec2(area_x0_, band_y0);
    overlay_rects_[2][1] = ImVec2(area_x1, std::max(band_y0, by1));
    overlay_rects_[3][0] = ImVec2(area_x0_, band_y0);
    overlay_rects_[3][1] = ImVec2(area_x1, clip_y1);
    dl->PushClipRect(overlay_rects_[1][0], overlay_rects_[1][1], true);
    overlay_clip_ = 1;
    const float ov_y0 = band_tracks_ ? band_y0 : clip_y0;  // top of what overlays may cover
    draw_flows(dl, content_top_screen_);
    draw_related(dl, content_top_screen_);  // after draw_flows: it resets the per-frame chain build budget
    draw_fiber_links(dl, content_top_screen_, ov_y0, clip_y1);
    draw_selection(dl, content_top_screen_, ov_y0, clip_y1);
    draw_flow_labels(dl);  // over the selection mark
    set_overlay_clip(dl, 1);
    cursor_line(clip_y0, clip_y1);
    dl->PopClipRect();
    // The sticky process header (over the overlays, like the band) and a thin shadow below it.
    if (sticky) {
        mouse_y_ = band_mouse_y >= clip_y0 && band_mouse_y < rows_y0 ? band_mouse_y : -1e9f;
        ImGui::PushClipRect(ImVec2(wpos.x, clip_y0), ImVec2(wpos.x + size.x, rows_y0), true);
        ImGui::PushID("sticky");  // (its label button and menu apart from the scrolled header's)
        draw_row(*sticky, sticky_y, clip_y0, rows_y0);
        ImGui::PopID();
        dl->PushClipRect(ImVec2(area_x0_, clip_y0), ImVec2(area_x1, rows_y0), true);
        time_marks(clip_y0, rows_y0);
        cursor_line(clip_y0, rows_y0);
        dl->PopClipRect();
        ImGui::PopClipRect();
        const ImU32 dark = IM_COL32(0, 0, 0, 90), clear = IM_COL32(0, 0, 0, 0);
        dl->PushClipRect(ImVec2(wpos.x, rows_y0), ImVec2(wpos.x + size.x, clip_y1), true);
        dl->AddRectFilledMultiColor(ImVec2(wpos.x, rows_y0), ImVec2(wpos.x + size.x, rows_y0 + 5), dark, dark, clear,
                                    clear);
        dl->PopClipRect();
        mouse_y_ = band_mouse_y < clip_y0 ? -1e9f : band_mouse_y;
    }
    if (pin_h_ > 0) {
        dl->PushClipRect(ImVec2(area_x0_, band_y0), ImVec2(area_x1, by1), true);
        cursor_line(band_y0, by1);
        dl->PopClipRect();
        // A shadow below the band's edge, over the rows passing under it.
        const ImU32 dark = IM_COL32(0, 0, 0, 120), clear = IM_COL32(0, 0, 0, 0);
        dl->AddRectFilledMultiColor(ImVec2(wpos.x, clip_y0), ImVec2(wpos.x + size.x, clip_y0 + 7), dark, dark, clear,
                                    clear);
    }

    if (rows_.empty()) {
        const char* msg = m_.streams().empty()
                              ? "No data. Open a .svkt file (File > Open, or drop it here) or connect to a producer."
                              : "Loading...";
        text_at(dl, area_x0_ + 20, clip_y0 + 20, kDimText, msg);
    }
    // (After the rows: over the label backgrounds.)
    draw_divider(dl, band_y0, clip_y1, label_split_state_);

    // (The band too: wheel zoom, dragging and range selection work over the pinned plots as over the rows.)
    handle_input(ImVec2(area_x0_, band_y0), ImVec2(area_x1, clip_y1), child_hovered);

    // (Scrolled content: the band, then the rows; at least down to the view, which the scroll anchoring may have left
    // past the end of the rows.)
    ImGui::SetCursorPos(ImVec2(0, std::max(content_h_, scroll + view_h) + pin_h_));
    ImGui::Dummy(ImVec2(1, 1));
    rows_scroll_ = ImGui::GetScrollY();  // (for the rows' scrollbar in the next frame)
    rows_scroll_max_ = ImGui::GetScrollMaxY();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    // The band's bottom edge goes on across the scrollbar column, between the band's scrollbar and the rows'.
    if (pin_h_ > 0) {
        const float ey1 = child_y0 + pin_h_, ey0 = ey1 - kBandEdge;
        const uint32_t edge_rgb = band_edge_state_ ? mix_rgb(kBandEdgeRgb, 0xffffff, 0.45f) : kBandEdgeRgb;
        wdl->AddRectFilled(ImVec2(bars_x0, ey0), ImVec2(bars_x1, ey1), IM_COL32(12, 13, 17, 255));
        wdl->AddRectFilled(ImVec2(bars_x0, ey0 + 1), ImVec2(bars_x1, ey1 - 1), col32(edge_rgb));
    }

    draw_pinned_list();

    // Zone context menu.
    if (open_ctx_) {
        ImGui::OpenPopup("##zone_ctx");
        open_ctx_ = false;
    }
    zone_menu_open_ = ImGui::BeginPopup("##zone_ctx");
    if (zone_menu_open_) {
        const Zone* z = m_.resolve(ctx_ref_);
        if (!z) {
            ImGui::TextDisabled("zone no longer available");
        } else {
            std::string name(m_.zone_name(*z));
            ImGui::TextUnformatted(name.c_str());
            ImGui::Separator();
            if (ctx_from_panel_) {
                if (ImGui::MenuItem("Show in timeline")) reveal(ctx_ref_);
                ImGui::SetItemTooltip("Bring it into view; the selection stays (also: double-click).");
            }
            if (ImGui::MenuItem("Select")) select(ctx_ref_, ctx_from_panel_);
            // Between a fiber slice and its fiber's zones (Go to fiber is also a button in the Selection panel).
            if (z->flags & zflags::FiberSlice) {
                if (ImGui::MenuItem("Go to fiber")) select_fiber_of_slice(ctx_ref_);
                ImGui::SetItemTooltip("Select the fiber's own outermost zone in this slice, on the fiber's track.");
            } else if (ctx_ref_.track < m_.tracks().size() && !m_.track(ctx_ref_.track).fiber_slices().empty()) {
                const ZoneRef sr = m_.fiber_slice_at(ctx_ref_.track, z->begin);
                if (ImGui::MenuItem("Go to thread slice", nullptr, false, sr.valid())) select(sr, true);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
                    ImGui::SetTooltip(sr.valid()
                                          ? "Select the slice in which a thread ran this fiber when the zone began."
                                          : "No slice of a thread running this fiber at the zone's begin is "
                                            "retained.");
            }
            if (ImGui::MenuItem("Zoom to zone")) zoom_to_zone(ctx_ref_, true);
            if (ImGui::MenuItem("Set range to zone")) {
                const Stream& s = m_.stream(m_.track(ctx_ref_.track).stream);
                set_range(s.to_timeline(z->begin), z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end));
            }
            ImGui::SetItemTooltip("Make its time span the selected range (measured on the time ruler).");
            if (ImGui::MenuItem("Arrange related tracks", "R")) {
                select(ctx_ref_, false);
                arrange_related();
            }
            ImGui::SetItemTooltip(
                "Select it and move the tracks of its related zones (connected by nesting and flows) to the top.");
            if (ImGui::MenuItem("Find all with this name")) find_request_ = name;
            ImGui::SetItemTooltip("Search for its name in the Find tab (all processes).");
            if (ImGui::MenuItem("Copy name")) ImGui::SetClipboardText(name.c_str());
            if (ctx_ref_.track < m_.tracks().size()) {
                const bool fiber = m_.track(ctx_ref_.track).is_fiber();
                if (ImGui::MenuItem(fiber ? "Hide its fiber group" : "Hide its thread name"))
                    set_name_hidden(fiber, filter_key(ctx_ref_.track), true);
                ImGui::SetItemTooltip(fiber ? "Hide all fibers of this group, in every process.\n%s"
                                            : "Hide every thread with this name, in every process.\n%s",
                                      "Undo: Threads and fibers (Sources panel) or 'Show all' in the toolbar.");
            }
        }
        ImGui::EndPopup();
    }
    if (!ImGui::IsPopupOpen("##zone_ctx")) draw_tooltip();
    stats_.ms = double(monotonic_ns() - t_begin) / 1e6;
}

int Timeline::label_splitter(const char* id, float x0, float y, float h) {
    // The button is no content: it must not extend the scroll range of the tracks child (it sits at the visible
    // part, so the content could never shrink below the current scroll position).
    ImGuiWindow* win = ImGui::GetCurrentWindow();
    const ImVec2 max_pos = win->DC.CursorMaxPos;
    ImGui::SetCursorScreenPos(ImVec2(area_x0_ - kLabelSplitW, y));
    ImGui::InvisibleButton(id, ImVec2(kLabelSplitW, std::max(1.0f, h)));
    win->DC.CursorMaxPos = max_pos;
    const ImGuiIO& io = ImGui::GetIO();
    const bool active = ImGui::IsItemActive(), hovered = ImGui::IsItemHovered();
    // The width follows the mouse from where the divider was grabbed (not the mouse movement: that would drift
    // once the width reaches a limit). A double-click resets it, and the button held after it does not drag.
    if (ImGui::IsItemActivated()) label_grab_ = io.MousePos.x - area_x0_;
    const bool reset_click = io.MouseClickedLastCount[ImGuiMouseButton_Left] >= 2;
    if (active && !reset_click) label_w_ = std::round(io.MousePos.x - label_grab_ - x0);
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) label_w_ = kDefaultLabelWidth;
    if (active || hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
    if (!active && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Drag to resize the track names, double-click to reset.");
    return active ? 2 : hovered ? 1 : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Ruler and overview
// ---------------------------------------------------------------------------------------------------------------
void Timeline::draw_ruler(ImDrawList* dl, const ImVec2& p0, float w, float h) {
    const float x1 = p0.x + w;
    dl->AddRectFilled(p0, ImVec2(x1, p0.y + h), IM_COL32(28, 30, 36, 255));
    dl->AddLine(ImVec2(p0.x, p0.y + h - 1), ImVec2(x1, p0.y + h - 1), IM_COL32(70, 72, 80, 255));
    if (origin_ == kTimeMax) return;
    // The memory budget's horizons: a bar along the bottom edge, light where everything was evicted, grey where only
    // data at or above a level is left (the rows below are shaded alike, with tooltips).
    for (const auto& sp : m_.streams()) {
        const Stream& s = *sp;
        if (s.evicted_low_before() == kTimeMin) continue;
        const float yb0 = p0.y + h - 5, yb1 = p0.y + h - 1;
        const float xl = std::min(x_of(s.to_timeline(s.evicted_low_before())), x1);
        const float xh = s.evicted_before() == kTimeMin ? p0.x : std::min(x_of(s.to_timeline(s.evicted_before())), x1);
        if (xl > std::max(xh, p0.x))
            dl->AddRectFilled(ImVec2(std::max(xh, p0.x), yb0), ImVec2(xl, yb1), IM_COL32(140, 140, 150, 160));
        if (xh > p0.x) dl->AddRectFilled(ImVec2(p0.x, yb0), ImVec2(xh, yb1), IM_COL32(215, 215, 225, 220));
    }
    const float fs = ImGui::GetFontSize();
    const bool wall = settings.time_axis != TimeAxis::Relative;
    // Tick values are times relative to `base`: the origin, or for the wall-clock axis the timeline time of
    // 1970-01-01 00:00 in the displayed zone, so that values are local wall-clock ns and ticks fall on clock
    // boundaries. One wall-clock offset (at the view centre) and one zone offset serve the whole view: a wall-clock
    // step or a DST change inside the view shifts the ticks on one side of it (the cursor readout is exact).
    int64_t base = origin_;
    if (wall) {
        const int64_t mid = sat_add(start_, sat_sub(view_end(), start_) / 2);
        const int64_t wall_mid = m_.timeline_wall_clock_ns(mid);
        const int64_t tz = settings.time_axis == TimeAxis::Utc ? 0 : reader::local_utc_offset_s(wall_mid);
        base = sat_sub(mid, sat_add(wall_mid, tz * 1000000000ll));
    }
    auto label_of = [&](int64_t rel, int64_t st) {
        return wall ? format_wall_tick(rel, st) : format_axis_time(rel, st);
    };
    // Pick a step whose labels fit.
    int64_t step = wall ? nice_wall_step(npp_, 80) : nice_time_step(npp_, 80);
    for (int i = 0; i < 4; ++i) {
        float lw = ImGui::CalcTextSize(label_of(sat_sub(view_end(), base), step).c_str()).x;
        // Wall clock below a second: whole seconds are labelled "14:05:31", the rest ".250".
        if (wall && step < 1000000000ll) lw = std::max(lw, ImGui::CalcTextSize("00:00:00").x);
        lw += fs * 1.5f;
        if (double(step) / npp_ >= lw) break;
        step = wall ? nice_wall_step(npp_, lw) : nice_time_step(npp_, lw);
    }
    int64_t minor = 0;
    if (wall) {
        minor = wall_minor_step(step);
    } else {
        int64_t mantissa = step;
        while (mantissa >= 10) mantissa /= 10;
        minor = mantissa == 2 ? step / 4 : step / 5;
    }
    dl->PushClipRect(p0, ImVec2(x1, p0.y + h), true);
    const int64_t rel0 = sat_sub(start_, base);
    // First tick at or before the left edge (floor division that works for negative values).
    auto floor_div = [](int64_t a, int64_t b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0))); };
    if (minor > 0 && double(minor) / npp_ >= 5) {
        int64_t k = floor_div(rel0, minor);
        for (int i = 0; i < 2000; ++i, ++k) {
            const int64_t rel = sat_mul(k, minor);
            const float x = x_of(sat_add(base, rel));
            if (x > x1 || rel == INT64_MAX) break;
            dl->AddLine(ImVec2(x, p0.y + h - 5), ImVec2(x, p0.y + h - 1), IM_COL32(110, 110, 120, 255));
        }
    }
    int64_t k = floor_div(rel0, step);
    // (Labels never overlap: at the deepest zoom-out no step that fits int64 is wide enough for them.)
    float label_end = -std::numeric_limits<float>::max();
    for (int i = 0; i < 500; ++i, ++k) {
        const int64_t rel = sat_mul(k, step);
        const float x = x_of(sat_add(base, rel));
        if (x > x1 + 200 || rel == INT64_MAX) break;  // (saturated: no further ticks exist)
        dl->AddLine(ImVec2(x, p0.y + h * 0.35f), ImVec2(x, p0.y + h - 1), IM_COL32(170, 170, 180, 255));
        if (x < p0.x || x < label_end) continue;  // left of the area it would only be partially visible
        const std::string label = label_of(rel, step);
        text_at(dl, x + 4, p0.y + 2, kTextCol, label);
        label_end = x + 4 + ImGui::CalcTextSize(label.c_str()).x + fs * 0.5f;
    }
    if (wall) {
        // Context for the tick labels: the date (and below a second the time of day) at the left edge, and the zone.
        const std::string ctx =
            format_wall_clock(rel0, 0, 0,
                              step < 1000000000ll ? reader::kWallDate | reader::kWallTime : reader::kWallDate) +
            (settings.time_axis == TimeAxis::Utc ? " UTC" : " local time");
        const float cw = ImGui::CalcTextSize(ctx.c_str()).x;
        dl->AddRectFilled(ImVec2(p0.x + 1, p0.y + h - fs - 3), ImVec2(p0.x + cw + 7, p0.y + h - 1),
                          IM_COL32(28, 30, 36, 235), 3);
        text_at(dl, p0.x + 4, p0.y + h - fs - 2, kDimText, ctx);
    }
    if (range_valid_) {
        const float xa = x_of(range_t0_), xb = x_of(range_t1_);
        dl->AddRectFilled(ImVec2(xa, p0.y), ImVec2(std::max(xb, xa + 1), p0.y + h), IM_COL32(80, 150, 255, 70));
        const std::string d = format_duration_precise(sat_sub(range_t1_, range_t0_));
        const float tw = ImGui::CalcTextSize(d.c_str()).x;
        // (Wider than the area: from its left edge, the end cut off. std::clamp needs lo <= hi.)
        const float lo = p0.x + 2;
        const float tx = std::clamp((xa + xb - tw) * 0.5f, lo, std::max(lo, x1 - tw - 2));
        dl->AddRectFilled(ImVec2(tx - 3, p0.y + h - fs - 3), ImVec2(tx + tw + 3, p0.y + h - 1),
                          IM_COL32(40, 70, 130, 230), 3);
        text_at(dl, tx, p0.y + h - fs - 2, IM_COL32(255, 255, 255, 255), d);
    }
    // Cursor time readout.
    const ImVec2 mp = ImGui::GetIO().MousePos;
    const bool over_ruler = mp.x >= p0.x && mp.x < x1 && mp.y >= p0.y && mp.y < p0.y + h &&
                            ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
    if (mp.x >= p0.x && mp.x < x1 && mp.y >= p0.y && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
        const int64_t tc = t_of(mp.x);
        const int64_t res = std::max<int64_t>(1, int64_t(npp_));
        uint32_t clock_stream = UINT32_MAX;
        const int64_t wall_ns = m_.timeline_wall_clock_ns(tc, &clock_stream);
        const std::string rel = format_axis_time(sat_sub(tc, origin_), res);
        const std::string t =
            wall ? format_wall(wall_ns, std::max(3, reader::time_decimals_for_step(res)), reader::kWallTime) : rel;
        const float tw = ImGui::CalcTextSize(t.c_str()).x;
        const float tx = std::clamp(mp.x - tw * 0.5f, p0.x, std::max(p0.x, x1 - tw));  // (as the range's)
        dl->AddRectFilled(ImVec2(tx - 3, p0.y + h - fs - 3), ImVec2(tx + tw + 3, p0.y + h - 1),
                          IM_COL32(60, 60, 70, 240), 3);
        text_at(dl, tx, p0.y + h - fs - 2, IM_COL32(255, 255, 255, 255), t);
        if (over_ruler && !ImGui::IsPopupOpen("##ruler_ctx")) {
            // Whose clock: matters only when several producers (possibly on other machines) are loaded.
            std::string whose;
            if (clock_stream == UINT32_MAX) whose = "\n(this viewer's clock: no clock samples loaded)";
            else if (m_.streams().size() > 1) whose = "\n(clock of " + m_.stream(clock_stream).display_name() + ")";
            const int digits = std::max(3, reader::time_decimals_for_step(res));
            ImGui::SetTooltip(
                "t = %s from the origin (first event on the timeline)\nwall clock (approx.)\n  %s\n  %s%s"
                "\nright-click: time axis in seconds or wall clock",
                rel.c_str(), format_wall_clock(wall_ns, reader::local_utc_offset_s(wall_ns), digits).c_str(),
                format_wall_clock(wall_ns, 0, digits).c_str(), whose.c_str());
        }
    }
    dl->PopClipRect();
    if (over_ruler && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("##ruler_ctx");
    if (ImGui::BeginPopup("##ruler_ctx")) {
        ImGui::TextDisabled("Time axis");
        if (ImGui::MenuItem("Seconds from origin", nullptr, settings.time_axis == TimeAxis::Relative))
            settings.time_axis = TimeAxis::Relative;
        if (ImGui::MenuItem("Wall clock, local time", nullptr, settings.time_axis == TimeAxis::LocalTime))
            settings.time_axis = TimeAxis::LocalTime;
        if (ImGui::MenuItem("Wall clock, UTC", nullptr, settings.time_axis == TimeAxis::Utc))
            settings.time_axis = TimeAxis::Utc;
        ImGui::EndPopup();
    }
}

void Timeline::draw_overview(ImDrawList* dl, const ImVec2& p0, float w, float h) {
    const float x1 = p0.x + w;
    dl->AddRectFilled(p0, ImVec2(x1, p0.y + h), IM_COL32(20, 21, 26, 255));
    int64_t f = m_.timeline_first(), l = m_.timeline_last();
    if (f > l) return;
    if (m_.any_live()) l = std::max(l, m_.timeline_now());
    f = std::min(f, start_);
    l = std::max(l, view_end());
    const double span = std::max(1.0, span_ns(f, l));
    auto ox = [&](int64_t t) { return p0.x + float(span_ns(f, t) / span * double(w)); };
    // Per-process extents.
    const size_t n = std::max<size_t>(1, m_.streams().size());
    const float lh = std::max(1.0f, (h - 2) / float(n));
    for (size_t i = 0; i < m_.streams().size(); ++i) {
        const Stream& s = m_.stream(static_cast<uint32_t>(i));
        if (s.first_ns() > s.last_ns()) continue;
        const float y = p0.y + 1 + lh * float(i);
        dl->AddRectFilled(ImVec2(ox(s.to_timeline(s.first_ns())), y),
                          ImVec2(ox(s.to_timeline(s.last_ns())) + 1, y + std::max(1.0f, lh - 1)),
                          col32(stream_color(static_cast<uint32_t>(i)), 150));
    }
    // Warnings and errors over the whole data extent (severity_columns, one column per 2 px), rebuilt when the data,
    // the alignment or the width changed, at a bounded rate (also while the window is resized: the columns drawn
    // stretch over the width meanwhile).
    {
        const int64_t d0 = m_.timeline_first(), d1 = m_.timeline_last();
        const uint32_t cols = uint32_t(std::max(1.0f, std::floor(w / 2)));
        uint64_t offsets = 1469598103934665603ull;
        for (const auto& sp : m_.streams()) offsets = (offsets ^ uint64_t(sp->display_offset())) * 1099511628211ull;
        const uint64_t now = monotonic_ns();
        const bool changed = m_.data_generation() != ov_gen_ || d0 != ov_t0_ || d1 != ov_t1_ ||
                             offsets != ov_offsets_ || cols != ov_sev_.size();
        if (ov_sev_.empty() || (changed && now - ov_ns_ >= std::max<uint64_t>(250000000ull, ov_cost_ns_ * 20))) {
            const bool any = problem_counts().total() > 0;
            ov_sev_ = any ? severity_columns(m_, d0, d1, cols) : std::vector<proto::Severity>(cols);
            ov_gen_ = m_.data_generation();
            ov_t0_ = d0;
            ov_t1_ = d1;
            ov_offsets_ = offsets;
            ov_ns_ = monotonic_ns();
            ov_cost_ns_ = ov_ns_ - now;
        }
        const double cw = (span_ns(ov_t0_, ov_t1_) + 1.0) / double(std::max<size_t>(1, ov_sev_.size()));
        // Errors over the full height, warnings over the lower half (many warnings must not hide the errors).
        for (size_t c = 0; c < ov_sev_.size(); ++c) {
            if (!is_problem(ov_sev_[c])) continue;
            const float xa = ox(add_ns(ov_t0_, double(c) * cw));
            const float xb = std::max(xa + 2, ox(add_ns(ov_t0_, double(c + 1) * cw)));
            const bool error = ov_sev_[c] == proto::Severity::Error;
            dl->AddRectFilled(ImVec2(xa, error ? p0.y : p0.y + std::round(h * 0.5f)), ImVec2(xb, p0.y + h),
                              col32(severity_rgb(ov_sev_[c]), 235));
        }
    }
    const float va = ox(start_), vb = ox(view_end());
    dl->AddRectFilled(ImVec2(va, p0.y), ImVec2(std::max(vb, va + 2), p0.y + h), IM_COL32(255, 255, 255, 40));
    dl->AddRect(ImVec2(va, p0.y), ImVec2(std::max(vb, va + 2), p0.y + h), IM_COL32(255, 255, 255, 160));
    // Click / drag to move the view.
    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton("##overview", ImVec2(w, h));
    if (ImGui::IsItemActive()) {
        const int64_t t = add_ns(f, double(ImGui::GetIO().MousePos.x - p0.x) / double(w) * span);
        const int64_t half = sat_sub(view_end(), start_) / 2;
        start_ = sat_sub(t, half);
        user_navigated_ = true;
        follow_live = false;
        animating_ = false;
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(ov_sev_.empty() || problem_counts().total() == 0
                              ? "Overview: click or drag to move the view"
                              : "Overview: click or drag to move the view.\n"
                                "Marks: where the trace has errors (red) and warnings (orange).\n"
                                "E / Shift+E: next / previous problem.");
}

// ---------------------------------------------------------------------------------------------------------------
// Row labels (left column)
// ---------------------------------------------------------------------------------------------------------------
proto::Severity Timeline::chip_under_mouse(const ChipBounds& c) {
    for (int k = 1; k >= 0; --k)
        if (c.b[k].x > c.a[k].x && ImGui::IsMouseHoveringRect(c.a[k], c.b[k]))
            return k == 1 ? proto::Severity::Error : proto::Severity::Warning;
    return proto::Severity::Info;
}

void Timeline::problem_list_tooltip_body(uint32_t stream, uint32_t track, proto::Severity sev, uint64_t count) const {
    constexpr size_t kShown = 8;
    const bool err = sev == proto::Severity::Error;
    ImGui::TextColored(severity_col4(sev), "%s %s%s", format_count(count).c_str(), err ? "error" : "warning",
                       count == 1 ? "" : "s");
    ImGui::SameLine();
    ImGui::TextDisabled("%s", track != kNone    ? "on this track"
                              : stream != kNone ? "in this process"
                                                : "in all processes");
    ImGui::Separator();
    const std::vector<SeverityItem> items = problem_list(stream, track, sev, kShown);
    for (const SeverityItem& it : items) {
        ImGui::TextDisabled("%s", time_label(it.stream, it.t_timeline).c_str());
        ImGui::SameLine();
        if (track == kNone) {  // (which thread: the process's or the trace's items come from several)
            std::string where = stream == kNone ? m_.stream(it.stream).display_name() + " / " + track_label(it.track)
                                                : track_label(it.track);
            if (const size_t cut = utf8_prefix_bytes(where, 40); cut < where.size())
                where = where.substr(0, cut) + "...";
            ImGui::TextDisabled("%s", where.c_str());
            ImGui::SameLine();
        }
        ImGui::TextDisabled("%s", item_kind_name(it.kind));
        ImGui::SameLine();
        ImGui::TextColored(severity_col4(sev), "%s", problem_item_text(it).c_str());
    }
    if (count > items.size()) ImGui::TextDisabled("... and %s more", format_count(count - items.size()).c_str());
    ImGui::TextDisabled(
        "E / Shift+E go to the next / previous one; Find (Ctrl+F) with '%s' lists the zones among "
        "them",
        err ? "errors only" : "warnings + errors");
}

float Timeline::draw_problem_chips(ImDrawList* dl, float x_right, float y, const ProblemCounts& c,
                                   ChipBounds* bounds) const {
    if (bounds) *bounds = ChipBounds{};
    if (c.total() == 0) return 0;
    const float fs = ImGui::GetFontSize();
    ImFont* font = ImGui::GetFont();
    const float ts = std::round(fs * 0.78f), h = std::round(fs * 0.92f), gap = std::round(fs * 0.25f);
    const float cy = y + fs * 0.5f;
    float x = x_right;
    // Right to left: warnings, then errors (read as "errors, warnings").
    const std::pair<uint64_t, proto::Severity> parts[] = {{c.warnings, proto::Severity::Warning},
                                                          {c.errors, proto::Severity::Error}};
    for (const auto& [n, sev] : parts) {
        if (!n) continue;
        const std::string txt = format_count(n);
        const ImVec2 tsz = font->CalcTextSizeA(ts, FLT_MAX, 0.0f, txt.c_str());
        const float cw = std::round(tsz.x + fs * 0.55f);
        if (dl) {
            const ImVec2 a(std::round(x - cw), std::round(cy - h * 0.5f));
            if (bounds) {
                const int k = sev == proto::Severity::Error ? 1 : 0;
                bounds->a[k] = ImVec2(a.x - gap * 0.5f, a.y - 1);  // (half the gap each side: no dead spot)
                bounds->b[k] = ImVec2(std::round(x) + gap * 0.5f, a.y + h + 1);
            }
            dl->AddRectFilled(a, ImVec2(std::round(x), a.y + h), col32(severity_rgb(sev)), h * 0.3f);
            dl->AddText(font, ts, ImVec2(std::round(a.x + (cw - tsz.x) * 0.5f), std::round(cy - tsz.y * 0.5f)),
                        IM_COL32(28, 18, 14, 255), txt.c_str());
        }
        x -= cw + gap;
    }
    return x_right - x - gap;
}

void Timeline::draw_row_label(ImDrawList* dl, const Row& r, float x0, float y, float w) {
    const float fs = ImGui::GetFontSize();
    const Stream& s = m_.stream(r.stream);
    GroupState& g = groups_[r.stream];
    // Left click on a label toggles its collapse state; returns true on that click.
    auto button = [&](const char* kind, uint32_t id, float h) {
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        ImGui::PushID(kind);
        ImGui::PushID(static_cast<int>(id));
        const bool clicked = ImGui::InvisibleButton("##lbl", ImVec2(w, std::max(1.0f, h)));
        ImGui::PopID();
        ImGui::PopID();
        return clicked;
    };
    // Mouse over the label of a row without a button (not while it is on the column's splitter; within ImGui's clip
    // rect: not where the row passes under the pinned band).
    auto row_hovered = [&] {
        return label_split_state_ == 0 && ImGui::IsWindowHovered() &&
               ImGui::IsMouseHoveringRect(ImVec2(x0, y), ImVec2(x0 + w, y + r.h));
    };
    // The label of the row holding the linked fiber (linked_fiber): a tint in its slice's colour and a bar on the
    // highlight wave, under the text.
    const auto link = link_fiber_ != kNone ? g.fiber_life.find(link_fiber_) : g.fiber_life.end();
    const bool linked = link != g.fiber_life.end();
    auto link_mark = [&] {
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + w, y + r.h), col32(link_rgb_, 55));
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + 3, y + r.h), col32(pulse_rgb(link_rgb_, glow_)));
        animated_ = true;
    };
    // The label go_to_name went to: a tint and a bar fading out, under the text.
    auto goto_mark = [&] {
        const uint64_t now = monotonic_ns();
        if (goto_flash_until_ns_ <= now || r.type != goto_flash_.type || r.stream != goto_flash_.stream) return;
        if ((r.type == RowType::TrackHeader || r.type == RowType::FiberGroup) && r.track != goto_flash_.id) return;
        const float f = float(double(goto_flash_until_ns_ - now) / double(kRevealFlashNs));  // 1 -> 0
        const int a = int(255.0f * std::min(1.0f, f * 2.0f));
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + w, y + r.h), IM_COL32(255, 255, 255, a * 70 / 255));
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + 4, y + r.h), IM_COL32(255, 255, 255, a));
    };
    if (r.type != RowType::ProcHeader) goto_mark();  // (the process header: over its background)
    const float ty = r.type == RowType::ProcHeader ? y + 3 : y + (r.h - fs) * 0.5f;
    switch (r.type) {
        case RowType::ArrangeHeader: {
            dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + w, y + r.h), IM_COL32(70, 60, 110, 255));
            const char* clear = "clear";
            const char* focus = arrange_focus_ ? "show all" : "only these";
            const float cw = ImGui::CalcTextSize(clear).x + 10, fw = ImGui::CalcTextSize(focus).x + 10;
            std::string label = "by flow: ";
            std::string_view from_name;  // for the tooltip: the label is cut off when it does not fit
            if (const Zone* z = m_.resolve(arranged_from_)) {
                from_name = m_.zone_name(*z);
                from_name = from_name.substr(0, utf8_prefix_bytes(from_name, 200));
                label += fit_text(from_name, w);
            }
            // Exact ellipsis left of the buttons (fit_text only bounds the length, the text can still overrun).
            const float tx1 = x0 + w - cw - fw - 14;
            if (tx1 > x0 + 6) {
                ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(225, 215, 255, 255));
                ImGui::RenderTextEllipsis(dl, ImVec2(x0 + 6, ty), ImVec2(tx1, y + r.h), tx1, tx1, label.data(),
                                          label.data() + label.size(), nullptr);
                ImGui::PopStyleColor();
            }
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5, std::max(0.0f, (r.h - fs) * 0.5f - 1)));
            ImGui::SetCursorScreenPos(ImVec2(x0 + w - cw - fw - 8, y));
            if (arrange_focus_) ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(120, 95, 190, 255));
            const bool focus_clicked = ImGui::SmallButton(arrange_focus_ ? "show all##afocus" : "only these##afocus");
            if (arrange_focus_) ImGui::PopStyleColor();
            const bool focus_hovered = ImGui::IsItemHovered();
            ImGui::SetCursorScreenPos(ImVec2(x0 + w - cw - 4, y));
            const bool clear_clicked = ImGui::SmallButton("clear##arrange");
            const bool clear_hovered = ImGui::IsItemHovered();
            ImGui::PopStyleVar();
            if (focus_hovered)
                ImGui::SetTooltip(arrange_focus_ ? "Show the processes again below the arranged tracks (O)"
                                                 : "Show only the arranged tracks, nothing else (O). Stays on for "
                                                   "later arrangements.");
            if (clear_hovered) ImGui::SetTooltip("Put the tracks back into their processes (Shift+R)");
            if (focus_clicked) set_arrange_focus(!arrange_focus_);
            if (clear_clicked) clear_arrangement();
            const ImVec2 mp = ImGui::GetIO().MousePos;
            if (!focus_hovered && !clear_hovered && label_split_state_ == 0 && ImGui::IsWindowHovered() && mp.x >= x0 &&
                mp.x < x0 + w - cw - fw - 8 && mp.y >= y && mp.y < y + r.h)
                ImGui::SetTooltip(
                    "%.*s%s"
                    "Tracks holding zones related to the arranged zone (%zu), ordered by their first related zone:\n"
                    "tracks the flow passes before it sit above its track, later ones below.\n"
                    "Arrange again for another selection (R or the Selection panel).",
                    int(from_name.size()), from_name.data(), from_name.empty() ? "" : "\n", arranged_.size());
            break;
        }
        case RowType::ProcHeader: {
            const uint32_t pc = stream_color(r.stream);
            dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + w, y + r.h), col32(scale_rgb(pc, 0.35f), 255));
            dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + 4, y + r.h), col32(pc));
            goto_mark();
            draw_arrow_icon(dl, x0 + 8, ty + fs * 0.5f, fs * 0.6f, !g.collapsed, kTextCol);
            {
                // Second line: host and size.
                std::string sub =
                    s.info.host_name.empty() ? std::string() : std::string(fit_text(s.info.host_name, w)) + "  ";
                sub += format_count(s.zone_count()) + " zones";
                if (g.idle_tracks)
                    sub += ", " + format_count(g.idle_tracks) +
                           (g.idle_tracks == 1 ? " idle track hidden" : " idle tracks hidden");
                text_at(dl, x0 + 10 + fs * 0.8f, ty + fs + 1, kDimText, sub);
            }
            char pid[32];
            std::snprintf(pid, sizeof(pid), "  %u", s.info.pid);
            const std::string_view name = fit_text(s.info.process_name.empty() ? std::string_view("<unknown process>")
                                                                               : std::string_view(s.info.process_name),
                                                   w);
            text_at(dl, x0 + 10 + fs * 0.8f, ty, IM_COL32(255, 255, 255, 255), name);
            const float nw = ImGui::CalcTextSize(name.data(), name.data() + name.size()).x;
            text_at(dl, x0 + 10 + fs * 0.8f + nw, ty, kDimText, pid);
            // Warnings and errors of the process (on a plate where the name runs under them).
            const ProblemCounts probs = problem_counts(r.stream);
            ChipBounds chips;
            if (const float chips_w = draw_problem_chips(nullptr, 0, 0, probs); chips_w > 0) {
                if (x0 + 10 + fs * 0.8f + nw + ImGui::CalcTextSize(pid).x + 6 > x0 + w - 6 - chips_w)
                    dl->AddRectFilled(ImVec2(x0 + w - 10 - chips_w, ty - 1), ImVec2(x0 + w - 2, ty + fs + 1),
                                      col32(scale_rgb(pc, 0.35f), 255), 3.0f);
                draw_problem_chips(dl, x0 + w - 6, ty, probs, &chips);
            }
            if (button("proc", r.stream, r.h)) g.collapsed = !g.collapsed;
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PushID(static_cast<int>(r.stream));
            if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("##proc_ctx");
            if (hovered && !ImGui::IsPopupOpen("##proc_ctx")) {
                hover_ = Hover{};
                // Over a warning / error chip: the process's warnings / errors instead of the process tooltip.
                if (const proto::Severity chip = chip_under_mouse(chips); is_problem(chip)) {
                    ImGui::BeginTooltip();
                    problem_list_tooltip_body(r.stream, kNone, chip,
                                              chip == proto::Severity::Error ? probs.errors : probs.warnings);
                    ImGui::EndTooltip();
                } else {
                    hover_.kind = Hover::Kind::ProcessHeader;
                    hover_.stream = r.stream;
                }
            }
            if (ImGui::BeginPopup("##proc_ctx")) {
                ImGui::TextUnformatted(s.display_name().c_str());
                ImGui::Separator();
                if (ImGui::MenuItem(g.collapsed ? "Expand" : "Collapse")) g.collapsed = !g.collapsed;
                if (ImGui::MenuItem("Collapse all threads")) {
                    for (uint32_t ti : s.tracks()) track_collapsed_[ti] = 1;
                    layout_dirty_ = true;
                }
                if (ImGui::MenuItem("Expand all threads")) {
                    for (uint32_t ti : s.tracks()) track_collapsed_[ti] = 0;
                    layout_dirty_ = true;
                }
                if (!g.thread_groups.empty()) {
                    if (ImGui::MenuItem("Collapse all thread groups")) set_thread_groups_open(r.stream, false);
                    ImGui::SetItemTooltip("Threads of one name (a thread pool) are grouped under a header.");
                    if (ImGui::MenuItem("Expand all thread groups")) set_thread_groups_open(r.stream, true);
                }
                if (ImGui::MenuItem("Move up")) move_stream(r.stream, -1);
                if (ImGui::MenuItem("Move down")) move_stream(r.stream, +1);
                if (ImGui::MenuItem("Hide")) g.visible = false;
                ImGui::SetItemTooltip(
                    "Hide this process. Bring it back with its checkbox in the Sources panel\n"
                    "or in View > Processes.");
                ImGui::Separator();
                double off_us = double(s.user_offset_ns) / 1e3;
                ImGui::SetNextItemWidth(fs * 10);
                if (ImGui::DragScalar("time offset (us)", ImGuiDataType_Double, &off_us,
                                      float(std::max(0.001, npp_ / 1e3))))
                    m_.set_user_offset(r.stream, static_cast<int64_t>(std::llround(off_us * 1e3)));
                ImGui::SetItemTooltip(
                    "Shift this process in time to line it up with the others.\n"
                    "Drag, or double-click to type a value.");
                if (ImGui::MenuItem("Reset time offset")) m_.set_user_offset(r.stream, 0);
                ImGui::TextDisabled("Tip: Ctrl+drag the process header bar to shift it in time");
                ImGui::EndPopup();
            }
            ImGui::PopID();
            break;
        }
        case RowType::FrameSet: {
            const FrameSet& fsx = s.frame_sets()[r.track];
            std::string label = "frames: ";
            label += fit_text(m_.str(fsx.name), w);
            text_at(dl, x0 + fs * 1.4f, ty, IM_COL32(200, 180, 120, 255), label);
            if (row_hovered()) {
                const std::string_view n = m_.str(fsx.name);
                ImGui::SetTooltip(
                    "Frames '%.*s': consecutive intervals the program marks (e.g. one per image processed).\n"
                    "Hover a frame for its number and duration; double-click it to zoom to it.",
                    int(n.size()), n.data());
            }
            break;
        }
        case RowType::ThreadGroup: {
            if (r.track >= g.thread_groups.size()) break;
            const GroupState::ThreadGroup& tg = g.thread_groups[r.track];
            const std::string name = tg.name;  // (the menu's actions must not invalidate what is shown)
            const bool was_open = tg.open;
            const size_t n = tg.members.size();
            ProblemCounts pc;
            for (uint32_t mi : tg.members) {
                pc.warnings += m_.track(mi).warning_count();
                pc.errors += m_.track(mi).error_count();
            }
            draw_arrow_icon(dl, x0 + fs * 0.7f, y + r.h * 0.5f, fs * 0.55f, was_open, kDimText);
            const float name_x = fs * 1.5f + track_icon_advance();
            draw_track_icon(dl, x0 + fs * 1.5f, ty, TrackIcon::Thread, kDimText);
            char cnt[32];
            std::snprintf(cnt, sizeof(cnt), "x%zu", n);
            const float cw = ImGui::CalcTextSize(cnt).x;
            const float chips_w = draw_problem_chips(nullptr, 0, 0, pc);
            const float used = chips_w > 0 ? chips_w + 6 : 0;
            const std::string_view shown_name = fit_text(name, w);
            text_at(dl, x0 + name_x, ty, kTextCol, shown_name);
            const float nw = ImGui::CalcTextSize(shown_name.data(), shown_name.data() + shown_name.size()).x;
            const float room = w - 6 - name_x - nw - 6;  // right of the name
            if (chips_w > 0) {
                if (chips_w > room)
                    dl->AddRectFilled(ImVec2(x0 + w - 10 - chips_w, y + 1), ImVec2(x0 + w - 2, y + r.h - 1),
                                      IM_COL32(32, 33, 40, 235), 3.0f);
                draw_problem_chips(dl, x0 + w - 6, ty, pc);
            }
            if (used + cw + 6 < room) text_at(dl, x0 + w - 6 - used - cw, ty, kDimText, cnt);
            ImGui::PushID(static_cast<int>(r.stream));
            const bool clicked = button("tgr", r.track, r.h);
            ImGui::PopID();
            if (clicked) set_thread_group_open(r.stream, name, !was_open);
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PushID("tgr_ctx");
            ImGui::PushID(static_cast<int>(r.stream));
            ImGui::PushID(static_cast<int>(r.track));
            if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("##tgr_ctx");
            const bool ctx_open = ImGui::BeginPopup("##tgr_ctx");
            if (ctx_open) {
                const std::string key = track_label(tg.members.front());  // (the name as pins and the filter take it)
                const std::vector<uint32_t> members = tg.members;
                const std::string_view title = fit_text(name, fs * 40);
                ImGui::TextUnformatted(title.data(), title.data() + title.size());
                ImGui::TextDisabled("%zu threads of this name", n);
                ImGui::Separator();
                if (ImGui::MenuItem(was_open ? "Collapse group" : "Expand group"))
                    set_thread_group_open(r.stream, name, !was_open);
                if (g.thread_groups.size() > 1) {
                    if (ImGui::MenuItem("Collapse all thread groups")) set_thread_groups_open(r.stream, false);
                    if (ImGui::MenuItem("Expand all thread groups")) set_thread_groups_open(r.stream, true);
                    ImGui::SetItemTooltip("In this process.");
                }
                if (ImGui::MenuItem("Collapse each thread")) {
                    for (uint32_t mi : members) track_collapsed_[mi] = 1;
                    layout_dirty_ = true;
                }
                ImGui::SetItemTooltip("Each thread on one row: its outermost zones only.");
                if (ImGui::MenuItem("Expand each thread")) {
                    for (uint32_t mi : members) track_collapsed_[mi] = 0;
                    layout_dirty_ = true;
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Pin to top: all threads of this name")) set_thread_name_pinned(key, true);
                ImGui::SetItemTooltip(kPinAllTip);
                ImGui::Separator();
                if (ImGui::MenuItem("Hide threads with this name")) set_name_hidden(false, key, true);
                ImGui::SetItemTooltip("Applies to every process. Undo: the Threads and fibers list or 'Show all'.");
                ImGui::TextDisabled("Threads and fibers panel (left) lists and filters all names");
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::PopID();
            ImGui::PopID();
            if (hovered && !ctx_open) {
                ImGui::BeginTooltip();
                ImGui::Text("%.*s", int(utf8_prefix_bytes(name, 400)), name.c_str());
                ImGui::Text("thread group: %zu threads of this name in this process", n);
                const size_t idle_n = n - std::min<size_t>(n, tg.shown);
                if (idle_n)
                    ImGui::TextDisabled("%zu of them %s (nothing in view, or hidden)", idle_n,
                                        idle_n == 1 ? "is not shown" : "are not shown");
                if (pc.total() > 0)
                    ImGui::TextColored(severity_col4(pc.errors ? proto::Severity::Error : proto::Severity::Warning),
                                       "%s", problem_counts_text(pc.warnings, pc.errors).c_str());
                ImGui::TextDisabled("The strip shows how many of them are busy (a zone at depth 0).");
                ImGui::TextDisabled("click to %s, right-click for more", was_open ? "collapse" : "expand");
                ImGui::EndTooltip();
            }
            break;
        }
        case RowType::TrackHeader: {
            if (r.lane == kGroupLane) {  // a thread of a thread group: indented under its header
                const float ind = std::round(fs * 0.9f);
                x0 += ind;
                w -= ind;
            }
            const Track& t = m_.track(r.track);
            const bool open = !track_collapsed_[r.track];
            std::string name = track_label(r.track);
            if (r.track == link_fiber_) link_mark();  // a fiber in the arranged section
            const bool in_band = r.lane == kBandLane;
            // Arranged section and pinned band: process color, process name when there are several.
            if (r.lane == 1 || in_band) {
                if (r.lane == 1 && r.track == arranged_from_.track)
                    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + w, y + r.h), IM_COL32(110, 95, 170, 90));
                dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + 3, y + r.h), col32(stream_color(r.stream)));
                if (m_.streams().size() > 1)
                    name = (s.info.process_name.empty() ? s.display_name() : s.info.process_name) + ": " + name;
            }
            draw_arrow_icon(dl, x0 + fs * 0.7f, y + r.h * 0.5f, fs * 0.55f, open, kDimText);
            // What the track is: thread, fiber (in the arranged section) or custom.
            const float name_x = fs * 1.5f + track_icon_advance();
            draw_track_icon(dl, x0 + fs * 1.5f, ty, track_icon_of(t),
                            t.is_async()   ? kAsyncNameCol
                            : t.is_fiber() ? kFiberCol
                                           : kDimText);
            text_at(dl, x0 + name_x, ty, kTextCol, name);
            const std::string_view drawn = one_line(name);  // (what text_at drew)
            float nw = ImGui::CalcTextSize(drawn.data(), drawn.data() + drawn.size()).x;
            // In a thread group (all of one name): the OS thread id tells them apart.
            if (r.lane == kGroupLane && t.os_thread_id != 0) {
                char tid[32];
                std::snprintf(tid, sizeof(tid), "  %" PRIu64, t.os_thread_id);
                text_at(dl, x0 + name_x + nw, ty, kDimText, tid);
                nw += ImGui::CalcTextSize(tid).x;
            }
            std::string cnt = format_count(t.zone_count());
            if (open && settings.max_depth_shown > 0 && t.lanes().size() > settings.max_depth_shown)
                cnt = "+" + std::to_string(t.lanes().size() - settings.max_depth_shown + t.overflow_lanes().size()) +
                      " rows  " + cnt;
            const float cw = ImGui::CalcTextSize(cnt.c_str()).x;
            // Warnings and errors of the track: chips at the right end (over the end of a long name, on a plate),
            // the zone count left of them when there is room.
            const ProblemCounts pc{t.warning_count(), t.error_count()};
            ChipBounds chips;
            const float chips_w = draw_problem_chips(nullptr, 0, 0, pc);
            const float room = w - 6 - name_x - nw - 6;  // right of the name
            if (chips_w > 0) {
                if (chips_w > room)
                    dl->AddRectFilled(ImVec2(x0 + w - 10 - chips_w, y + 1), ImVec2(x0 + w - 2, y + r.h - 1),
                                      IM_COL32(32, 33, 40, 235), 3.0f);
                draw_problem_chips(dl, x0 + w - 6, ty, pc, &chips);
            }
            const float used = chips_w > 0 ? chips_w + 6 : 0;
            if (used + cw + 6 < room) text_at(dl, x0 + w - 6 - used - cw, ty, kDimText, cnt);
            if (button("trk", r.track, r.h)) {
                track_collapsed_[r.track] = open ? 1 : 0;
                layout_dirty_ = true;
            }
            const bool hovered = ImGui::IsItemHovered();
            band_drag_drop(r);
            ImGui::PushID("trk_ctx");
            ImGui::PushID(static_cast<int>(r.track));
            if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("##trk_ctx");
            const bool ctx_open = ImGui::BeginPopup("##trk_ctx");
            if (ctx_open) {
                const std::string key = filter_key(r.track);
                const std::string_view title = fit_text(key, fs * 40);
                ImGui::TextUnformatted(title.data(), title.data() + title.size());
                ImGui::Separator();
                if (ImGui::MenuItem(open ? "Collapse" : "Expand")) {
                    track_collapsed_[r.track] = open ? 1 : 0;
                    layout_dirty_ = true;
                }
                // Pinning: a thread on its own or by its name; a fiber or async track (in the arranged section) by
                // its group.
                ImGui::Separator();
                if (t.is_fiber()) {
                    if (fibers_pinned_in(r.stream, key)) {
                        ImGui::TextDisabled(t.is_async() ? "its async group is pinned to the top"
                                                         : "its fiber group is pinned to the top");
                    } else {
                        if (ImGui::MenuItem(t.is_async() ? "Pin its async group to top: this process"
                                                         : "Pin its fiber group to top: this process"))
                            set_fibers_pinned_in(r.stream, key, true);
                        ImGui::SetItemTooltip(kPinTip);
                        if (ImGui::MenuItem(t.is_async() ? "Pin its async group to top: all processes"
                                                         : "Pin its fiber group to top: all processes"))
                            set_fibers_pinned(key, true);
                        ImGui::SetItemTooltip(kPinAllTip);
                    }
                } else if (!in_band) {
                    if (ImGui::MenuItem("Pin to top: this thread")) set_thread_pinned(r.track, true);
                    ImGui::SetItemTooltip(kPinTip);
                    if (ImGui::MenuItem("Pin to top: all threads of this name")) set_thread_name_pinned(key, true);
                    ImGui::SetItemTooltip(kPinAllTip);
                } else if (thread_name_pinned(key)) {
                    if (ImGui::MenuItem("Unpin all threads of this name")) set_thread_name_pinned(key, false);
                    ImGui::SetItemTooltip("Put them back into their processes, in every process.");
                    // (Another thread of this name, in any process.)
                    bool others = false;
                    for (uint32_t ti = 0; ti < m_.tracks().size() && !others; ++ti)
                        others = ti != r.track && !m_.track(ti).is_fiber() && track_label(ti) == key;
                    if (others) {
                        if (ImGui::MenuItem("Unpin this thread only")) set_thread_pinned(r.track, false);
                        ImGui::SetItemTooltip(
                            "The other threads of this name stay pinned, each on its own,\nuntil the viewer closes.");
                        if (ImGui::MenuItem("Keep pinned: this thread only")) set_thread_pinned(r.track, true);
                        ImGui::SetItemTooltip(
                            "Unpins the other threads of this name; this one stays pinned\n"
                            "until the viewer closes.");
                    }
                } else {
                    if (ImGui::MenuItem("Unpin")) set_thread_pinned(r.track, false);
                    ImGui::SetItemTooltip("Put it back into its process.");
                    if (ImGui::MenuItem("Pin all threads of this name")) set_thread_name_pinned(key, true);
                    ImGui::SetItemTooltip(kPinAllTip);
                }
                band_menu_items(r);
                ImGui::Separator();
                if (ImGui::MenuItem(t.is_async()   ? "Hide this async group"
                                    : t.is_fiber() ? "Hide this fiber group"
                                                   : "Hide threads with this name"))
                    set_name_hidden(t.is_fiber(), key, true);
                ImGui::SetItemTooltip("Applies to every process. Undo: the Threads and fibers list or 'Show all'.");
                ImGui::TextDisabled("Threads and fibers panel (left) lists and filters all names");
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::PopID();
            // Over a warning / error chip: the track's warnings / errors instead of the track tooltip.
            const proto::Severity chip = hovered && !ctx_open ? chip_under_mouse(chips) : proto::Severity::Info;
            if (is_problem(chip)) {
                ImGui::BeginTooltip();
                problem_list_tooltip_body(r.stream, r.track, chip,
                                          chip == proto::Severity::Error ? pc.errors : pc.warnings);
                ImGui::EndTooltip();
            } else if (hovered && !ctx_open) {
                ImGui::BeginTooltip();
                ImGui::Text("%s", name.c_str());
                ImGui::TextDisabled("%s track 0x%" PRIx64 ", OS thread %" PRIu64,
                                    t.is_async()                         ? "async"
                                    : t.is_fiber()                       ? "fiber"
                                    : t.kind == proto::TrackKind::Thread ? "thread"
                                                                         : "custom",
                                    t.id, t.os_thread_id);
                if (r.lane == 1) ImGui::TextDisabled("in the arranged section (process: %s)", s.display_name().c_str());
                if (in_band)
                    ImGui::TextDisabled("pinned to the top (process: %s); drag the label to reorder",
                                        s.display_name().c_str());
                ImGui::Text("%s zones, max depth %zu, %zu overflow rows", format_count(t.zone_count()).c_str(),
                            t.lanes().size(), t.overflow_lanes().size());
                if (pc.total() > 0) {
                    ImGui::TextColored(
                        severity_col4(t.error_count() ? proto::Severity::Error : proto::Severity::Warning), "%s",
                        problem_counts_text(t.warning_count(), t.error_count()).c_str());
                    ImGui::SameLine();
                    ImGui::TextDisabled("(E / Shift+E: next / previous problem)");
                }
                if (!t.instants().empty()) ImGui::Text("%s instants", format_count(t.instants().size()).c_str());
                if (!t.open_zones().empty()) {
                    const auto& oz = t.open_zones();
                    const uint32_t cap = depth_rows(t);
                    const size_t deeper =
                        size_t(oz.end() - std::lower_bound(oz.begin(), oz.end(), cap,
                                                           [](const Zone& z, uint32_t d) { return z.depth < d; }));
                    if (deeper) ImGui::Text("%zu open zones (%zu deeper than the rows shown)", oz.size(), deeper);
                    else ImGui::Text("%zu open zones", oz.size());
                }
                if (t.t_end != kTimeMax)
                    ImGui::TextDisabled("%s ended at %s",
                                        t.is_async()   ? "async track"
                                        : t.is_fiber() ? "fiber"
                                                       : "thread",
                                        format_axis_time(sat_sub(s.to_timeline(t.t_end), origin_), 1000).c_str());
                else if (t.ended)
                    ImGui::TextDisabled("%s ended (time unknown)", t.is_async()   ? "async track"
                                                                   : t.is_fiber() ? "fiber"
                                                                                  : "thread");
                const uint64_t dropped = t.dropped_count();
                if (dropped)
                    ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "%s records dropped by the producer",
                                       format_count(dropped).c_str());
                ImGui::TextDisabled("click to collapse / expand, right-click to %s or hide",
                                    in_band ? "unpin, move" : "pin to the top");
                ImGui::EndTooltip();
            }
            break;
        }
        case RowType::Lane: {
            if (r.lane < 0) {
                const size_t rows = m_.track(r.track).overflow_lanes().size();
                if (r.lane == -1) {
                    char buf[48];
                    std::snprintf(buf, sizeof(buf), rows > 1 ? "overflow (%zu rows)" : "overflow", rows);
                    text_at(dl, x0 + fs * 1.5f, ty, IM_COL32(200, 120, 120, 255), buf);
                }
                if (row_hovered())
                    ImGui::SetTooltip(
                        "Overflow row: zones that overlapped a neighbour at their depth,\nCROSS_CONTEXT zones and "
                        "zones deeper than the model limit.");
            }
            break;
        }
        case RowType::FiberHeader: {
            if (linked && g.fibers_collapsed && !is_arranged(link_fiber_)) link_mark();
            draw_arrow_icon(dl, x0 + fs * 0.7f, y + r.h * 0.5f, fs * 0.55f, !g.fibers_collapsed, kDimText);
            size_t hidden = 0, idle = 0, pinned = 0;
            const bool band_current = g.band_gen == layout_gen_;
            for (const GroupState::FiberGroup& fg : g.fiber_groups) {
                const bool in_band = band_current && fg.layout_band;
                pinned += in_band ? 1 : 0;
                hidden += !in_band && fg.layout_hidden ? 1 : 0;
                idle += !in_band && !fg.layout_hidden && fg.layout_idle ? 1 : 0;
            }
            std::string buf = "fibers (" + std::to_string(g.fiber_life.size()) + " in " +
                              std::to_string(g.fiber_groups.size()) +
                              (g.fiber_groups.size() == 1 ? " group" : " groups");
            if (pinned) buf += ", " + std::to_string(pinned) + " pinned";
            if (hidden) buf += ", " + std::to_string(hidden) + " hidden";
            if (idle) buf += ", " + std::to_string(idle) + " idle";
            buf += ")";
            draw_track_icon(dl, x0 + fs * 1.5f, ty, TrackIcon::Fiber, kFiberCol);
            text_at(dl, x0 + fs * 1.5f + track_icon_advance(), ty, IM_COL32(160, 200, 255, 255), buf);
            if (button("fib", r.stream, r.h)) g.fibers_collapsed = !g.fibers_collapsed;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "Fiber / coroutine tracks, grouped by coroutine function (the fiber name without return type and\n"
                    "parameters, numeric ids replaced by #). A group's strip shows how many of its fibers are alive;\n"
                    "expanded, it has a row per fiber alive at the same time (fibers that follow each other share a "
                    "row).\nGroups with at most %u fibers alive at once start expanded (View > Settings).\n"
                    "Async groups (A chip) hold one track per operation, such as a command (svkt::AsyncZone),\n"
                    "packed the same way.",
                    settings.fiber_group_auto_open);
            break;
        }
        case RowType::FiberGroup: {
            if (r.track >= g.fiber_groups.size()) break;
            const GroupState::FiberGroup& fg = g.fiber_groups[r.track];
            if (linked && !fg.layout_open && link->second.group == r.track && !is_arranged(link_fiber_)) link_mark();
            const bool in_band = r.lane == kBandLane;
            if (in_band) dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + 3, y + r.h), col32(stream_color(r.stream)));
            const float ind = fs * 0.9f;
            draw_arrow_icon(dl, x0 + ind + fs * 0.6f, y + r.h * 0.5f, fs * 0.5f, fg.layout_open, kDimText);
            char cnt[32];
            std::snprintf(cnt, sizeof(cnt), "x%u", fg.fibers);
            const float cw = ImGui::CalcTextSize(cnt).x;
            const ImU32 gcol = fg.async ? kAsyncNameCol : kFiberCol;
            draw_track_icon(dl, x0 + ind + fs * 1.4f, ty, fg.async ? TrackIcon::Async : TrackIcon::Fiber, gcol);
            const float lx = x0 + ind + fs * 1.4f + track_icon_advance();
            const float avail = x0 + w - lx - cw - 10;
            text_at(dl, lx, ty, gcol,
                    elide_scopes(fg.key.size() <= 256 ? std::string_view(fg.key) : fit_text(fg.key, avail), avail));
            text_at(dl, x0 + w - cw - 6, ty, kDimText, cnt);
            ImGui::PushID(static_cast<int>(r.stream));
            const bool clicked = button("fgr", r.track, r.h);
            ImGui::PopID();
            if (clicked) {
                g.fiber_group_open[fg.key] = !fg.layout_open;
                layout_dirty_ = true;
            }
            const bool hovered = ImGui::IsItemHovered();
            band_drag_drop(r);
            ImGui::PushID("fgr_ctx");
            ImGui::PushID(static_cast<int>(r.stream));
            ImGui::PushID(static_cast<int>(r.track));
            if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("##fgr_ctx");
            const bool ctx_open = ImGui::BeginPopup("##fgr_ctx");
            if (ctx_open) {
                const std::string key = fg.key;  // (hiding it below must not invalidate what is shown)
                const bool was_open = fg.layout_open;
                const std::string_view title = fit_text(key, fs * 40);
                ImGui::TextUnformatted(title.data(), title.data() + title.size());
                ImGui::Separator();
                if (ImGui::MenuItem(was_open ? "Collapse" : "Expand")) {
                    g.fiber_group_open[key] = !was_open;
                    layout_dirty_ = true;
                }
                // Pinned in this process only or in all of them (by key: also processes that connect later).
                ImGui::Separator();
                if (!in_band) {
                    if (ImGui::MenuItem("Pin to top: this process")) set_fibers_pinned_in(r.stream, key, true);
                    ImGui::SetItemTooltip(kPinTip);
                    if (ImGui::MenuItem("Pin to top: all processes")) set_fibers_pinned(key, true);
                    ImGui::SetItemTooltip(kPinAllTip);
                } else if (fibers_pinned(key)) {
                    if (ImGui::MenuItem("Unpin in all processes")) set_fibers_pinned(key, false);
                    ImGui::SetItemTooltip("Put it back under the fibers of each process.");
                    size_t n_procs = 0;
                    for (uint32_t si : order_) n_procs += item_in(PinKind::Fibers, si, key) ? 1 : 0;
                    if (n_procs > 1) {
                        if (ImGui::MenuItem("Unpin in this process only")) set_fibers_pinned_in(r.stream, key, false);
                        ImGui::SetItemTooltip("It stays pinned in the other processes, until the viewer closes.");
                        if (ImGui::MenuItem("Keep pinned in this process only"))
                            set_fibers_pinned_in(r.stream, key, true);
                        ImGui::SetItemTooltip("Unpins it in the other processes; pinned here until the viewer closes.");
                    }
                } else {
                    if (ImGui::MenuItem("Unpin")) set_fibers_pinned_in(r.stream, key, false);
                    ImGui::SetItemTooltip("Put it back under the fibers of its process.");
                    if (ImGui::MenuItem("Pin in all processes")) set_fibers_pinned(key, true);
                    ImGui::SetItemTooltip(kPinAllTip);
                }
                band_menu_items(r);
                ImGui::Separator();
                if (ImGui::MenuItem(fg.async ? "Hide this async group" : "Hide this fiber group"))
                    set_name_hidden(true, key, true);
                ImGui::SetItemTooltip("Applies to every process. Undo: the Threads and fibers list or 'Show all'.");
                ImGui::TextDisabled("Threads and fibers panel (left) lists and filters all names");
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::PopID();
            ImGui::PopID();
            if (hovered && !ctx_open) {
                ImGui::BeginTooltip();
                ImGui::TextUnformatted(fg.key.c_str());
                if (fg.async)
                    ImGui::Text("async group: %u operations (one track each), at most %u running at once", fg.fibers,
                                fg.peak);
                else ImGui::Text("%u fibers, at most %u alive at once", fg.fibers, fg.peak);
                if (in_band)
                    ImGui::TextDisabled("pinned to the top (process: %s); drag the label to reorder",
                                        s.display_name().c_str());
                ImGui::TextDisabled("%u rows when expanded; click to %s, right-click to %s or hide", fg.rows,
                                    fg.layout_open ? "collapse" : "expand", in_band ? "unpin, move" : "pin to the top");
                ImGui::EndTooltip();
            }
            break;
        }
        case RowType::FiberRow: {
            // Name of the fiber at the view centre (or the first visible one); omitted when it is just the group's
            // name (fibers named after their coroutine function).
            const auto& row = g.fiber_rows[r.track];
            const auto& pend = g.row_prefix_end[r.track];
            const int64_t c = sat_sub(mid_point(start_, view_end()), s.display_offset());
            uint32_t shown = kNone, group = kNone;
            size_t visible = 0;
            const int64_t lv0 = sat_sub(start_, s.display_offset());
            for (size_t i = size_t(std::lower_bound(pend.begin(), pend.end(), lv0) - pend.begin()); i < row.size();
                 ++i) {
                const uint32_t ti = row[i];
                auto it = g.fiber_life.find(ti);
                if (it == g.fiber_life.end()) continue;
                const int64_t b = s.to_timeline(it->second.first), e = s.to_timeline(it->second.second);
                if (b > view_end()) break;  // rows are sorted by begin
                if (e < start_ || is_arranged(ti)) continue;
                ++visible;
                if (shown == kNone || (it->second.first <= c && c <= it->second.second)) {
                    shown = ti;
                    group = it->second.group;
                }
            }
            // The linked fiber's row: marked, and named after it.
            if (linked && link->second.row == r.track && !is_arranged(link_fiber_)) {
                link_mark();
                shown = link_fiber_;
                group = link->second.group;
            }
            std::string label = shown == kNone ? std::string() : fiber_label(shown);
            if (group < g.fiber_groups.size() && label == g.fiber_groups[group].key) label.clear();
            std::string more;
            if (visible > 1)
                more = !label.empty()
                           ? "+" + std::to_string(visible - 1)
                           : std::to_string(visible) +
                                 (group < g.fiber_groups.size() && g.fiber_groups[group].async ? " async" : " fibers");
            const float lx = x0 + fs * 2.3f;
            const float mw = more.empty() ? 0.0f : ImGui::CalcTextSize(more.c_str()).x + 10;
            const float avail = x0 + w - lx - mw - 6;
            const float ly = y + (lane_h_ - fs) * 0.5f;
            if (!label.empty()) {
                const std::string fitted =
                    elide_scopes(label.size() <= 256 ? std::string_view(label) : fit_text(label, avail), avail);
                text_at(dl, lx, ly, IM_COL32(170, 200, 240, 255), fitted);
                // A name shortened to fit, or still cut off by the label column: the whole name on hover.
                if ((fitted != label || ImGui::CalcTextSize(fitted.c_str()).x > avail) && row_hovered())
                    ImGui::SetTooltip("%.*s", int(utf8_prefix_bytes(label, 400)), label.c_str());
            }
            if (!more.empty()) text_at(dl, x0 + w - mw + 4, ly, kDimText, more);
            break;
        }
        case RowType::CounterHeader: {
            const bool sys = r.track != 0;
            bool& collapsed = sys ? g.sys_counters_collapsed : g.counters_collapsed;
            size_t n = 0, n_pinned = 0, n_hidden = 0;
            for (const CounterSeries& c : s.counters()) {
                const std::string_view name = m_.str(c.name);
                if (is_system_counter(name) != sys) continue;
                ++n;
                n_pinned += counter_pinned_in(r.stream, name) ? 1 : 0;
                n_hidden += counter_hidden(name) ? 1 : 0;
            }
            draw_arrow_icon(dl, x0 + fs * 0.7f, y + r.h * 0.5f, fs * 0.55f, !collapsed, kDimText);
            // The count, and how many are pinned to the band or hidden (never hidden without a hint).
            std::string buf = (sys ? "process metrics (" : "counters (") + std::to_string(n);
            if (n_pinned) buf += ", " + std::to_string(n_pinned) + " pinned";
            if (n_hidden) buf += ", " + std::to_string(n_hidden) + " hidden";
            buf += ")";
            text_at(dl, x0 + fs * 1.5f, ty, IM_COL32(170, 230, 170, 255), fit_text(buf, w));
            if (button(sys ? "sysctr" : "ctr", r.stream, r.h)) collapsed = !collapsed;
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PushID(sys ? "sysctr_ctx" : "ctr_ctx");
            ImGui::PushID(static_cast<int>(r.stream));
            if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("##ctr_ctx");
            const bool ctx_open = ImGui::BeginPopup("##ctr_ctx");
            if (ctx_open) {
                // A row per plot: shown, pinned here, pinned in all processes, name (the plot hovered in the menu
                // shows its help).
                ImGui::TextUnformatted(sys ? "Process metrics" : "Counters");
                ImGui::TextDisabled("boxes: shown, pinned to the top in this process, pinned in all processes");
                ImGui::Separator();
                for (uint32_t i = 0; i < s.counters().size(); ++i) {
                    const std::string_view name = m_.str(s.counters()[i].name);
                    if (is_system_counter(name) != sys) continue;
                    ImGui::PushID(static_cast<int>(i));
                    bool shown = !counter_hidden(name), here = counter_pinned_in(r.stream, name),
                         all = counter_pinned(name);
                    if (ImGui::Checkbox("##show", &shown)) set_counter_hidden(name, !shown);
                    ImGui::SetItemTooltip(shown ? "Shown: uncheck to hide this plot in all processes."
                                                : "Hidden in all processes: check to show it.");
                    ImGui::SameLine();
                    if (ImGui::Checkbox("##here", &here)) set_counter_pinned_in(r.stream, name, here);
                    ImGui::SetItemTooltip(
                        here ? (all ? "Pinned in all processes: uncheck to unpin it in this one only."
                                    : "Pinned to the band at the top in this process: uncheck to put it back here.")
                             : "Pin this process's plot to the band at the top of the timeline, which does not "
                               "scroll\n(until the viewer closes).");
                    ImGui::SameLine();
                    if (ImGui::Checkbox("##all", &all)) set_counter_pinned(name, all);
                    ImGui::SetItemTooltip(all ? "Pinned in all processes: uncheck to unpin it everywhere."
                                              : "Pin this plot in all processes, also ones that connect later\n"
                                                "(kept for the next start).");
                    ImGui::SameLine();
                    ImGui::AlignTextToFramePadding();
                    if (shown) ImGui::TextUnformatted(name.data(), name.data() + name.size());
                    else ImGui::TextDisabled("%.*s", int(name.size()), name.data());
                    if (const char* help = system_counter_help(name); help && ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::PushTextWrapPos(fs * 32);
                        ImGui::TextUnformatted(help);
                        ImGui::PopTextWrapPos();
                        ImGui::EndTooltip();
                    }
                    ImGui::PopID();
                }
                ImGui::Separator();
                ImGui::BeginDisabled(n_hidden == 0);
                if (ImGui::Button("show all"))
                    for (const CounterSeries& c : s.counters())
                        if (is_system_counter(m_.str(c.name)) == sys) set_counter_hidden(m_.str(c.name), false);
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::BeginDisabled(n_pinned == 0);
                if (ImGui::Button("unpin all"))
                    for (const CounterSeries& c : s.counters()) {
                        const std::string_view name = m_.str(c.name);
                        if (is_system_counter(name) != sys) continue;
                        if (counter_pinned(name)) set_counter_pinned(name, false);
                        else set_counter_pinned_in(r.stream, name, false);
                    }
                ImGui::EndDisabled();
                ImGui::SetItemTooltip("Unpins this process's plots, and those pinned in all processes everywhere.");
                ImGui::TextDisabled(
                    "Hiding and pinning in all processes go by name and are kept for the next\n"
                    "start; pinning in this process lasts until the viewer closes.");
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::PopID();
            if (hovered && !ctx_open)
                ImGui::SetTooltip(sys ? "Process metrics: memory, CPU time, page faults, I/O and more, sampled by the\n"
                                        "tracing library (\"sys.*\" counters; the set depends on the OS).\n"
                                        "Rates are averages over the interval that ends at the sample.\n"
                                        "Hover a plot for its values; click here to collapse / expand,\n"
                                        "right-click to show, hide or pin plots."
                                      : "Counters: numeric values the process recorded over time, one plot each.\n"
                                        "Hover a plot for its values; click here to collapse / expand,\n"
                                        "right-click to show, hide or pin plots.");
            break;
        }
        case RowType::Counter: {
            const CounterSeries& c = s.counters()[r.track];
            const std::string_view cname = m_.str(c.name);
            const bool in_band = r.lane == kBandLane;
            // In the pinned band: its process's colour on the left, and its process named when there are several.
            if (in_band) dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + 3, y + r.h), col32(stream_color(r.stream)));
            text_at(dl, x0 + fs * 1.5f, y + 3, kTextCol, fit_text(cname, w));
            char buf[96];
            std::snprintf(buf, sizeof(buf), "%s .. %s", format_value(c.min_value()).c_str(),
                          format_value(c.max_value()).c_str());
            std::string sub = buf;
            if (const double cap = system_counter_ceiling(cname, s.info); cap > 0)
                sub += " of " + format_value(cap);  // the machine's capacity, the top of the plot
            if (in_band && m_.streams().size() > 1) sub = s.display_name() + "  " + sub;
            text_at(dl, x0 + fs * 1.5f, y + 3 + fs, kDimText, fit_text(sub, w));
            // (Per process and counter: one menu per plot.)
            ImGui::PushID(static_cast<int>(r.stream));
            ImGui::PushID(static_cast<int>(r.track));
            button("cnt", r.track, r.h);  // (for the hover, the menu and dragging it in the band; a click does nothing)
            const bool hovered = ImGui::IsItemHovered();
            band_drag_drop(r);
            if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) ImGui::OpenPopup("##cnt_ctx");
            const bool ctx_open = ImGui::BeginPopup("##cnt_ctx");
            const bool pinned_all = counter_pinned(cname);
            if (ctx_open) {
                ImGui::TextUnformatted(cname.data(), cname.data() + cname.size());
                ImGui::Separator();
                // Pinned in this process only or in all of them (by name: also processes that connect later).
                if (!in_band) {
                    if (ImGui::MenuItem("Pin to top: this process")) set_counter_pinned_in(r.stream, cname, true);
                    ImGui::SetItemTooltip(
                        "Keep this plot in a band at the top of the timeline that does not scroll,\n"
                        "so that it stays in view while threads and fibers come and go\n"
                        "(until the viewer closes).");
                    if (ImGui::MenuItem("Pin to top: all processes")) set_counter_pinned(cname, true);
                    ImGui::SetItemTooltip(
                        "The same for this plot in every process that has it, also processes\n"
                        "that connect later (kept for the next start).");
                } else if (pinned_all) {
                    if (ImGui::MenuItem("Unpin in all processes")) set_counter_pinned(cname, false);
                    ImGui::SetItemTooltip("Put it back under the counters header of each process.");
                    size_t n_procs = 0;
                    for (uint32_t si : order_) n_procs += counter_index(si, cname) != UINT32_MAX ? 1 : 0;
                    if (n_procs > 1) {
                        if (ImGui::MenuItem("Unpin in this process only"))
                            set_counter_pinned_in(r.stream, cname, false);
                        ImGui::SetItemTooltip("It stays pinned in the other processes, until the viewer closes.");
                        if (ImGui::MenuItem("Keep pinned in this process only"))
                            set_counter_pinned_in(r.stream, cname, true);
                        ImGui::SetItemTooltip(
                            "Unpins it in the other processes; pinned here until the viewer "
                            "closes.");
                    }
                } else {
                    if (ImGui::MenuItem("Unpin")) set_counter_pinned_in(r.stream, cname, false);
                    ImGui::SetItemTooltip("Put it back under the counters header of its process.");
                    if (ImGui::MenuItem("Pin in all processes")) set_counter_pinned(cname, true);
                    ImGui::SetItemTooltip(
                        "Pin this plot in every process that has it, also processes that\n"
                        "connect later (kept for the next start).");
                }
                band_menu_items(r);
                ImGui::Separator();
                if (ImGui::MenuItem("Hide in all processes")) set_counter_hidden(cname, true);
                ImGui::SetItemTooltip("Show it again: right-click the counters header of a process.");
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::PopID();
            if (hovered && !ctx_open && label_split_state_ == 0) {
                ImGui::BeginTooltip();
                ImGui::TextUnformatted(cname.data(), cname.data() + cname.size());
                if (in_band)
                    ImGui::TextDisabled("pinned %s; process %s", pinned_all ? "in all processes" : "in this process",
                                        s.display_name().c_str());
                if (const char* help = system_counter_help(cname)) {
                    ImGui::PushTextWrapPos(fs * 32);
                    ImGui::TextUnformatted(help);
                    ImGui::PopTextWrapPos();
                }
                ImGui::TextDisabled("lowest .. highest value in the trace: %s", buf);
                ImGui::TextDisabled("the plot runs from 0 to the highest value");
                ImGui::TextDisabled("right-click to %s or hide", in_band ? "unpin, move" : "pin to the top");
                if (in_band) ImGui::TextDisabled("drag the label to reorder the band");
                ImGui::EndTooltip();
            }
            break;
        }
        case RowType::Lanes:  // expanded into Lane rows by draw()
        case RowType::Gap: break;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Row contents (timeline area)
// ---------------------------------------------------------------------------------------------------------------
void Timeline::draw_row_content(ImDrawList* dl, const Row& r, float y) {
    switch (r.type) {
        case RowType::ArrangeHeader:
            dl->AddRectFilled(ImVec2(area_x0_, y), ImVec2(area_x0_ + area_w_, y + r.h), IM_COL32(110, 95, 170, 60));
            break;
        case RowType::ProcHeader: draw_proc_header(dl, r, y); break;
        case RowType::FrameSet: draw_frame_set(dl, r, y); break;
        case RowType::TrackHeader: draw_track_header(dl, r, y); break;
        case RowType::Lane: {
            const Track& t = m_.track(r.track);
            if (r.lane >= 0) {
                if (static_cast<size_t>(r.lane) < t.lanes().size())
                    draw_lane(dl, t.lanes()[size_t(r.lane)], r.track, r.lane, y);
                draw_open_zones(dl, r.track, r.lane, y);
            } else {
                const size_t oi = size_t(-1 - r.lane);
                dl->AddRectFilled(ImVec2(area_x0_, y), ImVec2(area_x0_ + area_w_, y + r.h), IM_COL32(255, 80, 80, 10));
                if (oi < t.overflow_lanes().size()) draw_lane(dl, t.overflow_lanes()[oi], r.track, r.lane, y);
            }
            break;
        }
        case RowType::FiberHeader:
            dl->AddRectFilled(ImVec2(area_x0_, y), ImVec2(area_x0_ + area_w_, y + r.h), IM_COL32(60, 90, 140, 25));
            break;
        case RowType::FiberGroup: draw_fiber_group(dl, r, y); break;
        case RowType::FiberRow: draw_fiber_row(dl, r, y); break;
        case RowType::ThreadGroup: draw_thread_group(dl, r, y); break;
        case RowType::CounterHeader:
            dl->AddRectFilled(ImVec2(area_x0_, y), ImVec2(area_x0_ + area_w_, y + r.h), IM_COL32(60, 140, 60, 18));
            break;
        case RowType::Counter: draw_counter(dl, r, y); break;
        case RowType::Lanes:  // expanded into Lane rows by draw()
        case RowType::Gap: break;
    }
}

void Timeline::draw_proc_header(ImDrawList* dl, const Row& r, float y) {
    const Stream& s = m_.stream(r.stream);
    const uint32_t pc = stream_color(r.stream);
    const float x1 = area_x0_ + area_w_;
    const float fs = ImGui::GetFontSize();
    dl->AddRectFilled(ImVec2(area_x0_, y), ImVec2(x1, y + r.h), col32(scale_rgb(pc, 0.22f), 255));
    // Data extent of this process.
    if (s.first_ns() <= s.last_ns()) {
        const float xa = x_of(s.to_timeline(s.first_ns())), xb = x_of(stream_now(s));
        dl->AddRectFilled(ImVec2(xa, y + r.h - 4), ImVec2(std::max(xb, xa + 1), y + r.h - 1), col32(pc, 200));
    }
    // Header text: host, alignment, counts.
    std::string info =
        s.info.host_name.empty() ? std::string() : std::string(fit_text(s.info.host_name, area_w_)) + "  |  ";
    info += align_method_name(s.alignment.method);
    if (s.alignment.approximate) info += " (approx.)";
    if (s.user_offset_ns) info += "  offset " + format_duration_precise(s.user_offset_ns);
    info += "  |  " + format_count(s.zone_count()) + " zones";
    if (s.dropped_count()) info += "  |  " + format_count(s.dropped_count()) + " dropped";
    if (s.live) info += "  |  LIVE";
    text_at(dl, area_x0_ + 8, y + 3, IM_COL32(210, 210, 220, 255), info);
    const float band0 = y + fs + 4, band1 = y + r.h - 4;  // message markers live between the text and the extent bar
    // Message markers (clustered).
    const int64_t off = s.display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    const ImVec2 mp(mouse_x_, mouse_y_);
    // Warnings and errors: the marker in their colour, larger and outlined; a cluster shows the worst of its messages.
    const bool problems = problem_counts(r.stream).total() > 0;
    s.messages().for_each_cluster(
        l0, l1, std::max<int64_t>(1, sat_llround(npp_ * 6)),
        [&](const LogMessage& m0, int64_t tf, int64_t tl, uint64_t count) {
            const float xa = x_of(sat_add(tf, off)), xb = x_of(sat_add(tl, off));
            const float xm = (xa + xb) * 0.5f;
            proto::Severity sev = m0.severity();
            if (problems && count > 1 && sev != proto::Severity::Error)
                sev = max_severity(sev, series_max_severity(s.messages(), tf, tl, sev_budget_));
            const bool problem = is_problem(sev);
            const uint32_t c = problem ? severity_rgb(sev) : m0.color ? m0.color : level_color(m0.level);
            float sz = std::min(count > 1 ? 5.0f : 4.0f, (band1 - band0) * 0.7f);
            if (problem) sz = std::max(sz, std::min(6.5f, (band1 - band0) * 0.95f));
            const ImVec2 a(xm - sz, band0), b(xm + sz, band0),
                tip(xm, problem ? std::min(band0 + sz * 1.6f, band1 + 2) : band1);
            dl->AddTriangleFilled(a, b, tip, col32(c));
            if (problem) dl->AddTriangle(a, b, tip, IM_COL32(20, 20, 24, 230), 1.0f);
            if (in_rect(mp, xm - sz - 1, band0 - 1, xm + sz + 1, std::max(band1, tip.y) + 3)) {
                hover_ = Hover{};
                hover_.kind = count > 1 ? Hover::Kind::Messages : Hover::Kind::Message;
                hover_.stream = r.stream;
                hover_.message = m0;
                hover_.count = count;
                hover_.t0 = sat_add(tf, off);
                hover_.t1 = sat_add(tl, off);
                hover_.severity = sev;
            }
        });
    if (hover_.kind != Hover::Kind::Message && hover_.kind != Hover::Kind::Messages &&
        in_rect(mp, area_x0_, y, x1, y + r.h)) {
        hover_ = Hover{};
        hover_.kind = Hover::Kind::ProcessHeader;
        hover_.stream = r.stream;
    }
}

void Timeline::draw_frame_set(ImDrawList* dl, const Row& r, float y) {
    const Stream& s = m_.stream(r.stream);
    const FrameSet& fset = s.frame_sets()[r.track];
    const int64_t off = s.display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    struct C {
        int64_t t0, t1;
        uint64_t count;
    };
    std::vector<C> cl;
    fset.marks.for_each_cluster(sat_sub(l0, 1), l1, std::max<int64_t>(1, sat_llround(npp_ * 3)),
                                [&](const FrameMark&, int64_t tf, int64_t tl, uint64_t count) {
                                    if (cl.size() < 8192) cl.push_back(C{tf, tl, count});
                                });
    // Include the frame that starts before the view (so the first visible band is complete).
    {
        uint64_t i = fset.marks.lower_bound_index(l0);
        if (i > 0 && (cl.empty() || cl.front().t0 >= l0)) {
            const FrameMark& prev = fset.marks[i - 1];
            cl.insert(cl.begin(), C{prev.t, prev.t, 1});
        }
    }
    const float fs = ImGui::GetFontSize();
    const ImVec2 mp(mouse_x_, mouse_y_);
    for (size_t i = 0; i < cl.size(); ++i) {
        const float xa = x_of(sat_add(cl[i].t0, off));
        if (cl[i].count == 1 && i + 1 < cl.size()) {
            const float xb = x_of(sat_add(cl[i + 1].t0, off));
            const uint64_t idx = fset.marks.lower_bound_index(cl[i].t0);
            // A frame marked with a warning / error (the mark that begins it): its band in that colour.
            const proto::Severity sev = idx < fset.marks.size() ? fset.marks[idx].severity() : proto::Severity::Info;
            const ImU32 band = is_problem(sev) ? col32(severity_rgb(sev), 110)
                               : (idx & 1)     ? IM_COL32(200, 170, 90, 50)
                                               : IM_COL32(200, 170, 90, 22);
            dl->AddRectFilled(ImVec2(xa, y + 1), ImVec2(xb, y + r.h - 1), band);
            const int64_t dur = sat_sub(cl[i + 1].t0, cl[i].t0);
            if (xb - xa > fs * 3) {
                const std::string d = format_duration(dur);
                const float tw = ImGui::CalcTextSize(d.c_str()).x;
                if (tw + 6 < xb - xa)
                    text_at(
                        dl,
                        std::max(xa, area_x0_) + 3 +
                            std::max(0.0f, (std::min(xb, area_x0_ + area_w_) - std::max(xa, area_x0_) - tw - 6) * 0.5f),
                        y + (r.h - fs) * 0.5f, IM_COL32(230, 210, 160, 255), d);
            }
            if (in_rect(mp, xa, y, xb, y + r.h)) {
                hover_ = Hover{};
                hover_.kind = Hover::Kind::Frame;
                hover_.stream = r.stream;
                hover_.index = r.track;
                hover_.count = idx;
                hover_.t0 = sat_add(cl[i].t0, off);
                hover_.t1 = sat_add(cl[i + 1].t0, off);
                hover_.severity = sev;
            }
        } else if (cl[i].count > 1) {
            const float xb = x_of(sat_add(cl[i].t1, off));
            dl->AddRectFilled(ImVec2(xa, y + 2), ImVec2(std::max(xb, xa + 1), y + r.h - 2), IM_COL32(200, 170, 90, 90));
        }
        dl->AddLine(ImVec2(xa, y), ImVec2(xa, y + r.h), IM_COL32(220, 190, 110, 200));
    }
}

void Timeline::draw_track_header(ImDrawList* dl, const Row& r, float y) {
    const Track& t = m_.track(r.track);
    const Stream& s = m_.stream(t.stream);
    dl->AddRectFilled(
        ImVec2(area_x0_, y), ImVec2(area_x0_ + area_w_, y + r.h),
        r.lane == 1 && r.track == arranged_from_.track ? IM_COL32(110, 95, 170, 50) : IM_COL32(255, 255, 255, 8));
    dl->AddLine(ImVec2(area_x0_, y), ImVec2(area_x0_ + area_w_, y), IM_COL32(255, 255, 255, 18));
    if (track_collapsed_[r.track] && t.zone_count() > 0 && !t.lanes().empty()) {
        // Collapsed: a compressed view of depth 0.
        const float hh = r.h * 0.35f;
        const int64_t off = s.display_offset();
        const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
        t.lanes()[0].for_each_lod(l0, l1, std::max<int64_t>(1, sat_llround(npp_ * 2)), [&](const LodItem& it) {
            const float xa = x_of(sat_add(it.begin, off)), xb = std::max(x_of(sat_add(it.end, off)), xa + 1);
            const proto::Severity sev = severity_of_byte(it.max_severity);  // (depth 0 only)
            dl->AddRectFilled(ImVec2(xa, y + r.h - hh - 1), ImVec2(xb, y + r.h - 1),
                              is_problem(sev) ? col32(severity_rgb(sev)) : col32(m_.zone_color(*it.zone), 140));
        });
    }
    // Instants (clustered).
    const int64_t off = s.display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    const ImVec2 mp(mouse_x_, mouse_y_);
    const float cy = y + r.h * 0.5f;
    // Warnings and errors: a triangle in their colour instead of the diamond (a cluster shows the worst of its
    // instants).
    const bool problems = t.warning_count() + t.error_count() > 0;
    t.instants().for_each_cluster(
        l0, l1, std::max<int64_t>(1, sat_llround(npp_ * 10)),
        [&](const Instant& i0, int64_t tf, int64_t tl, uint64_t count) {
            const float xa = x_of(sat_add(tf, off)), xb = x_of(sat_add(tl, off));
            const float xm = count > 1 ? (xa + xb) * 0.5f : xa;
            float sz = count > 1 ? r.h * 0.3f : r.h * 0.24f;
            proto::Severity sev = i0.severity();
            if (problems && count > 1 && sev != proto::Severity::Error)
                sev = max_severity(sev, series_max_severity(t.instants(), tf, tl, sev_budget_));
            if (is_problem(sev)) {
                sz = r.h * 0.4f;
                const ImVec2 a(xm, cy - sz), b(xm + sz * 1.05f, cy + sz * 0.8f), c(xm - sz * 1.05f, cy + sz * 0.8f);
                dl->AddTriangleFilled(a, b, c, col32(severity_rgb(sev)));
                dl->AddTriangle(a, b, c, count > 1 ? IM_COL32(255, 255, 255, 200) : IM_COL32(20, 20, 24, 230), 1.0f);
            } else {
                const uint32_t c = hash_color(name_hash(instant_name(m_, i0)), 0.5, 1.0);
                dl->AddQuadFilled(ImVec2(xm, cy - sz), ImVec2(xm + sz, cy), ImVec2(xm, cy + sz), ImVec2(xm - sz, cy),
                                  col32(c, count > 1 ? 255 : 230));
                if (count > 1)
                    dl->AddQuad(ImVec2(xm, cy - sz), ImVec2(xm + sz, cy), ImVec2(xm, cy + sz), ImVec2(xm - sz, cy),
                                IM_COL32(255, 255, 255, 160));
            }
            ++stats_.items;
            if (in_rect(mp, xm - sz - 1, y, xm + sz + 1, y + r.h)) {
                hover_ = Hover{};
                hover_.kind = count > 1 ? Hover::Kind::Instants : Hover::Kind::Instant;
                hover_.stream = t.stream;
                hover_.track = r.track;
                hover_.instant = i0;
                hover_.count = count;
                hover_.t0 = sat_add(tf, off);
                hover_.t1 = sat_add(tl, off);
                hover_.severity = sev;
            }
        });
}

void Timeline::draw_zone_box(ImDrawList* dl, const Zone& z, uint32_t track, int32_t lane_id, float xa, float xb,
                             float y, bool open_zone) {
    const float fs = ImGui::GetFontSize();
    const bool fiber = (z.flags & zflags::FiberSlice) != 0;
    // Warnings and errors: the fill tinted towards their colour, an outline in it and a striped band along the bottom
    // (caution_band: it shows on zones of any colour); a zone too narrow for that is a bar of the colour between dark
    // edges.
    const proto::Severity sev = z.severity();
    const bool problem = is_problem(sev) && !fiber;
    const uint32_t sev_rgb = severity_rgb(sev);
    const uint32_t rgb =
        problem ? mix_rgb(m_.zone_color(z), sev_rgb, sev == proto::Severity::Error ? 0.45f : 0.3f) : m_.zone_color(z);
    const float y0 = y + 1, y1 = y + lane_h_ - 1;
    const float ax1 = area_x0_ + area_w_;
    if (xb - xa < 1) xb = xa + 1;
    if (problem) {
        if (xb - xa < 5) {
            dl->AddRectFilled(ImVec2(xa - 1, y0), ImVec2(xb + 1, y1), IM_COL32(18, 16, 16, 255));
            dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), col32(sev_rgb));
        } else {
            dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), col32(rgb));
            const float bh = std::max(3.0f, std::round(lane_h_ * 0.22f));
            caution_band(dl, xa + 1, xb - 1, y1 - 1 - bh, y1 - 1, sev_rgb, area_x0_, ax1);
            dl->AddRect(ImVec2(xa, y0), ImVec2(xb, y1), col32(sev_rgb), 0, 0, 1.5f);
        }
    } else if (open_zone) {
        // Open zones: gradient fading towards "now" plus a dashed outline.
        const ImU32 a = col32(rgb, 230), b = col32(rgb, 70);
        dl->AddRectFilledMultiColor(ImVec2(xa, y0), ImVec2(xb, y1), a, b, b, a);
        const float dx0 = std::max(xa, area_x0_ - 10), dx1 = std::min(xb, ax1 + 10);
        dashed_hline(dl, dx0, dx1, y0, col32(scale_rgb(rgb, 1.2f)));
        dashed_hline(dl, dx0, dx1, y1 - 1, col32(scale_rgb(rgb, 1.2f)));
        dl->AddLine(ImVec2(xa, y0), ImVec2(xa, y1), col32(scale_rgb(rgb, 1.2f)));
    } else if (fiber) {
        dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), col32(rgb, 70));
        if (xb - xa > 2) dl->AddRect(ImVec2(xa, y0), ImVec2(xb, y1), col32(rgb, 230));
    } else {
        dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), col32(rgb));
        if (xb - xa > 4) {
            const ImU32 border =
                (z.flags & zflags::CrossContext) ? IM_COL32(255, 60, 60, 255) : col32(scale_rgb(rgb, 0.62f));
            dl->AddRect(ImVec2(xa, y0), ImVec2(xb, y1), border);
        }
    }
    // Label: only when there is room (ellipsis when at least a few characters fit).
    const float vx0 = std::max(xa, area_x0_) + 4, vx1 = std::min(xb, ax1) - 3;
    if (vx1 - vx0 > fs * 1.6f) {
        std::string fiber_name;
        if (fiber && !z.name) fiber_name = fiber_label(z.loc);  // short name ("ns::Class::method", not cut off)
        std::string_view name = fit_text(fiber && !z.name ? std::string_view(fiber_name) : m_.zone_name(z), vx1 - vx0);
        std::string tmp;
        if (fiber) {
            tmp = z.loc < m_.tracks().size() && m_.track(z.loc).is_async() ? "async: " : "fiber: ";
            tmp.append(name.data(), name.size());
            name = tmp;
        }
        const ImVec2 tsz = ImGui::CalcTextSize(name.data(), name.data() + name.size());
        const ImU32 tc =
            (fiber || open_zone || luminance(rgb) < 0.55f) ? IM_COL32(255, 255, 255, 255) : IM_COL32(15, 15, 20, 255);
        const float ty = y0 + (y1 - y0 - fs) * 0.5f;
        if (tsz.x <= vx1 - vx0) {
            dl->AddText(ImVec2(vx0, ty), tc, name.data(), name.data() + name.size());
            // Duration after the name if it also fits.
            const int64_t dur = open_zone ? -1 : z.duration();
            std::string d = open_zone ? std::string("(open)") : format_duration(dur);
            const float dw = ImGui::CalcTextSize(d.c_str()).x;
            if (tsz.x + dw + fs * 0.6f <= vx1 - vx0)
                dl->AddText(ImVec2(vx0 + tsz.x + fs * 0.5f, ty), (tc & 0x00FFFFFF) | 0xA0000000, d.c_str());
        } else {
            ImGui::RenderTextEllipsis(dl, ImVec2(vx0, ty), ImVec2(vx1, y1), vx1, vx1, name.data(),
                                      name.data() + name.size(), &tsz);
        }
        ++stats_.labels;
    }
    if (fiber && !open_zone && slices_drawn_.size() < kMaxDrawnSlices)
        slices_drawn_.push_back(
            DrawnSlice{z.loc, rgb, z.begin, z.end, xa, xb, y, static_cast<uint8_t>(overlay_region(track))});
    // Hover (the selection is marked by draw_selection, on top of everything).
    const bool sel = selected_.track == track && selected_.lane == lane_id && selected_.begin == z.begin;
    if (in_rect(ImVec2(mouse_x_, mouse_y_), xa, y0, std::max(xb, xa + 2), y1 + 1)) {
        hover_ = Hover{};
        hover_.kind = Hover::Kind::Zone;
        hover_.ref = m_.make_ref(track, lane_id, z);
        hover_.zone = z;
        hover_.track = track;
        hover_.stream = m_.track(track).stream;
        hover_.open = open_zone;
        hover_.severity = sev;
        if (!sel) {
            dl->AddRect(ImVec2(xa, y0), ImVec2(xb, y1), col32(pulse_rgb(0xd8d8d8, glow_, kHoverLo), 235));
            animated_ = true;
        }
    }
}

void Timeline::draw_lane(ImDrawList* dl, const ZoneLane& lane, uint32_t track, int32_t lane_id, float y) {
    const Track& t = m_.track(track);
    const Stream& s = m_.stream(t.stream);
    const int64_t off = s.display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    const int64_t min_ns = std::max<int64_t>(1, sat_llround(npp_ * double(settings.lod_px)));
    const ImVec2 mp(mouse_x_, mouse_y_);
    const float y0 = y + 1, y1 = y + lane_h_ - 1;
    lane.for_each_lod(l0, l1, min_ns, [&](const LodItem& it) {
        const float xa = x_of(sat_add(it.begin, off));
        float xb = x_of(sat_add(it.end, off));
        if (xb - xa < 1) xb = xa + 1;
        ++stats_.items;
        if (it.count == 1) {
            if ((it.zone->flags & zflags::FiberSlice) && !settings.show_fiber_slices) return;
            draw_zone_box(dl, *it.zone, track, lane_id, xa, xb, y, false);
            return;
        }
        // A run of sub-pixel zones merged into one block: neutral colour (tinted by the first zone) and a dotted
        // centre line, so it is never mistaken for one long zone; the zone count is shown when it fits. A run with a
        // warning or an error (LodItem::max_severity) is tinted in its colour and outlined (filled with it when
        // narrow), so that a problem still stands out when zoomed out.
        ++stats_.merged;
        const proto::Severity sev = severity_of_byte(it.max_severity);
        const bool problem = is_problem(sev);
        const uint32_t rgb =
            problem ? mix_rgb(severity_rgb(sev), 0x3c414c, 0.45f) : mix_rgb(m_.zone_color(*it.zone), 0x3c414c, 0.78f);
        if (problem && xb - xa < 5) {
            dl->AddRectFilled(ImVec2(xa - 1, y0), ImVec2(xb + 1, y1), IM_COL32(18, 16, 16, 255));
            dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), col32(severity_rgb(sev)));
        } else {
            dl->AddRectFilled(ImVec2(xa, y0 + 1), ImVec2(xb, y1 - 1), col32(rgb));
        }
        if (problem && xb - xa >= 5) {
            const float bh = std::max(3.0f, std::round(lane_h_ * 0.22f));
            caution_band(dl, xa + 1, xb - 1, y1 - 2 - bh, y1 - 2, severity_rgb(sev), area_x0_, area_x0_ + area_w_);
            dl->AddRect(ImVec2(xa, y0 + 1), ImVec2(xb, y1 - 1), col32(severity_rgb(sev)), 0, 0, 1.5f);
        }
        dl->AddLine(ImVec2(xa, y0 + 1), ImVec2(xb, y0 + 1), col32(mix_rgb(rgb, 0xffffff, 0.25f)));
        if (xb - xa > 6) {
            const float cy = (y0 + y1) * 0.5f;
            const float sx = std::max(xa + 2, area_x0_ - 4.0f), ex = std::min(xb - 2, area_x0_ + area_w_ + 4.0f);
            for (float x = sx; x < ex; x += 4)
                dl->AddRectFilled(ImVec2(x, cy), ImVec2(x + 1.5f, cy + 1.5f), IM_COL32(150, 155, 170, 110));
        }
        const float vis = std::min(xb, area_x0_ + area_w_) - std::max(xa, area_x0_);
        if (vis > ImGui::GetFontSize() * 4) {
            const std::string n = format_count(it.count) + " zones";
            const float tw = ImGui::CalcTextSize(n.c_str()).x;
            if (tw + 10 < vis) {
                const float tx = std::max(xa, area_x0_) + (vis - tw) * 0.5f;
                dl->AddRectFilled(ImVec2(tx - 3, y0 + 2), ImVec2(tx + tw + 3, y1 - 2), col32(rgb));
                dl->AddText(ImVec2(tx, y0 + (y1 - y0 - ImGui::GetFontSize()) * 0.5f), IM_COL32(170, 175, 190, 255),
                            n.c_str());
            }
        }
        if (in_rect(mp, xa, y0, std::max(xb, xa + 2), y1 + 1)) {
            hover_ = Hover{};
            hover_.kind = Hover::Kind::Merged;
            hover_.zone = *it.zone;
            hover_.track = track;
            hover_.stream = t.stream;
            hover_.count = it.count;
            hover_.severity = sev;
            hover_.t0 = sat_add(it.begin, off);
            hover_.t1 = sat_add(it.end, off);
            dl->AddRect(ImVec2(xa, y0 + 1), ImVec2(xb, y1 - 1), IM_COL32(255, 255, 255, 160));
        }
    });
}

void Timeline::draw_open_zones(ImDrawList* dl, uint32_t track, int depth, float y) {
    const Track& t = m_.track(track);
    if (t.open_zones().empty() || depth < 0) return;
    const Stream& s = m_.stream(t.stream);
    const int64_t now = stream_now(s);
    // Open zones are sorted by strictly increasing depth (TraceModel): find this lane's by binary search instead of
    // scanning a set of up to 65535 entries for every visible lane.
    const auto& oz = t.open_zones();
    auto it0 = std::lower_bound(oz.begin(), oz.end(), depth, [](const Zone& z, int d) { return int(z.depth) < d; });
    for (auto it = it0; it != oz.end() && int(it->depth) == depth; ++it) {
        const Zone& z = *it;
        const int64_t b = s.to_timeline(z.begin);
        if (b > view_end() || now < start_) continue;
        const float xa = x_of(b);
        const float xb = std::max(x_of(now), xa + 4);
        ++stats_.items;
        draw_zone_box(dl, z, track, ZoneRef::kOpenLane, xa, xb, y, true);
    }
}

void Timeline::draw_fiber_row(ImDrawList* dl, const Row& r, float y) {
    GroupState& g = groups_[r.stream];
    const Stream& s = m_.stream(r.stream);
    const auto& row = g.fiber_rows[r.track];
    const auto& pend = g.row_prefix_end[r.track];
    const int64_t off = s.display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    const float fs = ImGui::GetFontSize();
    // First fiber whose (running max) lifetime end reaches the view.
    size_t i = static_cast<size_t>(std::lower_bound(pend.begin(), pend.end(), l0) - pend.begin());
    const ImVec2 mp(mouse_x_, mouse_y_);
    for (; i < row.size(); ++i) {
        const uint32_t ti = row[i];
        auto it = g.fiber_life.find(ti);
        if (it == g.fiber_life.end()) continue;
        const int64_t b = it->second.first, e = it->second.second;
        if (b > l1) break;
        if (e < l0 || is_arranged(ti)) continue;  // (arranged: drawn in the arranged section)
        const Track& t = m_.track(ti);
        const uint32_t fc = hash_color(t.id, 0.35, 0.8);
        const float xa = x_of(sat_add(b, off)), xb = std::max(x_of(sat_add(e, off)), xa + 1);
        dl->AddRectFilled(ImVec2(xa, y), ImVec2(xb, y + r.h), col32(fc, 22));
        dl->AddLine(ImVec2(xa, y), ImVec2(xa, y + r.h), col32(fc, 120));
        // Name tag at the start of the lifetime if there is room before the first zone.
        const std::string name = fiber_label(ti);
        if (xb - xa > ImGui::CalcTextSize(name.c_str()).x + fs * 6 && t.lanes().empty())
            text_at(dl, std::max(xa, area_x0_) + 3, y + (lane_h_ - fs) * 0.5f, col32(fc, 200), name);
        // Lanes of the fiber, as many as the packed row has (its height).
        const size_t rows = g.row_lanes[r.track];
        size_t drawn = 0;
        float ly = y;
        for (size_t d = 0; d < t.lanes().size() && drawn < rows; ++d, ++drawn, ly += lane_h_) {
            draw_lane(dl, t.lanes()[d], ti, int32_t(d), ly);
            draw_open_zones(dl, ti, int(d), ly);
        }
        for (size_t d = t.lanes().size(); drawn < rows && !t.open_zones().empty() && d <= t.open_zones().back().depth;
             ++d, ++drawn, ly += lane_h_)
            draw_open_zones(dl, ti, int(d), ly);
        for (size_t o = 0; o < t.overflow_lanes().size() && drawn < rows; ++o, ++drawn, ly += lane_h_)
            draw_lane(dl, t.overflow_lanes()[o], ti, -1 - int32_t(o), ly);
        if (hover_.kind == Hover::Kind::None && in_rect(mp, xa, y, xb, y + r.h)) {
            hover_.kind = Hover::Kind::TrackLabel;
            hover_.track = ti;
            hover_.stream = r.stream;
            hover_.t0 = sat_add(b, off);
            hover_.t1 = sat_add(e, off);
        }
    }
}

void Timeline::draw_fiber_group(ImDrawList* dl, const Row& r, float y) {
    GroupState& g = groups_[r.stream];
    if (r.track >= g.fiber_groups.size()) return;
    const GroupState::FiberGroup& fg = g.fiber_groups[r.track];
    const Stream& s = m_.stream(r.stream);
    const float x1 = area_x0_ + area_w_;
    dl->AddRectFilled(ImVec2(area_x0_, y), ImVec2(x1, y + r.h), IM_COL32(60, 90, 140, 14));
    dl->AddLine(ImVec2(area_x0_, y + r.h - 1), ImVec2(x1, y + r.h - 1), IM_COL32(255, 255, 255, 14));
    if (fg.step_t.empty() || fg.peak == 0) return;
    const int64_t off = s.display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    // Per pixel column, the most fibers alive at once inside it (the step function's maximum over the column).
    const int ncol = std::max(1, static_cast<int>(std::ceil(area_w_)));
    std::vector<uint32_t> col(static_cast<size_t>(ncol), 0);
    auto col_of = [&](int64_t t) {
        return std::clamp(static_cast<int>(std::floor(x_of(sat_add(t, off)) - area_x0_)), 0, ncol - 1);
    };
    size_t i = static_cast<size_t>(std::upper_bound(fg.step_t.begin(), fg.step_t.end(), l0) - fg.step_t.begin());
    uint32_t cur = i > 0 ? fg.step_n[i - 1] : 0;
    int c = 0;
    for (; i < fg.step_t.size() && fg.step_t[i] <= l1; ++i) {
        const int ci = col_of(fg.step_t[i]);
        for (; c < ci; ++c) col[size_t(c)] = std::max(col[size_t(c)], cur);
        c = ci;
        col[size_t(ci)] = std::max(col[size_t(ci)], cur);  // (before the step, inside the column)
        cur = fg.step_n[i];
        col[size_t(ci)] = std::max(col[size_t(ci)], cur);
    }
    for (; c < ncol; ++c) col[size_t(c)] = std::max(col[size_t(c)], cur);
    const uint32_t rgb = hash_color(name_hash(fg.key), 0.45, 0.85);
    const ImU32 fill = col32(rgb, 170);
    const float h = r.h - 3, yb = y + r.h - 1;
    for (int a = 0; a < ncol;) {
        int b = a + 1;
        while (b < ncol && col[size_t(b)] == col[size_t(a)]) ++b;
        if (col[size_t(a)] > 0) {
            const float bh = std::max(1.5f, h * float(col[size_t(a)]) / float(fg.peak));
            dl->AddRectFilled(ImVec2(area_x0_ + float(a), yb - bh), ImVec2(area_x0_ + float(b), yb), fill);
        }
        a = b;
    }
    const ImVec2 mp(mouse_x_, mouse_y_);
    if (hover_.kind == Hover::Kind::None && in_rect(mp, area_x0_, y, x1, y + r.h)) {
        const int64_t t = t_of(mp.x);
        const int64_t tl = sat_sub(t, off);
        const size_t k =
            static_cast<size_t>(std::upper_bound(fg.step_t.begin(), fg.step_t.end(), tl) - fg.step_t.begin());
        hover_.kind = Hover::Kind::FiberGroup;
        hover_.stream = r.stream;
        hover_.index = r.track;
        hover_.t0 = hover_.t1 = t;
        hover_.count = k > 0 ? fg.step_n[k - 1] : 0;
    }
}

void Timeline::draw_thread_group(ImDrawList* dl, const Row& r, float y) {
    GroupState& g = groups_[r.stream];
    if (r.track >= g.thread_groups.size()) return;
    const GroupState::ThreadGroup& tg = g.thread_groups[r.track];
    const Stream& s = m_.stream(r.stream);
    const float x1 = area_x0_ + area_w_;
    dl->AddRectFilled(ImVec2(area_x0_, y), ImVec2(x1, y + r.h), IM_COL32(255, 255, 255, 10));
    dl->AddLine(ImVec2(area_x0_, y + r.h - 1), ImVec2(x1, y + r.h - 1), IM_COL32(255, 255, 255, 14));
    const int64_t off = s.display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    // Per pixel column, how many of the group's threads are busy in it (a zone at depth 0, a run of merged ones, or
    // an open zone at depth 0), and the highest severity among those zones (merged runs: theirs).
    const int ncol = std::max(1, static_cast<int>(std::ceil(area_w_)));
    std::vector<uint32_t> col(static_cast<size_t>(ncol), 0);
    std::vector<proto::Severity> sev(static_cast<size_t>(ncol), proto::Severity::Info);
    auto col_of = [&](int64_t t) {
        return std::clamp(static_cast<int>(std::floor(x_of(sat_add(t, off)) - area_x0_)), 0, ncol - 1);
    };
    const int64_t lod = std::max<int64_t>(1, sat_llround(npp_ * 2));
    uint32_t threads = 0;
    for (uint32_t ti : tg.members) {
        if (ti >= m_.tracks().size() || track_filtered(ti)) continue;
        ++threads;
        // Only threads laid out (on their rows or on this header) can be busy in the view: idle ones
        // (hide_idle_tracks) have nothing in it. (Thread churn can make a group of many thousand threads.)
        if (geom_[ti].frame != layout_gen_) continue;
        const Track& t = m_.track(ti);
        // Items come in time order and do not overlap: a column up to `last` was counted for this thread already.
        int last = -1;
        auto mark = [&](int64_t b, int64_t e, proto::Severity sv) {
            if (e < l0 || b > l1) return;
            const int ca = col_of(b), cb = col_of(e);
            for (int c = std::max(ca, last + 1); c <= cb; ++c) ++col[size_t(c)];
            if (is_problem(sv))
                for (int c = ca; c <= cb; ++c) sev[size_t(c)] = max_severity(sev[size_t(c)], sv);
            last = std::max(last, cb);
        };
        if (!t.lanes().empty())
            t.lanes()[0].for_each_lod(
                l0, l1, lod, [&](const LodItem& it) { mark(it.begin, it.end, severity_of_byte(it.max_severity)); });
        const auto& oz = t.open_zones();
        if (!oz.empty() && oz.front().depth == 0)
            mark(oz.front().begin, sat_sub(stream_now(s), off), oz.front().severity());
    }
    if (threads == 0) return;
    const uint32_t rgb = 0x8CA6C8;  // (neutral: not to be taken for a warning or error colour)
    const float h = r.h - 3, yb = y + r.h - 1;
    for (int a = 0; a < ncol;) {
        int b = a + 1;
        while (b < ncol && col[size_t(b)] == col[size_t(a)] && sev[size_t(b)] == sev[size_t(a)]) ++b;
        if (col[size_t(a)] > 0) {
            const float bh = std::max(1.5f, h * float(std::min(col[size_t(a)], threads)) / float(threads));
            const proto::Severity sv = sev[size_t(a)];
            dl->AddRectFilled(ImVec2(area_x0_ + float(a), yb - bh), ImVec2(area_x0_ + float(b), yb),
                              is_problem(sv) ? col32(severity_rgb(sv)) : col32(rgb, 170));
        }
        a = b;
    }
    const ImVec2 mp(mouse_x_, mouse_y_);
    if (hover_.kind == Hover::Kind::None && in_rect(mp, area_x0_, y, x1, y + r.h)) {
        const int c = std::clamp(static_cast<int>(std::floor(mp.x - area_x0_)), 0, ncol - 1);
        hover_.kind = Hover::Kind::ThreadGroup;
        hover_.stream = r.stream;
        hover_.index = r.track;
        hover_.t0 = hover_.t1 = t_of(mp.x);
        hover_.count = col[size_t(c)];
        hover_.v_max = threads;  // (threads counted)
        hover_.severity = sev[size_t(c)];
    }
}

const char* Timeline::system_counter_help(std::string_view name) {
    // Names as src/client/metrics.cpp records them (Windows and Linux sets). All but sys.machine.* count the
    // traced process alone (all its threads); each text says so first.
    struct Help {
        std::string_view name;
        const char* text;
    };
    static constexpr Help kHelp[] = {
        {"sys.mem.working_set MiB",
         "This process only; the whole machine is sys.machine.mem.used. Working set: physical memory (RAM) the "
         "process has mapped, shared pages (DLLs, mapped files) included. Drops when Windows trims the working "
         "set, also when the process frees nothing."},
        {"sys.mem.private MiB",
         "This process only. Private bytes (commit charge): memory committed for the process alone (heap, stacks, "
         "private allocations), in RAM or in the page file. Steady growth hints at a leak."},
        {"sys.mem.rss MiB",
         "This process only; the whole machine is sys.machine.mem.used. Resident set size: physical memory (RAM) "
         "the process has mapped, file-backed pages (executable, libraries, mapped files) and shared memory "
         "included."},
        {"sys.mem.anon MiB",
         "This process only. Anonymous resident memory: heap, stacks and other private allocations held in RAM "
         "(resident minus file-backed and shared pages). Steady growth hints at a leak."},
        {"sys.cpu %",
         "This process only (all its threads); the whole machine is sys.machine.cpu. CPU time (user + kernel) per "
         "wall time, averaged over the interval ending at the sample: 100 = one core busy, 400 = four cores. "
         "Windows counts CPU time in clock-tick steps (15.6 ms per thread), so short intervals read coarse."},
        {"sys.cpu.kernel %",
         "This process only. The part of sys.cpu spent in the kernel on behalf of the process: system calls, page "
         "faults, I/O. 100 = one core."},
        {"sys.machine.cpu %",
         "Whole machine: CPU time of all processes (and the kernel) on all cores, not idle, per wall time, averaged "
         "over the interval ending at the sample. Same scale as sys.cpu: 100 = one core busy, so a machine with "
         "8 logical cores tops out at 800. The difference to sys.cpu is the load of everything else on the "
         "machine. Linux leaves out I/O wait and steal time (a hypervisor ran another VM)."},
        {"sys.machine.mem.used MiB",
         "Whole machine: physical memory (RAM) in use by all processes and the kernel, i.e. installed RAM minus "
         "what is available for new allocations without swapping or paging. Available counts the file cache that "
         "can be dropped, so reading large files hardly raises it. Windows: total minus Task Manager's "
         "Available (= its In use plus Modified). Linux: MemTotal minus MemAvailable, as the used column of "
         "free. Near the installed RAM: the machine pages or swaps."},
        {"sys.page_faults /s",
         "This process only (all its threads). Page faults per second, soft / minor (page already in RAM, only "
         "mapped in) and hard / major (read from disk). Bursts follow memory touched for the first time, e.g. "
         "after large allocations."},
        {"sys.page_faults.major /s",
         "This process only (all its threads). Major page faults per second: the page had to be read from disk "
         "(swap or a mapped file). Each one waits for I/O; sustained values mean memory pressure or cold file "
         "mappings."},
        {"sys.ctx_switches.voluntary /s",
         "This process only, summed over all its threads. Voluntary context switches per second: a thread blocked "
         "(lock, condition variable, I/O, sleep) and gave up the CPU."},
        {"sys.ctx_switches.involuntary /s",
         "This process only, summed over all its threads. Involuntary context switches per second: the scheduler "
         "preempted a running thread (time slice used up, or a higher-priority thread became ready). High values: "
         "more runnable threads than free cores."},
        {"sys.threads", "This process only. Number of threads of the process."},
        {"sys.handles",
         "This process only. Open kernel handles of the process: files, events, mutexes, threads, registry keys, "
         "sockets ... Steady growth hints at a handle leak."},
        {"sys.io.read MiB/s",
         "This process only. Bytes read per second. Windows: file, device and network I/O. Linux: all read() "
         "style calls, sockets and pipes included, also when served from the page cache (not only disk reads)."},
        {"sys.io.write MiB/s",
         "This process only. Bytes written per second. Windows: file, device and network I/O. Linux: all write() "
         "style calls, sockets and pipes included, also when they only reach the page cache (not only disk "
         "writes)."},
    };
    for (const Help& h : kHelp)
        if (h.name == name) return h.text;
    return nullptr;
}

double Timeline::system_counter_ceiling(std::string_view name, const StreamInfo& info) {
    if (name == "sys.machine.mem.used MiB") return static_cast<double>(info.system_number("ram_bytes")) / 1048576.0;
    if (name == "sys.machine.cpu %") return static_cast<double>(info.system_number("logical_cpus")) * 100.0;
    return 0;
}

std::string Timeline::system_summary(const StreamInfo& info) {
    if (info.system.empty()) return {};
    std::string out;
    auto line = [&](const std::string& l) {
        if (l.empty()) return;
        if (!out.empty()) out += '\n';
        out += l;
    };
    std::string os(info.system_value("os"));
    if (const std::string_view a = info.system_value("arch"); !a.empty())
        os += (os.empty() ? "" : ", ") + std::string(a);
    line(os);
    std::string cpu(info.system_value("cpu"));
    if (const uint64_t n = info.system_number("logical_cpus"))
        cpu += (cpu.empty() ? "" : ", ") + std::to_string(n) + " logical CPU" + (n == 1 ? "" : "s");
    line(cpu);
    std::string mem;
    if (const uint64_t ram = info.system_number("ram_bytes")) {
        char buf[48];
        std::snprintf(buf, sizeof buf, "%.1f GiB RAM", static_cast<double>(ram) / (1024.0 * 1024.0 * 1024.0));
        mem = buf;
    }
    // Only unusual page sizes are worth a mention (4 KiB is the default on x86-64 and most ARM64 systems).
    if (const uint64_t ps = info.system_number("page_size"); ps && ps != 4096)
        mem += (mem.empty() ? "" : ", ") + std::to_string(ps / 1024) + " KiB pages";
    line(mem);
    for (const auto& [k, v] : info.system)
        if (k != "os" && k != "arch" && k != "cpu" && k != "logical_cpus" && k != "ram_bytes" && k != "page_size")
            line(k + ": " + v);
    return out;
}

void Timeline::draw_counter(ImDrawList* dl, const Row& r, float y) {
    const Stream& s = m_.stream(r.stream);
    const CounterSeries& c = s.counters()[r.track];
    const int64_t off = s.display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    struct B {
        int64_t t0, t1;
        double mn, mx, first, last;
        uint64_t n;
    };
    std::vector<B> bs;
    bs.reserve(static_cast<size_t>(area_w_ / 2) + 4);
    c.for_each_lod(l0, l1, std::max<int64_t>(1, sat_llround(npp_ * 2)),
                   [&](int64_t tf, int64_t tt, double mn, double mx, double first, double last, uint64_t n) {
                       bs.push_back(B{tf, tt, mn, mx, first, last, n});
                   });
    const float fs = ImGui::GetFontSize();
    const float x1 = area_x0_ + area_w_;
    dl->AddLine(ImVec2(area_x0_, y + r.h - 1), ImVec2(x1, y + r.h - 1), IM_COL32(255, 255, 255, 14));
    if (bs.empty()) return;
    // Fixed scale from 0 to the highest value of the whole series (lowest, if below 0), not just the part in view:
    // panning and zooming must not rescale the plot. The values in view are folded in too (samples not summarized
    // yet). Only finite values count: a single +-inf (log(0)) or NaN sample must not blank or flatten the plot.
    // Non-finite values are drawn at the edges (NaN at the bottom); the scale math cannot overflow even for
    // extremes like +-1.7e308.
    double vmin = 0, vmax = 0;
    auto fold = [&](double v) {
        if (!std::isfinite(v)) return;
        vmin = std::min(vmin, v);
        vmax = std::max(vmax, v);
    };
    fold(c.min_value());
    fold(c.max_value());
    // A whole-machine metric scales to the machine's capacity (installed RAM, all cores), higher values still fit.
    if (is_system_counter(m_.str(c.name))) fold(system_counter_ceiling(m_.str(c.name), s.info));
    for (const B& b : bs)
        for (double v : {b.mn, b.mx, b.first, b.last}) fold(v);
    if (!(vmax > vmin)) vmax = 1;  // all zero (or nothing finite)
    const double half_span = vmax * 0.5 - vmin * 0.5;
    const float py0 = y + 4, py1 = y + r.h - 4;
    auto vy = [&](double v) {
        double f = 0;
        if (v >= vmax) f = 1;
        else if (v > vmin) f = (v * 0.5 - vmin * 0.5) / half_span;  // (NaN and v <= vmin: 0)
        return py1 - float(f) * (py1 - py0);
    };
    const uint32_t rgb = hash_color(name_hash(m_.str(c.name)) ^ 0x1234, 0.55, 0.95);
    const ImU32 line = col32(rgb), fill = col32(rgb, 45);
    const int64_t end_t = stream_now(s);
    const ImVec2 mp(mouse_x_, mouse_y_);
    for (size_t i = 0; i < bs.size(); ++i) {
        const B& b = bs[i];
        const float xa = x_of(sat_add(b.t0, off));
        const float xb = std::max(x_of(sat_add(b.t1, off)), xa + 1);
        // cppcheck-suppress containerOutOfBounds ; bs[i + 1] only when i + 1 < bs.size()
        const float xn = i + 1 < bs.size() ? x_of(sat_add(bs[i + 1].t0, off)) : std::max(xb, x_of(end_t));
        // Area under the step line, min/max bar for the bucket, step to the next bucket.
        dl->AddRectFilled(ImVec2(xb, vy(b.last)), ImVec2(std::max(xn, xb), py1), fill);
        if (b.n > 1 || b.mx != b.mn) dl->AddRectFilled(ImVec2(xa, vy(b.mx)), ImVec2(xb, vy(b.mn) + 1), line);
        dl->AddLine(ImVec2(xa, vy(b.first)), ImVec2(xa, vy(b.first)), line);
        dl->AddLine(ImVec2(xb, vy(b.last)), ImVec2(xn, vy(b.last)), line, 1.5f);
        if (i + 1 < bs.size()) dl->AddLine(ImVec2(xn, vy(b.last)), ImVec2(xn, vy(bs[i + 1].first)), line, 1.5f);
        if (mp.y >= y && mp.y < y + r.h && mp.x >= xa && mp.x < std::max(xn, xa + 1)) {
            hover_ = Hover{};
            hover_.kind = Hover::Kind::Counter;
            hover_.stream = r.stream;
            hover_.index = r.track;
            hover_.v_min = b.mn;
            hover_.v_max = b.mx;
            hover_.v_last = b.last;
            hover_.count = b.n;
            hover_.t0 = sat_add(b.t0, off);
            hover_.t1 = sat_add(b.t1, off);
            dl->AddCircleFilled(ImVec2(mp.x, vy(b.last)), 3.5f, IM_COL32(255, 255, 255, 230));
        }
        ++stats_.items;
    }
    text_at(dl, area_x0_ + 4, py0 - 2, kDimText, format_value(vmax));
    text_at(dl, area_x0_ + 4, py1 - fs + 2, kDimText, format_value(vmin));
}

void Timeline::draw_track_shading(ImDrawList* dl, uint32_t ti, float y0, float y1) {
    const Track& t = m_.track(ti);
    const Stream& s = m_.stream(t.stream);
    if (t.tier_coverage().empty() && t.dropped().empty() && s.evicted_low_before() == kTimeMin) return;
    const float fs = ImGui::GetFontSize();
    const float ax1 = area_x0_ + area_w_;
    const ImVec2 mp(mouse_x_, mouse_y_);
    const bool mouse_on_header = mp.y >= y0 && mp.y < y0 + header_h_;
    auto xr = [&](int64_t a, int64_t b, float& xa, float& xb) {
        xa = a == kTimeMin ? area_x0_ - 5 : x_of(s.to_timeline(a));
        xb = b == kTimeMax ? ax1 + 5 : x_of(s.to_timeline(b));
        return xb >= area_x0_ && xa <= ax1;
    };
    for (const TierRange& tr : t.tier_coverage()) {
        if (tr.min_level == 0) continue;
        float xa, xb;
        if (!xr(tr.t_first, tr.t_last, xa, xb)) continue;
        dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), IM_COL32(255, 190, 0, 16));
        // Sparse diagonal hatching.
        for (float x = std::max(xa, area_x0_) - std::fmod(std::max(xa, area_x0_), 14.0f); x < std::min(xb, ax1);
             x += 14.0f)
            dl->AddLine(ImVec2(x, y0 + header_h_), ImVec2(x + 6, y0 + header_h_ - 6), IM_COL32(255, 190, 0, 70));
        char label[96];
        std::snprintf(label, sizeof(label), "%s+ only", level_name(tr.min_level));
        const float tw = ImGui::CalcTextSize(label).x;
        if (std::min(xb, ax1) - std::max(xa, area_x0_) > tw + 16) {
            const float tx = std::min(xb, ax1) - tw - 8, ty = y0 + (header_h_ - fs) * 0.5f;
            dl->AddRectFilled(ImVec2(tx - 4, y0 + 1), ImVec2(tx + tw + 4, y0 + header_h_ - 1),
                              IM_COL32(60, 45, 10, 230), 3);
            text_at(dl, tx, ty, IM_COL32(255, 200, 80, 255), label);
        }
        if (mouse_on_header && mp.x >= xa && mp.x < xb && hover_.kind == Hover::Kind::None) {
            hover_.kind = Hover::Kind::Shading;
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "Reduced detail (tier %u): only %s+ events were retained here.\n%s records did not qualify "
                          "for any tier.",
                          unsigned(tr.tier), level_name(tr.min_level), format_count(tr.discarded).c_str());
            hover_.text = buf;
        }
    }
    // Dropped ranges: sorted, disjoint (TraceModel merges them), so only those in view are visited, and ranges
    // closer than a few pixels are drawn as one - the cost is bounded by pixels, not by the Dropped history.
    const auto& drops = t.dropped();
    const int64_t lv0 = s.to_local(start_), lv1 = s.to_local(view_end());
    size_t di = static_cast<size_t>(std::partition_point(drops.begin(), drops.end(),
                                                         [&](const DroppedRange& d) {
                                                             return d.t_from == kTimeMin ||
                                                                    d.t_to < lv0;  // the unknown range sorts first
                                                         }) -
                                    drops.begin());
    while (di < drops.size()) {
        DroppedRange d = drops[di++];
        if (d.t_from > lv1) break;
        float xa, xb;
        if (!xr(d.t_from, d.t_to, xa, xb)) continue;
        while (di < drops.size() && drops[di].t_from <= lv1) {
            float na, nb;
            xr(drops[di].t_from, drops[di].t_to, na, nb);
            if (na > std::max(xb, xa + 2) + 3) break;
            d.t_to = std::max(d.t_to, drops[di].t_to);
            d.count += drops[di].count;
            xb = std::max(xb, nb);
            ++di;
        }
        xb = std::max(xb, xa + 2);
        dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), IM_COL32(255, 40, 40, 50));
        dl->AddLine(ImVec2(xa, y0), ImVec2(xa, y1), IM_COL32(255, 70, 70, 200));
        dl->AddLine(ImVec2(xb, y0), ImVec2(xb, y1), IM_COL32(255, 70, 70, 200));
        const std::string label = "dropped " + format_count(d.count);
        const float tw = ImGui::CalcTextSize(label.c_str()).x;
        if (xb - xa > tw + 10) {
            const float tx = std::max(xa, area_x0_) + 5;
            dl->AddRectFilled(ImVec2(tx - 3, y0 + 1), ImVec2(tx + tw + 3, y0 + header_h_ - 1),
                              IM_COL32(70, 15, 15, 230), 3);
            text_at(dl, tx, y0 + (header_h_ - fs) * 0.5f, IM_COL32(255, 130, 130, 255), label);
        }
        if (mp.y >= y0 && mp.y < y1 && mp.x >= xa && mp.x < xb &&
            (hover_.kind == Hover::Kind::None || mouse_on_header)) {
            hover_ = Hover{};
            hover_.kind = Hover::Kind::Shading;
            hover_.text = "The producer dropped " + format_count(d.count) +
                          " records of this thread here (consumer too slow or buffer recycled before streaming).";
        }
    }
    draw_evicted_shading(dl, s, y0, y1, true);
}

void Timeline::draw_evicted_shading(ImDrawList* dl, const Stream& s, float y0, float y1, bool labels) {
    if (s.evicted_low_before() == kTimeMin) return;
    const float fs = ImGui::GetFontSize();
    const float ax1 = area_x0_ + area_w_;
    const float xh = s.evicted_before() == kTimeMin ? area_x0_ - 5 : x_of(s.to_timeline(s.evicted_before()));
    const float xl = x_of(s.to_timeline(s.evicted_low_before()));
    if (xl < area_x0_ && xh < area_x0_) return;  // all of it left of the view
    const ImVec2 mp(mouse_x_, mouse_y_);
    // Tooltips on the header band only (where the labels are), as for the tier shading: elsewhere a hover would keep
    // a click on empty space from clearing the selection.
    const bool mouse_in = labels && mp.y >= y0 && mp.y < std::min(y1, y0 + header_h_) && mp.x >= area_x0_ &&
                          mp.x < ax1 && hover_.kind == Hover::Kind::None;
    const float ly = y0 + (std::min(header_h_, y1 - y0) - fs) * 0.5f;
    // The long text if it fits, else the short one.
    auto label = [&](float xa, float xb, const std::string& text, size_t short_len, ImU32 bg, ImU32 fg) {
        if (!labels) return;
        xa = std::max(xa, area_x0_);
        xb = std::min(xb, ax1);
        std::string t = text;
        float tw = ImGui::CalcTextSize(t.c_str()).x;
        if (xb - xa < tw + 16) {
            t.resize(short_len);
            tw = ImGui::CalcTextSize(t.c_str()).x;
            if (xb - xa < tw + 16) return;
        }
        const float tx = xb - tw - 8;
        dl->AddRectFilled(ImVec2(tx - 4, y0 + 1), ImVec2(tx + tw + 4, y0 + header_h_ - 1), bg, 3);
        text_at(dl, tx, ly, fg, t);
    };
    // Below the threshold level only: what ended before the low horizon was evicted.
    if (xl > xh) {
        const float xa = std::max(xh, area_x0_), xb = std::min(xl, ax1);
        dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), IM_COL32(150, 150, 160, 22));
        for (float x = xa - std::fmod(xa, 14.0f); x < xb; x += 14.0f)
            dl->AddLine(ImVec2(std::max(x, xa), y0 + header_h_), ImVec2(std::min(x + 6, xb), y0 + header_h_ - 6),
                        IM_COL32(170, 170, 180, 70));
        if (xl <= ax1) dl->AddLine(ImVec2(xl, y0), ImVec2(xl, y1), IM_COL32(170, 170, 180, 110));
        const std::string only = std::string(level_name(s.evicted_low_level())) + "+ only";
        label(xa, xb, only + " (memory budget)", only.size(), IM_COL32(45, 45, 52, 230), IM_COL32(200, 200, 210, 255));
        if (mouse_in && mp.x >= xh && mp.x < xl) {
            hover_.kind = Hover::Kind::Shading;
            hover_.text =
                std::string("Reduced by the viewer's memory budget: before here, zones and messages below ") +
                level_name(s.evicted_low_level()) +
                " were evicted (the same time on every track).\nRaise the budget in View > Settings to keep more.";
        }
    }
    // Everything: what ended before the horizon was evicted (zones that began earlier but ended later stay).
    if (s.evicted_before() != kTimeMin && xh >= area_x0_) {
        const float xb = std::min(xh, ax1);
        dl->AddRectFilled(ImVec2(area_x0_, y0), ImVec2(xb, y1), IM_COL32(0, 0, 0, 90));
        for (float x = area_x0_ - std::fmod(area_x0_, 10.0f); x < xb; x += 10.0f)
            dl->AddLine(ImVec2(std::max(x, area_x0_), y0 + header_h_), ImVec2(std::min(x + 6, xb), y0 + header_h_ - 6),
                        IM_COL32(150, 150, 160, 90));
        if (xh <= ax1) dl->AddLine(ImVec2(xh, y0), ImVec2(xh, y1), IM_COL32(200, 200, 210, 170));
        label(area_x0_, xb, "evicted (memory budget)", 7, IM_COL32(35, 35, 40, 235), IM_COL32(210, 210, 220, 255));
        if (mouse_in && mp.x < xh) {
            hover_.kind = Hover::Kind::Shading;
            hover_.text =
                "Evicted by the viewer's memory budget: what ended before here is no longer held\n"
                "(the same time on every track; the newest data is kept).\n"
                "Raise the budget in View > Settings to keep more.";
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Flows
// ---------------------------------------------------------------------------------------------------------------
bool Timeline::row_y_for(uint32_t track, int depth, int32_t lane, float content_top, float& y) const {
    TrackGeom g;
    if (!geom_of(track, g)) return false;
    y = content_top + g.header_y;
    if (g.collapsed) return true;
    if (lane < 0 && lane != ZoneRef::kOpenLane) {
        // A zone in an overflow row (PROTOCOL 5.4 binds flows to those too).
        uint32_t row = 0;
        if (overflow_row_of(track, g, uint64_t(-1 - int64_t(lane)), row))
            y = content_top + g.lanes_y + lane_h_ * float(row) + lane_h_ * 0.5f;
        return true;
    }
    if (depth >= 0 && depth < int(g.lanes) && depth != proto::kFlowDepthInnermost)
        y = content_top + g.lanes_y + lane_h_ * float(depth) + lane_h_ * 0.5f;
    return true;
}

bool Timeline::overflow_row_of(uint32_t track, const TrackGeom& g, uint64_t oi, uint32_t& row) const {
    // The rows below the depth rows, as build_layout (thread tracks: g.lanes depth rows, then g.overflow rows) and
    // draw_fiber_row (fibers: depth rows, open-zone rows, then overflow rows inside the packed row of g.lanes rows)
    // lay them out.
    if (g.collapsed || track >= m_.tracks().size()) return false;
    const Track& t = m_.track(track);
    uint64_t r = 0;
    if (t.is_fiber()) {
        size_t base = t.lanes().size();
        if (!t.open_zones().empty()) base = std::max<size_t>(base, size_t(t.open_zones().back().depth) + 1);
        r = uint64_t(base) + oi;
        if (r >= g.lanes) return false;
    } else {
        if (oi >= g.overflow) return false;
        r = uint64_t(g.lanes) + oi;
    }
    row = static_cast<uint32_t>(r);
    return true;
}

std::vector<Timeline::FlowAnchor> Timeline::flow_anchors(uint64_t id) const {
    std::vector<FlowAnchor> out;
    auto it = chain_cache_.find(id);
    if (it == chain_cache_.end()) return out;
    for (const ChainPoint& p : it->second.pts) {
        if (p.stream >= m_.streams().size()) continue;
        FlowAnchor a;
        if (!row_y_for(p.track, int(p.depth), p.lane, content_top_screen_, a.pos.y)) continue;
        a.pos.x = x_of(sat_add(p.t, m_.stream(p.stream).display_offset()));
        a.bound = p.bound;
        out.push_back(a);
    }
    return out;
}

const Timeline::ChainCache* Timeline::chain_of(uint64_t id, uint64_t now) {
    constexpr uint64_t kFrameBuildBudgetNs = 4000000;  // new / refreshed chains per frame; the rest follow next frames
    auto it = chain_cache_.find(id);
    ChainCache* c = it == chain_cache_.end() ? nullptr : &it->second;
    const uint32_t size = m_.flow_chain_size(id);
    if (c) {
        c->used_frame = frame_;
        // Bindings are lazy: zones merged after the chain was built (a file still loading, the last data of a
        // live source, late zones) can bind its points, so any data change makes it stale - rebuilt at a bounded
        // rate below, and once more after the data stops changing.
        const bool stale =
            c->size_seen != size || c->offsets_sig != chain_offsets_sig_ || c->data_gen != m_.data_generation();
        if (!stale || now - c->built_ns < std::max<uint64_t>(250000000ull, c->cost_ns * 20) ||
            chain_build_ns_ >= kFrameBuildBudgetNs)
            return c;
    } else {
        if (chain_build_ns_ >= kFrameBuildBudgetNs || chain_cache_.size() >= 4096) return nullptr;
        c = &chain_cache_[id];
        c->used_frame = frame_;
    }
    const uint64_t t0 = monotonic_ns();
    const uint64_t data_gen = m_.data_generation();
    const std::vector<ResolvedFlowPoint> chain = m_.flow_chain(id, kMaxChainPoints);
    c->pts.clear();
    c->pts.reserve(chain.size());
    for (const ResolvedFlowPoint& p : chain) {
        ChainPoint q;
        const int64_t off = sat_sub(p.t_timeline, p.t_local);  // the stream's display offset at build time
        q.t = p.t_local;
        q.zb = sat_sub(p.zone_begin_timeline, off);
        q.ze = p.zone_end_timeline == kTimeMax ? kTimeMax : sat_sub(p.zone_end_timeline, off);
        q.track = p.track;
        q.stream = p.stream;
        q.lane = p.bound ? p.zone.lane : 0;
        q.depth = p.bound ? p.depth : proto::kFlowDepthInnermost;
        q.bound = p.bound;
        q.phase = p.phase;
        q.name = p.name;
        c->pts.push_back(q);
    }
    c->size_seen = size;
    c->offsets_sig = chain_offsets_sig_;
    c->data_gen = data_gen;
    c->built_ns = monotonic_ns();
    c->cost_ns = c->built_ns - t0;
    chain_build_ns_ += c->cost_ns;
    return c;
}

void Timeline::draw_flow_chain(ImDrawList* dl, uint64_t id, float content_top, bool highlight, bool emphasis) {
    const ChainCache* cc = chain_of(id, monotonic_ns());
    if (!cc || cc->pts.empty()) return;
    const std::vector<ChainPoint>& chain = cc->pts;
    // Only the emphasized flow (hovered in a panel or at a point in the timeline, or just shown) animates, in step
    // with the selection: its colour on the full brightness wave, and its width swelling with it (flow colours are
    // light already: brightness alone hardly shows on them). The other highlighted flows (the selection's or a
    // hovered zone's) stay steady.
    const uint32_t base_rgb = hash_color(id, 0.55, 1.0);
    uint32_t rgb = base_rgb;
    float th = highlight ? 2.2f : 1.2f;
    if (emphasis) {
        rgb = pulse_rgb(rgb, glow_);
        th = settings.animate_highlights ? 2.6f + 2.6f * glow_ : 3.5f;
    }
    const ImU32 col = col32(rgb, highlight ? 255 : 150);
    const float view_top = content_top + view_y0_, view_bottom = content_top + view_y1_;
    struct P {
        float x, y;
        bool ok, bound;
        uint8_t phase;
        uint8_t region;  // set_overlay_clip: the scrolled rows or the pinned band
        uint32_t name;
    };
    std::vector<P> pts;
    pts.reserve(std::min<size_t>(chain.size(), 1000));
    for (size_t i = 0; i < chain.size() && i < kMaxChainPoints; ++i) {
        const ChainPoint& p = chain[i];
        if (p.stream >= m_.streams().size()) continue;
        const int64_t off = m_.stream(p.stream).display_offset();
        P q{};
        q.ok = row_y_for(p.track, int(p.depth), p.lane, content_top, q.y);
        q.x = x_of(sat_add(p.t, off));
        q.bound = p.bound;
        q.phase = p.phase;
        q.region = static_cast<uint8_t>(q.ok ? overlay_region(p.track) : 1);
        q.name = p.name;
        pts.push_back(q);
        if (highlight && q.ok && p.bound) {
            const float xa = x_of(sat_add(p.zb, off));
            const float xb = p.ze == kTimeMax ? x_of(m_.timeline_now()) : x_of(sat_add(p.ze, off));
            const float hy = lane_h_ * 0.5f;
            set_overlay_clip(dl, q.region);
            dl->AddRect(ImVec2(xa - 1, q.y - hy), ImVec2(std::max(xb, xa + 2) + 1, q.y + hy), col, 0, 0,
                        emphasis ? 2.0f : 1.5f);
        }
    }
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        const P& a = pts[i];
        const P& b = pts[i + 1];
        if (!a.ok || !b.ok) continue;
        // Handles (hx, hy) at both ends: c1 = a + h, c2 = b - h. The curve's x is monotonic as long as
        // |hx| <= |dx| (x' at the midpoint is (dx - hx) * 1.5), so it never bends back in time. Shallow links get
        // horizontal handles (an S curve); steep ones blend toward a straight line (h = (dx, dy) / 3), which keeps
        // nearly vertical links from wobbling sideways.
        const float dx = b.x - a.x, dy = b.y - a.y, adx = std::fabs(dx);
        const float steep = std::clamp((std::fabs(dy) / std::max(adx, 1.0f) - 1.0f) / 3.0f, 0.0f, 1.0f);
        const float hs = std::min(std::clamp(adx * 0.4f, 15.0f, 120.0f), adx);
        const float hx = std::copysign(hs + (adx / 3.0f - hs) * steep, dx), hy = dy * steep / 3.0f;
        set_overlay_clip(dl, a.region | b.region);
        dl->AddBezierCubic(ImVec2(a.x, a.y), ImVec2(a.x + hx, a.y + hy), ImVec2(b.x - hx, b.y - hy), ImVec2(b.x, b.y),
                           col, th);
        // An emphasized link on screen keeps the window redrawing for the highlight animation.
        if (emphasis && std::max(a.x, b.x) >= area_x0_ && std::min(a.x, b.x) <= area_x0_ + area_w_ &&
            std::max(a.y, b.y) >= (band_tracks_ ? overlay_rects_[2][0].y : view_top) &&
            std::min(a.y, b.y) <= view_bottom)
            animated_ = true;
        // Arrow head pointing into the target along the curve's end tangent.
        const float s = emphasis ? 9.0f : highlight ? 7.0f : 5.0f;
        const float tl = std::sqrt(hx * hx + hy * hy);
        const float ux = tl > 1e-3f ? hx / tl : 1.0f, uy = tl > 1e-3f ? hy / tl : 0.0f;
        const float bx = b.x - ux * s, by = b.y - uy * s, w = s * 0.6f;
        dl->AddTriangleFilled(ImVec2(b.x, b.y), ImVec2(bx + uy * w, by - ux * w), ImVec2(bx - uy * w, by + ux * w),
                              col);
        ++stats_.flows;
    }
    constexpr float kHitR = 7.0f;  // a point (dot or arrow head) under the mouse emphasizes its flow next frame
    for (const P& p : pts) {
        if (!p.ok) continue;
        // (A point in the band takes the mouse over the band, one in the scrolled rows only below it.)
        const float dx = p.x - mouse_x_, dy = p.y - (p.region == 2 ? band_mouse_y_ : mouse_y_);
        if (dx * dx + dy * dy <= kHitR * kHitR) {
            arrow_hover_ = id;
            arrow_hover_set_ = true;
        }
        set_overlay_clip(dl, p.region);
        if (p.bound) dl->AddCircleFilled(ImVec2(p.x, p.y), emphasis ? 4.0f : highlight ? 3.0f : 2.0f, col);
        else dl->AddCircle(ImVec2(p.x, p.y), 4.0f, col, 0, 1.5f);  // no zone at this point
    }
    // Flow labels: queued, drawn by draw_flow_labels on top of the selection mark. The emphasized flow (hovered in a
    // panel or at a point, or just shown) has them even with the setting off, in its steady colour (the low end of
    // the pulse is too dark to read on the plate).
    if (settings.flow_labels || emphasis) {
        const ImU32 label_col = emphasis ? col32(base_rgb, 255) : col;
        for (const P& p : pts) {
            if (!p.ok || !p.name) continue;
            const float top = p.region == 2 ? overlay_rects_[2][0].y : view_top;
            const float bottom = p.region == 2 ? overlay_rects_[2][1].y : view_bottom;
            if (p.x < area_x0_ || p.x > area_x0_ + area_w_ || p.y < top || p.y > bottom) continue;
            if (flow_labels_.size() >= 4096) break;
            flow_labels_.push_back(
                FlowLabel{p.x, p.y, p.name, label_col, p.phase == uint8_t(proto::FlowPhase::End), highlight, p.region});
        }
    }
}

void Timeline::draw_flow_labels(ImDrawList* dl) {
    // The name of each point on a dark plate, in the flow's colour. A begin or step has it above the point, an end
    // below: the end of one flow and the begin of the next are often a few pixels apart in one zone ("resume" of a
    // coroutine, then "await").
    ImFont* font = ImGui::GetFont();
    const float fs = std::round(ImGui::GetFontSize() * 0.85f);
    for (const FlowLabel& l : flow_labels_) {
        const std::string_view s = one_line(m_.str(l.name));
        if (s.empty()) continue;
        const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, s.data(), s.data() + s.size());
        const float tx = l.x + 6, ty = l.below ? l.y + 4 : l.y - 4 - ts.y;
        set_overlay_clip(dl, l.region);
        const ImU32 plate = IM_COL32(16, 18, 24, l.highlight ? 225 : 170);
        dl->AddRectFilled(ImVec2(tx - 3, ty - 1), ImVec2(tx + ts.x + 3, ty + ts.y + 1), plate, 3.0f);
        dl->AddText(font, fs, ImVec2(tx, ty), l.col, s.data(), s.data() + s.size());
        ++stats_.flow_labels;
    }
    flow_labels_.clear();
}

void Timeline::draw_related(ImDrawList* dl, float content_top) {
    // Outlines (with a light fill, one color per direction) of every related zone in view, bounded per frame; then
    // the flow chains that connect them. Connected is drawn first, so preceding / following stay visible on top.
    const float hy = lane_h_ * 0.5f;
    const float xmin = area_x0_ - 2, xmax = area_x0_ + area_w_ + 2;
    size_t drawn = 0, chains = 0;
    for (int k : {2, 0, 1}) {
        if (!(related_mask_ & (1u << k)) || !related_[k].active) continue;
        const RelatedSearch& s = related_[k].cur;
        if (!(s.start() == selected_)) continue;
        const uint32_t rgb = related_rgb(RelatedDirection(k));
        const ImU32 col = col32(rgb, 235), fill = col32(rgb, 45);
        for (const RelatedZone& rz : s.zones()) {
            if (drawn >= 20000) break;
            if (rz.ref.track >= m_.tracks().size()) continue;
            const int64_t off = m_.stream(m_.track(rz.ref.track).stream).display_offset();
            const float xa = x_of(sat_add(rz.ref.begin, off));
            const float xb = rz.end == kTimeMax ? x_of(m_.timeline_now()) : x_of(sat_add(rz.end, off));
            if (xb < xmin || xa > xmax) continue;
            float y = 0;
            if (!row_y_for(rz.ref.track, int(rz.depth), rz.ref.lane, content_top, y)) continue;
            set_overlay_clip(dl, overlay_region(rz.ref.track));
            const ImVec2 a(xa - 1, y - hy), b(std::max(xb, xa + 2) + 1, y + hy);
            dl->AddRectFilled(a, b, fill);
            dl->AddRect(a, b, col, 0, 0, 2.0f);
            ++drawn;
        }
        for (size_t i = 0; i < s.flows().size() && chains < 128; ++i, ++chains)
            draw_flow_chain(dl, s.flows()[i], content_top, true);
    }
}

void Timeline::draw_fiber_links(ImDrawList* dl, float content_top, float clip_y0, float clip_y1) {
    // Sources: the selection, the zone hovered in the timeline and the zone hovered in a panel.
    ZoneRef src[3];
    int n = 0;
    auto add = [&](const ZoneRef& r) {
        if (!r.valid() || r.track >= m_.tracks().size()) return;
        for (int i = 0; i < n; ++i)
            if (src[i] == r) return;
        src[n++] = r;
    };
    add(selected_);
    if (hover_.kind == Hover::Kind::Zone) add(hover_.ref);
    if (panel_mark_ == PanelMark::Zone) add(panel_zone_);

    const float hy = lane_h_ * 0.5f;
    const float ax0 = area_x0_, ax1 = area_x0_ + area_w_;
    auto visible = [&](float xa, float xb, float y0, float y1) {
        return xb >= ax0 && xa <= ax1 && y1 >= clip_y0 && y0 <= clip_y1;
    };
    // A marked span: a white wash, a dark halo and an outline on the highlight wave from the slice's colour to white
    // (readable on zones of any colour, as the selection mark).
    auto mark = [&](float xa, float xb, float y0, float y1, uint32_t rgb) {
        if (xb - xa < 3) {
            const float c = (xa + xb) * 0.5f;
            xa = c - 1.5f;
            xb = c + 1.5f;
        }
        // (Outside the span: a zone filling it exactly keeps its own border visible inside the mark.)
        dl->AddRectFilled(ImVec2(xa, y0), ImVec2(xb, y1), IM_COL32(255, 255, 255, 55));
        dl->AddRect(ImVec2(xa - 3, y0 - 3), ImVec2(xb + 3, y1 + 3), IM_COL32(0, 0, 0, 190), 0, 0, 2.0f);
        dl->AddRect(ImVec2(xa - 1.5f, y0 - 1.5f), ImVec2(xb + 1.5f, y1 + 1.5f),
                    col32(pulse_rgb(mix_rgb(rgb, 0xffffff, 0.45f), glow_, rgb)), 0, 0, 2.0f);
        if (visible(xa, xb, y0, y1)) animated_ = true;
        ++stats_.fiber_marks;
    };
    // Dashed connectors at both ends of a span, between two row bands [a0, a1] and [b0, b1] (screen y).
    auto connect = [&](float xa, float xb, float a0, float a1, float b0, float b1, uint32_t rgb) {
        float y0 = a1, y1 = b0;  // a above b
        if (b1 <= a0) {
            y0 = b1;
            y1 = a0;
        } else if (b0 < a1) {
            return;  // the rows overlap: nothing to join
        }
        const ImU32 c = col32(mix_rgb(rgb, 0xffffff, 0.5f), 170);
        dashed_vline(dl, xa, y0, y1, c);
        if (xb - xa >= 3) dashed_vline(dl, xb, y0, y1, c);
        ++stats_.fiber_links;
    };

    for (int i = 0; i < n; ++i) {
        const ZoneRef& ref = src[i];
        const Zone* zp = m_.resolve(ref);
        if (!zp) continue;
        const Zone z = *zp;
        const Track& t = m_.track(ref.track);
        const Stream& s = m_.stream(t.stream);
        const int64_t zb = z.begin, ze = z.end == kTimeMax ? s.to_local(stream_now(s)) : z.end;
        float zy = 0;  // centre of the source zone's row (its track header when that row is not shown)
        if (!row_y_for(ref.track, int(z.depth), ref.lane, content_top, zy)) continue;
        const int zr = overlay_region(ref.track);

        if (z.flags & zflags::FiberSlice) {
            // A slice: its time span on the fiber's rows (one row when the fiber's group is collapsed).
            const uint32_t f = z.loc;
            if (f >= m_.tracks().size() || m_.track(f).stream != t.stream) continue;
            TrackGeom g;
            if (!geom_of(f, g)) continue;
            const float fy0 = content_top + (g.collapsed ? g.header_y - hy : g.lanes_y);
            const float fy1 = g.collapsed ? fy0 + lane_h_ : fy0 + lane_h_ * float(std::max(1u, g.lanes));
            const float xa = x_of(s.to_timeline(zb)), xb = std::max(x_of(s.to_timeline(ze)), xa + 1);
            if (xb < ax0 - 2 || xa > ax1 + 2) continue;
            const uint32_t rgb = m_.zone_color(z);
            const int fr = overlay_region(f);
            set_overlay_clip(dl, fr);
            mark(xa, xb, fy0 + 1, fy1 - 1, rgb);
            set_overlay_clip(dl, zr | fr);
            connect(xa, xb, zy - hy, zy + hy, fy0, fy1, rgb);
            continue;
        }
        if (!t.is_fiber()) continue;
        // A fiber zone: the slices of its fiber drawn in this frame, where they overlap it (several when it stays
        // open across a suspension); connectors only for a few, so a long zone (a coroutine's lifetime) stays readable.
        constexpr int kMaxConnected = 16;
        int matches = 0;
        for (const DrawnSlice& d : slices_drawn_)
            if (d.fiber == ref.track && d.b < ze && d.e > zb) ++matches;
        for (const DrawnSlice& d : slices_drawn_) {
            if (d.fiber != ref.track || d.b >= ze || d.e <= zb) continue;
            const float xa = std::max(d.xa, x_of(s.to_timeline(std::max(d.b, zb))));
            const float xb = std::min(d.xb, std::max(x_of(s.to_timeline(std::min(d.e, ze))), xa + 1));
            set_overlay_clip(dl, d.region);
            mark(xa, xb, d.y + 1, d.y + lane_h_ - 1, d.rgb);
            set_overlay_clip(dl, d.region | zr);
            if (matches <= kMaxConnected) connect(xa, xb, d.y, d.y + lane_h_, zy - hy, zy + hy, d.rgb);
        }
    }
}

void Timeline::draw_selection(ImDrawList* dl, float content_top, float clip_y0, float clip_y1) {
    // Screen span of a zone (at least kMinW wide, so that the mark of a sub-pixel zone, or of one merged into a
    // block of small zones, stays visible) and the box of its row; false for the box when its row is not laid out.
    constexpr float kMinW = 7;
    auto span = [&](const ZoneRef& ref, float& xa, float& xb) {
        if (!ref.valid() || ref.track >= m_.tracks().size()) return false;
        const Zone* z = m_.resolve(ref);
        if (!z) return false;
        const Stream& s = m_.stream(m_.track(ref.track).stream);
        xa = x_of(s.to_timeline(z->begin));
        xb = std::max(x_of(z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end)), xa + 1);
        return true;
    };
    // (Also sets the clip to where its row is: the scrolled rows or the pinned band.)
    auto box = [&](const ZoneRef& ref, ImVec2& a, ImVec2& b) {
        float xa = 0, xb = 0, y = 0;
        if (!span(ref, xa, xb) || !zone_row_y(ref, y)) return false;
        set_overlay_clip(dl, overlay_region(ref.track));
        if (xb - xa < kMinW) {
            const float c = (xa + xb) * 0.5f;
            xa = c - kMinW * 0.5f;
            xb = c + kMinW * 0.5f;
        }
        y += content_top;
        a = ImVec2(xa - 1, y - lane_h_ * 0.5f);
        b = ImVec2(xb + 1, y + lane_h_ * 0.5f);
        return true;
    };
    auto grow = [](const ImVec2& p, float d) { return ImVec2(p.x + d, p.y + d); };
    // Only a mark on screen keeps the window redrawing for the highlight animation.
    auto on_screen = [&](const ImVec2& a, const ImVec2& b) {
        return b.x >= area_x0_ && a.x <= area_x0_ + area_w_ && b.y >= clip_y0 && a.y <= clip_y1;
    };
    // Selection: faint guide lines at its begin and end over the whole height (to find it when its row is scrolled
    // away, and to line it up with other tracks), then a yellow outline between a dark halo and a dark inner line, so
    // that it stands out on zones of any colour.
    float sa = 0, sb = 0;
    if (span(selected_, sa, sb)) {
        const ImU32 guide = (kSelCol & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 70);
        set_overlay_clip(dl, 3);
        dl->AddLine(ImVec2(sa, clip_y0), ImVec2(sa, clip_y1), guide);
        if (sb - sa >= 2) dl->AddLine(ImVec2(sb, clip_y0), ImVec2(sb, clip_y1), guide);
        ImVec2 a, b;
        if (box(selected_, a, b)) {
            // On the highlight wave (amber -> yellow -> white). Without the animation, a new selection pulses fast
            // for a moment (three cycles) to catch the eye.
            float w = glow_;
            const uint64_t pnow = monotonic_ns();
            if (!settings.animate_highlights && sel_pulse_until_ns_ > pnow) {
                const double left = double(sel_pulse_until_ns_ - pnow) / double(kSelPulseNs);  // 1 -> 0
                w = float(0.5 + 0.5 * std::sin(left * 3.0 * 6.283185307179586));  // starts and ends on yellow
            }
            const ImU32 col = col32(pulse_rgb(0xffd600, w, kSelLo));
            animated_ = animated_ || on_screen(a, b);
            dl->AddRect(grow(a, -2.0f), grow(b, 2.0f), IM_COL32(0, 0, 0, 230), 0, 0, 2.5f);
            dl->AddRect(a, b, col, 0, 0, 2.5f);
            if (b.x - a.x > 8) dl->AddRect(grow(a, 2.0f), grow(b, -2.0f), IM_COL32(0, 0, 0, 150));
        }
    }
    // The current problem item when it is not a zone (goto_problem): a line at its time over the whole height in its
    // colour and, for an instant or a flow point (drawn on its track's header row), a ring around it on the
    // highlight wave.
    if (const SeverityItem cp = current_problem(); cp.valid() && cp.kind != ItemKind::Zone) {
        const float x = x_of(cp.t_timeline);
        const uint32_t rgb = severity_rgb(cp.severity);
        dl->AddLine(ImVec2(x, clip_y0), ImVec2(x, clip_y1), col32(rgb, 120), 1.5f);
        TrackGeom g;
        if ((cp.kind == ItemKind::Instant || cp.kind == ItemKind::Flow) && geom_of(cp.track, g)) {
            const ImVec2 c(x, content_top + g.header_y);
            const float rad = header_h_ * 0.75f;
            dl->AddCircle(c, rad + 2, IM_COL32(0, 0, 0, 220), 0, 3.5f);
            dl->AddCircle(c, rad, col32(pulse_rgb(rgb, glow_)), 0, 2.5f);
            animated_ = animated_ || on_screen(ImVec2(x - rad, c.y - rad), ImVec2(x + rad, c.y + rad));
        }
    }
    // A zone hovered in a panel: outlined in white; a time (a flow point without a zone): a line.
    if (panel_mark_ == PanelMark::None && ctx_from_panel_ && zone_menu_open_) {  // its menu is open
        panel_mark_ = PanelMark::Zone;
        panel_zone_ = ctx_ref_;
    }
    if (panel_mark_ == PanelMark::Zone) {
        ImVec2 a, b;
        if (box(panel_zone_, a, b)) {
            // On the selection: outside its outline and halo, which stay as they are.
            const float d = panel_zone_ == selected_ ? 4.5f : 0.0f;
            dl->AddRect(grow(a, -1.5f - d), grow(b, 1.5f + d), IM_COL32(0, 0, 0, 200), 0, 0, 2.0f);
            dl->AddRect(grow(a, 0.5f - d), grow(b, -0.5f + d), col32(pulse_rgb(0xe8e8e8, glow_, kHoverLo), 245), 0, 0,
                        2.0f);
            animated_ = animated_ || on_screen(a, b);
        }
    } else if (panel_mark_ == PanelMark::Time) {
        const float x = x_of(panel_t_);
        set_overlay_clip(dl, 3);
        dl->AddLine(ImVec2(x, clip_y0), ImVec2(x, clip_y1), IM_COL32(255, 255, 255, 140), 1.5f);
    }
    panel_mark_ = PanelMark::None;
    // After a reveal: a ring closing in on the zone and fading.
    const uint64_t now = monotonic_ns();
    if (flash_ref_until_ns_ > now) {
        ImVec2 a, b;
        if (box(flash_ref_, a, b)) {
            const float f = float(double(flash_ref_until_ns_ - now) / double(kRevealFlashNs));  // 1 -> 0
            const float d = 3.0f + 22.0f * f * f;
            const int alpha = int(255.0f * std::min(1.0f, f * 2.5f));
            dl->AddRect(grow(a, -d), grow(b, d), IM_COL32(255, 255, 255, alpha), 4.0f, 0, 2.0f);
        }
    } else {
        flash_ref_ = {};
    }
}

void Timeline::set_overlay_clip(ImDrawList* dl, int region) {
    // (draw() pushed the scrolled rows' clip rect for the overlays: switching replaces it, and only when it changes,
    // so that a frame without anything in the band keeps one draw command.)
    if (!band_tracks_) return;
    region = std::clamp(region, 1, 3);
    if (region == overlay_clip_) return;
    dl->PopClipRect();
    dl->PushClipRect(overlay_rects_[region][0], overlay_rects_[region][1], true);
    overlay_clip_ = region;
}

void Timeline::band_drag_drop(const Row& r) {
    // On the label button just submitted: drag it, drop it onto another label in the band; the dragged pin takes
    // that pin's place (above it when moved up, below when moved down).
    if (r.lane != kBandLane || r.count >= pins_.size()) return;
    if (ImGui::BeginDragDropSource()) {
        const uint32_t pin = r.count;
        ImGui::SetDragDropPayload("svkt_pin", &pin, sizeof pin);
        ImGui::TextUnformatted(pin_title(pin).c_str());
        ImGui::TextDisabled("drop onto another pinned item to move it there");
        ImGui::EndDragDropSource();
    }
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("svkt_pin");
            p && p->DataSize == int(sizeof(uint32_t))) {
            uint32_t from = 0;
            std::memcpy(&from, p->Data, sizeof from);
            move_pin(from, r.count);
        }
        ImGui::EndDragDropTarget();
    }
}

void Timeline::band_menu_items(const Row& r) {
    // Moving a pin (with everything it stands for: a name pinned in all processes moves all of them).
    if (r.lane != kBandLane || r.count >= pins_.size()) return;
    const size_t i = r.count, n = pins_.size();
    ImGui::Separator();
    if (n > 1) {
        if (ImGui::MenuItem("Move up", nullptr, false, i > 0)) move_pin(i, i - 1);
        if (ImGui::MenuItem("Move down", nullptr, false, i + 1 < n)) move_pin(i, i + 1);
        if (ImGui::MenuItem("Move to the top", nullptr, false, i > 0)) move_pin(i, 0);
        if (ImGui::MenuItem("Move to the bottom", nullptr, false, i + 1 < n)) move_pin(i, n - 1);
        ImGui::TextDisabled("or drag its label up or down in the band");
    }
    if (ImGui::MenuItem("All pinned items...")) open_pinned_list();
    ImGui::SetItemTooltip("Every pin, also those with no room in the band: unpin or reorder them.");
}

void Timeline::scroll_band_to_pin(size_t pin) {
    // (The next frame clamps it to the band's range.)
    for (const BandItem& it : band_items_)
        if (it.first_row < pinned_rows_.size() && pinned_rows_[it.first_row].count == pin) {
            band_scroll_ = it.y;
            return;
        }
}

void Timeline::draw_pinned_list() {
    // Every pin, top to bottom, also those left out of the band for lack of room (they cannot be reached there):
    // a checkbox to unpin, the name to drag up or down.
    if (open_pins_list_) {
        ImGui::OpenPopup("##pinned_list");
        open_pins_list_ = false;
    }
    if (!ImGui::BeginPopup("##pinned_list")) return;
    ImGui::TextUnformatted("Pinned to the top");
    ImGui::TextDisabled("top to bottom: click a name to scroll the band to it, drag it to move it; uncheck to unpin");
    ImGui::Separator();
    if (pins_.empty()) ImGui::TextDisabled("Nothing pinned: right-click a thread, fiber group or counter label.");
    // Per pin: the items it stands for in the band and whether one of them has room there.
    std::vector<uint32_t> items(pins_.size(), 0);
    std::vector<uint8_t> shown(pins_.size(), 0);
    for (const BandItem& it : band_items_) {
        const uint32_t p = it.first_row < pinned_rows_.size() ? pinned_rows_[it.first_row].count : kNone;
        if (p >= pins_.size()) continue;
        ++items[p];
        shown[p] = shown[p] || it.shown;
    }
    size_t remove = SIZE_MAX, from = SIZE_MAX, to = SIZE_MAX;
    for (size_t i = 0; i < pins_.size(); ++i) {
        const std::string title = pin_title(i);
        ImGui::PushID(title.c_str());  // (by pin, not index: the dragged row keeps its ID when it moves)
        bool on = true;
        if (ImGui::Checkbox("##on", &on)) remove = i;
        ImGui::SetItemTooltip(pins_[i].stream == kNone ? "Unpin it in all processes." : "Unpin it.");
        ImGui::SameLine();
        if (ImGui::Selectable(title.c_str(), false, ImGuiSelectableFlags_NoAutoClosePopups)) scroll_band_to_pin(i);
        if (ImGui::IsItemHovered() && !ImGui::IsItemActive())
            ImGui::SetTooltip("Click to scroll the band to it, drag up or down to move it.");
        if (ImGui::IsItemActive() && !ImGui::IsItemHovered()) {
            const float dy = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left).y;
            if (dy < 0 && i > 0) to = i - 1;
            if (dy > 0 && i + 1 < pins_.size()) to = i + 1;
            if (to != SIZE_MAX) {
                from = i;
                ImGui::ResetMouseDragDelta(ImGuiMouseButton_Left);
            }
        }
        if (items[i] == 0) {
            ImGui::SameLine();
            ImGui::TextDisabled("(not in a shown process)");
        } else if (!shown[i]) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.67f, 0.9f, 0.67f, 1), "(out of the band's view)");
        }
        ImGui::PopID();
    }
    if (remove != SIZE_MAX) remove_pin(remove);
    else if (from != SIZE_MAX) move_pin(from, to);
    ImGui::EndPopup();
}

void Timeline::draw_flows(ImDrawList* dl, float content_top) {
    std::vector<uint64_t> hl;
    if (hover_.kind == Hover::Kind::Zone) hl = flows_of(hover_.ref);
    if (hl.empty() && selected_.valid()) hl = flows_of(selected_);
    // A flow hovered in a panel: drawn emphasized, on top; the zone's other flows go back to normal meanwhile.
    // So does a flow whose point is under the mouse in the timeline (found while drawing the last frame), and a flow
    // just shown by reveal_flow, for a moment.
    const bool flash_flow = flash_flow_until_ns_ > monotonic_ns();
    const bool arrow = arrow_hover_set_ && mouse_x_ > -1e8f;
    const bool pf_set = panel_flow_set_ || arrow || flash_flow;
    const uint64_t pf = panel_flow_set_ ? panel_flow_ : arrow ? arrow_hover_ : flash_flow_;
    panel_flow_set_ = arrow_hover_set_ = false;
    if (pf_set && std::find(hl.begin(), hl.end(), pf) == hl.end()) hl.push_back(pf);
    // Chain cache upkeep: invalidated by eviction / clear, refreshed (rate-limited) on alignment changes and live data.
    if (m_.flow_generation() != chain_gen_) {
        chain_gen_ = m_.flow_generation();
        chain_cache_.clear();
    }
    if ((frame_ & 63) == 0)
        std::erase_if(chain_cache_, [&](const auto& kv) { return frame_ - kv.second.used_frame > 120; });
    chain_build_ns_ = 0;
    if (!hl.empty() || settings.all_flows_in_view) {
        uint64_t sig = 1469598103934665603ull;
        for (const auto& sp : m_.streams())
            sig = (sig ^ static_cast<uint64_t>(sp->display_offset())) * 1099511628211ull;
        chain_offsets_sig_ = sig;
    }
    if (settings.all_flows_in_view) {
        // Bounded work: one long-lived flow id can have a million points in view.
        constexpr size_t kMaxScan = size_t(1) << 16;
        size_t scanned = 0;
        std::unordered_set<uint64_t> ids;
        // Tracks that have flow points, refreshed at a bounded rate (not a scan of every track per frame).
        const uint64_t now = monotonic_ns();
        if (m_.tracks().size() != flow_tracks_n_ || m_.flow_point_count() != flow_tracks_pts_ ||
            m_.flow_generation() != flow_tracks_gen_) {
            if (flow_tracks_n_ == ~size_t(0) ||
                now - flow_tracks_ns_ >= std::max<uint64_t>(250000000ull, flow_tracks_cost_ns_ * 50)) {
                flow_tracks_.clear();
                for (uint32_t ti = 0; ti < m_.tracks().size(); ++ti)
                    if (!m_.track(ti).flow_points().empty()) flow_tracks_.push_back(ti);
                flow_tracks_n_ = m_.tracks().size();
                flow_tracks_pts_ = m_.flow_point_count();
                flow_tracks_gen_ = m_.flow_generation();
                flow_tracks_ns_ = monotonic_ns();
                flow_tracks_cost_ns_ = flow_tracks_ns_ - now;
            }
        }
        for (size_t k = 0; k < flow_tracks_.size() && ids.size() < settings.max_flows_in_view && scanned < kMaxScan;
             ++k) {
            const uint32_t ti = flow_tracks_[k];
            if (ti >= m_.tracks().size()) continue;
            const Track& t = m_.track(ti);
            if (t.flow_points().empty()) continue;
            TrackGeom tg;
            if (!geom_of(ti, tg)) continue;
            const Stream& s = m_.stream(t.stream);
            const int64_t off = s.display_offset();
            const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
            auto p = t.flow_points().lower_bound(l0);
            for (; t.flow_points().valid(p) && ids.size() < settings.max_flows_in_view && scanned < kMaxScan;
                 t.flow_points().next(p)) {
                ++scanned;
                const FlowIndexEntry& e = t.flow_points().at(p);
                if (e.t > l1) break;
                if (const FlowPointData* fp = m_.flow_point(e.point)) ids.insert(fp->flow_id);
            }
        }
        for (uint64_t id : ids)
            if (std::find(hl.begin(), hl.end(), id) == hl.end()) draw_flow_chain(dl, id, content_top, false);
    }
    for (size_t i = 0; i < hl.size() && i < 64; ++i)
        if (!pf_set || hl[i] != pf) draw_flow_chain(dl, hl[i], content_top, !pf_set);
    if (pf_set) draw_flow_chain(dl, pf, content_top, true, true);
}

// ---------------------------------------------------------------------------------------------------------------
// Tooltips
// ---------------------------------------------------------------------------------------------------------------
void Timeline::draw_tooltip() {
    const Hover& h = hover_;
    if (h.kind == Hover::Kind::None || h.kind == Hover::Kind::TrackLabel) {
        if (h.kind == Hover::Kind::TrackLabel && h.track < m_.tracks().size()) {
            const Track& t = m_.track(h.track);
            ImGui::BeginTooltip();
            ImGui::Text("%s", track_label(h.track).c_str());
            ImGui::TextDisabled("fiber track 0x%" PRIx64 ", lifetime %s", t.id,
                                format_duration(sat_sub(h.t1, h.t0)).c_str());
            ImGui::Text("%s zones", format_count(t.zone_count()).c_str());
            ImGui::EndTooltip();
        }
        return;
    }
    if (h.kind == Hover::Kind::FiberGroup) {
        if (h.stream >= groups_.size() || h.index >= groups_[h.stream].fiber_groups.size()) return;
        const GroupState::FiberGroup& fg = groups_[h.stream].fiber_groups[h.index];
        ImGui::BeginTooltip();
        ImGui::TextUnformatted(fg.key.c_str());
        ImGui::Text("%llu alive at %s", static_cast<unsigned long long>(h.count),
                    format_axis_time(sat_sub(h.t0, origin_), std::max<int64_t>(1, sat_llround(npp_))).c_str());
        ImGui::TextDisabled(fg.async ? "%u operations, at most %u running at once; click to %s"
                                     : "%u fibers, at most %u alive at once; click to %s",
                            fg.fibers, fg.peak, fg.layout_open ? "collapse" : "expand");
        ImGui::EndTooltip();
        return;
    }
    if (h.kind == Hover::Kind::ThreadGroup) {
        if (h.stream >= groups_.size() || h.index >= groups_[h.stream].thread_groups.size()) return;
        const GroupState::ThreadGroup& tg = groups_[h.stream].thread_groups[h.index];
        ImGui::BeginTooltip();
        ImGui::Text("%.*s", int(utf8_prefix_bytes(tg.name, 400)), tg.name.c_str());
        ImGui::Text("%llu of %.0f busy at %s", static_cast<unsigned long long>(h.count), h.v_max,
                    format_axis_time(sat_sub(h.t0, origin_), std::max<int64_t>(1, sat_llround(npp_))).c_str());
        if (is_problem(h.severity))
            ImGui::TextColored(severity_col4(h.severity), "%s here",
                               h.severity == proto::Severity::Error ? "an error" : "a warning");
        ImGui::TextDisabled("busy: a zone at depth 0 (zoomed out: within this pixel); click to %s",
                            tg.open ? "collapse" : "expand");
        ImGui::EndTooltip();
        return;
    }
    if (h.kind == Hover::Kind::ProcessHeader) {
        if (h.stream >= m_.streams().size()) return;
        const Stream& s = m_.stream(h.stream);
        ImGui::BeginTooltip();
        ImGui::Text("%s", s.display_name().c_str());
        ImGui::TextDisabled("host %s, %s", s.info.host_name.c_str(), s.info.client_library.c_str());
        if (const std::string sys = system_summary(s.info); !sys.empty()) ImGui::TextDisabled("%s", sys.c_str());
        ImGui::Text("clock domain: %s", s.info.clock_domain_id.empty() ? "(unknown)" : s.info.clock_domain_id.c_str());
        ImGui::Text("alignment: %s, offset %s%s%s", align_method_name(s.alignment.method),
                    format_duration_precise(s.alignment.offset_ns).c_str(),
                    s.alignment.approximate ? " (approximate)" : "",
                    s.alignment.method == proto::AlignMethod::Ping
                        ? (", rtt " + format_duration(int64_t(s.alignment.rtt_ns))).c_str()
                        : "");
        if (s.user_offset_ns) ImGui::Text("user offset: %s", format_duration_precise(s.user_offset_ns).c_str());
        ImGui::Text("%s zones, %s events", format_count(s.zone_count()).c_str(), format_count(s.event_count()).c_str());
        if (const ProblemCounts pc = problem_counts(h.stream); pc.total() > 0)
            ImGui::TextColored(severity_col4(pc.errors ? proto::Severity::Error : proto::Severity::Warning), "%s",
                               problem_counts_text(pc.warnings, pc.errors).c_str());
        if (!s.synchronized())
            ImGui::TextColored(ImVec4(1, 0.7f, 0.3f, 1), "clock unsynchronised (single ClockSync sample)");
        ImGui::TextDisabled("Ctrl+drag here to shift this process in time; right-click the name for options");
        ImGui::EndTooltip();
        return;
    }
    ImGui::BeginTooltip();
    switch (h.kind) {
        case Hover::Kind::Zone: {
            const Zone& z = h.zone;
            const Track& t = m_.track(h.track);
            const Stream& s = m_.stream(t.stream);
            const std::string_view name = m_.zone_name(z);
            const uint32_t rgb = m_.zone_color(z);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(col32(mix_rgb(rgb, 0xffffff, 0.35f))), "%.*s",
                               int(name.size()), name.data());
            if (is_problem(z.severity()))
                ImGui::TextColored(severity_col4(z.severity()), "%s",
                                   z.severity() == proto::Severity::Error ? "ERROR" : "WARNING");
            if (h.open) {
                const int64_t now = stream_now(s);
                ImGui::Text("OPEN - running for %s (until %s)", format_duration(now - s.to_timeline(z.begin)).c_str(),
                            s.live ? "now" : "end of data");
            } else {
                ImGui::Text("%s", format_duration_precise(z.duration()).c_str());
            }
            ImGui::TextDisabled("begin %s", format_axis_time(sat_sub(s.to_timeline(z.begin), origin_), 1).c_str());
            ImGui::Separator();
            ImGui::Text("%s / %s", s.display_name().c_str(), track_label(h.track).c_str());
            if (z.flags & zflags::FiberSlice) {
                ImGui::Text("thread ran fiber '%s' at depth %u", track_label(z.loc).c_str(), unsigned(z.depth));
            } else {
                ImGui::Text("depth %u, level %s", unsigned(z.depth), level_name(z.level));
                const LocInfo& li = m_.loc(z.loc);
                if (z.loc && li.defined) {
                    const std::string_view fn = m_.str(li.function), file = m_.str(li.file);
                    if (!fn.empty()) ImGui::TextDisabled("%.*s", int(fn.size()), fn.data());
                    if (!file.empty()) ImGui::TextDisabled("%.*s:%u", int(file.size()), file.data(), li.line);
                }
            }
            if (z.flags & zflags::CrossContext)
                ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "CROSS_CONTEXT: ended in another execution context");
            if (z.payload) {
                const Payload p = m_.payload(t.stream, z.payload);
                if (!p.args.empty()) {
                    ImGui::Separator();
                    if (ImGui::BeginTable("##args", 2, ImGuiTableFlags_SizingFixedFit)) {
                        for (const Arg& a : p.args) {
                            ImGui::TableNextRow();
                            ImGui::TableNextColumn();
                            ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), "%.*s", int(a.key.size()), a.key.data());
                            ImGui::TableNextColumn();
                            const std::string v = format_arg_value(a);
                            ImGui::TextUnformatted(v.c_str());
                        }
                        ImGui::EndTable();
                    }
                }
                if (p.truncated || (z.flags & zflags::Truncated)) ImGui::TextDisabled("(truncated by the producer)");
            }
            const std::vector<uint64_t> fl = flows_of(h.ref);
            if (!fl.empty()) {
                ImGui::Separator();
                ImGui::Text("%zu flow%s (arrows)", fl.size(), fl.size() == 1 ? "" : "s");
                for (size_t i = 0; i < fl.size() && i < 6; ++i) ImGui::TextDisabled("  0x%016" PRIx64, fl[i]);
                if (fl.size() > 6) ImGui::TextDisabled("  ...");
            }
            ImGui::TextDisabled("click: select, double-click: zoom, right-click: menu");
            break;
        }
        case Hover::Kind::Merged: {
            ImGui::Text("%s zones merged", format_count(h.count).c_str());
            ImGui::Text("span %s", format_duration(sat_sub(h.t1, h.t0)).c_str());
            const std::string_view n = m_.zone_name(h.zone);
            ImGui::TextDisabled("first: %.*s", int(n.size()), n.data());
            if (is_problem(h.severity))
                ImGui::TextColored(severity_col4(h.severity), "%s",
                                   h.severity == proto::Severity::Error ? "with errors" : "with warnings");
            ImGui::TextDisabled("too narrow to draw one by one: click to zoom in on them");
            break;
        }
        case Hover::Kind::Instant: {
            const Instant& i = h.instant;
            const std::string_view n = instant_name(m_, i);
            ImGui::Text("%.*s", int(n.size()), n.data());
            if (is_problem(i.severity()))
                ImGui::TextColored(severity_col4(i.severity()), "%s",
                                   i.severity() == proto::Severity::Error ? "ERROR" : "WARNING");
            ImGui::TextDisabled("instant at %s, level %s", format_axis_time(sat_sub(h.t0, origin_), 1).c_str(),
                                level_name(i.level));
            if (i.payload) {
                const Payload p = m_.payload(h.stream, i.payload);
                for (const Arg& a : p.args) {
                    const std::string v = format_arg_value(a);
                    ImGui::Text("%.*s = %s", int(a.key.size()), a.key.data(), v.c_str());
                }
            }
            break;
        }
        case Hover::Kind::Instants:
            ImGui::Text("%s instants within %s", format_count(h.count).c_str(),
                        format_duration(sat_sub(h.t1, h.t0)).c_str());
            if (is_problem(h.severity))
                ImGui::TextColored(severity_col4(h.severity), "%s",
                                   h.severity == proto::Severity::Error ? "with errors" : "with warnings");
            ImGui::TextDisabled("click to zoom in");
            break;
        case Hover::Kind::Counter: {
            const CounterSeries& c = m_.stream(h.stream).counters()[h.index];
            ImGui::Text("%.*s = %s", int(m_.str(c.name).size()), m_.str(c.name).data(), format_value(h.v_last).c_str());
            if (h.count > 1)
                ImGui::TextDisabled("%s samples here: min %s, max %s", format_count(h.count).c_str(),
                                    format_value(h.v_min).c_str(), format_value(h.v_max).c_str());
            ImGui::TextDisabled("at %s", format_axis_time(sat_sub(h.t1, origin_), 1000).c_str());
            if (m_.streams().size() > 1) ImGui::TextDisabled("process %s", m_.stream(h.stream).display_name().c_str());
            if (const char* help = system_counter_help(m_.str(c.name))) {
                ImGui::Separator();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32);
                ImGui::TextUnformatted(help);
                ImGui::PopTextWrapPos();
            }
            break;
        }
        case Hover::Kind::Frame: {
            const FrameSet& f = m_.stream(h.stream).frame_sets()[h.index];
            ImGui::Text("%.*s frame #%" PRIu64, int(m_.str(f.name).size()), m_.str(f.name).data(), h.count);
            ImGui::Text("%s", format_duration_precise(sat_sub(h.t1, h.t0)).c_str());
            if (is_problem(h.severity))
                ImGui::TextColored(severity_col4(h.severity), "%s",
                                   h.severity == proto::Severity::Error ? "ERROR" : "WARNING");
            ImGui::TextDisabled("double-click to zoom to this frame");
            break;
        }
        case Hover::Kind::Message: {
            const std::string_view text = m_.message_text(h.stream, h.message);
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(col32(h.message.color ? h.message.color : level_color(h.message.level))),
                "[%s]", level_name(h.message.level));
            ImGui::SameLine();
            if (is_problem(h.message.severity())) {
                ImGui::TextColored(severity_col4(h.message.severity()), "%s",
                                   h.message.severity() == proto::Severity::Error ? "ERROR" : "WARNING");
                ImGui::SameLine();
            }
            ImGui::TextUnformatted(text.data(), text.data() + text.size());
            ImGui::PopTextWrapPos();
            ImGui::TextDisabled("%s, %s", track_label(h.message.track).c_str(), time_label(h.stream, h.t0).c_str());
            break;
        }
        case Hover::Kind::Messages: {
            ImGui::Text("%s messages within %s", format_count(h.count).c_str(),
                        format_duration(sat_sub(h.t1, h.t0)).c_str());
            if (is_problem(h.severity)) {
                ImGui::SameLine();
                ImGui::TextColored(severity_col4(h.severity), "%s",
                                   h.severity == proto::Severity::Error ? "with errors" : "with warnings");
            }
            // The first few of them: time, level (or severity) and the first line of the text, cut short.
            constexpr uint64_t kShown = 6;
            constexpr size_t kChars = 110;
            const Stream& s = m_.stream(h.stream);
            const int64_t off = s.display_offset();
            const auto& msgs = s.messages();
            const int64_t l1 = sat_sub(h.t1, off);
            uint64_t shown = 0;
            ImGui::Separator();
            for (auto p = msgs.lower_bound(sat_sub(h.t0, off)); msgs.valid(p) && shown < kShown; msgs.next(p)) {
                const LogMessage& m = msgs.at(p);
                if (m.t > l1) break;
                ++shown;
                const proto::Severity sev = m.severity();
                ImGui::TextDisabled("%s", time_label(h.stream, sat_add(m.t, off)).c_str());
                ImGui::SameLine();
                if (is_problem(sev))
                    ImGui::TextColored(severity_col4(sev), "%s", sev == proto::Severity::Error ? "ERROR" : "WARNING");
                else
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(col32(m.color ? m.color : level_color(m.level))),
                                       "[%s]", level_name(m.level));
                ImGui::SameLine();
                std::string_view text = m_.message_text(h.stream, m);
                const size_t nl = text.find_first_of("\r\n");
                const size_t cut = utf8_prefix_bytes(text.substr(0, nl), kChars);
                const bool more = cut < text.size();
                text = text.substr(0, cut);
                ImGui::Text("%.*s%s", int(text.size()), text.data(), more ? " ..." : "");
            }
            if (h.count > shown)
                ImGui::TextDisabled("... and %s more: click to zoom in, or see the Messages panel or window (M)",
                                    format_count(h.count - shown).c_str());
            else ImGui::TextDisabled("click to zoom in");
            break;
        }
        case Hover::Kind::Shading: ImGui::TextUnformatted(h.text.c_str()); break;
        default: break;
    }
    ImGui::EndTooltip();
}

}  // namespace svkt::viewer
