// App: bottom panel - selection details, statistics, messages, find, log.
#include "app.hpp"

#include "format.hpp"
#include "histogram_plot.hpp"
#include "timeline_util.hpp"

#include <imgui.h>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <iterator>
#include <string>
#include <tuple>
#include <vector>

namespace svkt::viewer {

using namespace svkt::reader;

namespace {

// ImGui::TableHeadersRow with a tooltip per column (nullptr: none), in column order. A column too narrow for its
// name (the header then shows the start of it) has the name as the first line of its tooltip.
void headers_row(std::initializer_list<const char*> tips) {
    ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
    int column = 0;
    for (const char* tip : tips) {
        if (ImGui::TableSetColumnIndex(column)) {
            const char* name = ImGui::TableGetColumnName(column);
            // The header item spans the column whatever its label's width: whether the name fits is measured
            // (the sorted column also holds the sort arrow, sized as in ImGui::TableHeader).
            const float arrow_w = (ImGui::TableGetColumnFlags(column) & ImGuiTableColumnFlags_IsSorted)
                                      ? std::floor(ImGui::GetFontSize() * 0.65f + ImGui::GetStyle().FramePadding.x)
                                      : 0.0f;
            const bool cut = ImGui::CalcTextSize(name).x + arrow_w > ImGui::GetContentRegionAvail().x;
            ImGui::PushID(column);
            ImGui::TableHeader(name);
            ImGui::PopID();
            if (cut) ImGui::SetItemTooltip("%s%s%s", name, tip ? "\n" : "", tip ? tip : "");
            else if (tip) ImGui::SetItemTooltip("%s", tip);
        }
        ++column;
    }
}

// Tooltip of a time shown in seconds from the origin: its wall clock (Timeline::wall_clock_tip), below `lead` if
// given. `hovered`: the item or table cell showing the time has been hovered long enough for a tooltip
// (ImGuiHoveredFlags_ForTooltip); the text is only built then. `stream`: what the time belongs to.
void time_tooltip(bool hovered, const Timeline& tl, uint32_t stream, int64_t t_timeline, int frac_digits,
                  const char* lead = nullptr) {
    if (!hovered) return;
    const std::string wall = tl.wall_clock_tip(stream, t_timeline, frac_digits);
    if (lead) ImGui::SetTooltip("%s\n%s", lead, wall.c_str());
    else ImGui::SetTooltip("%s", wall.c_str());
}

// A panel item that stands for a zone (the last item submitted; it needs an ID, e.g. a Selectable): while hovered the
// zone is marked in the timeline, a double-click shows it there without changing the selection, a right-click opens
// the zone menu (show, select, zoom, ...). Returns whether it is hovered.
// What the flow point names of the C++ coroutine support (svkt/coro.hpp) mean; null for any other name.
const char* flow_point_help(std::string_view name) {
    static constexpr struct {
        std::string_view name;
        const char* help;
    } kHelp[] = {
        {"create", "svkt coroutines: the coroutine was created here."},
        {"await", "svkt coroutines: co_await of another coroutine; this one suspends until that one is done."},
        {"suspend", "svkt coroutines: the coroutine suspends here (co_await of something else, co_yield)."},
        {"wake", "svkt coroutines: note_wake(), the coroutine was handed over for resumption here."},
        {"done", "svkt coroutines: the awaited coroutine completed here."},
        {"resume", "svkt coroutines: the coroutine was entered here (first run or resumption)."},
    };
    for (const auto& h : kHelp)
        if (h.name == name) return h.help;
    return nullptr;
}

constexpr const char* kZoneLinkHint = "Double-click: show it in the timeline (the selection stays). Right-click: menu.";
constexpr const char* kSeverityTip =
    "The program marked this as a warning or an error (SVKT_WARN / SVKT_ERROR and the like),\n"
    "independently of its level. E / Shift+E: next / previous warning or error.";
// `toward`: a zone the view should lean towards (Timeline::reveal), e.g. the neighbouring point of a flow.
bool zone_link(Timeline& tl, const ZoneRef& ref, const ZoneRef& toward = {}) {
    if (!ImGui::IsItemHovered()) return false;
    tl.hover_zone(ref);
    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) tl.reveal(ref, toward);
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Right)) tl.open_zone_menu(ref);
    return true;
}

// The percentile columns of the Statistics table (in order) and the markers of the distribution tooltip.
struct StatsPercentile {
    double q;
    const char* label;
    bool shown;    // column shown by default (the others: right-click a header)
    ImU32 marker;  // its line in the distribution tooltip (also named above the plot)
    const char* tip;
};
constexpr StatsPercentile kStatsPercentiles[] = {
    {0.5, "p50", true, IM_COL32(110, 190, 255, 255),
     "Median: half of the durations are at most this long (about 3 % precise).\n"
     "Right-click a header to show or hide columns."},
    {0.95, "p95", false, IM_COL32(190, 150, 255, 255),
     "95 % of the durations are at most this long (about 3 % precise).\n"
     "\xE2\x80\x94: fewer than 20 zones. Right-click a header to show or hide columns."},
    {0.99, "p99", true, IM_COL32(255, 105, 105, 255),
     "99 % of the durations are at most this long (about 3 % precise).\n"
     "\xE2\x80\x94: fewer than 100 zones. Right-click a header to show or hide columns."},
    {0.999, "p99.9", false, IM_COL32(255, 150, 220, 255),
     "99.9 % of the durations are at most this long (about 3 % precise).\n"
     "\xE2\x80\x94: fewer than 1000 zones. Right-click a header to show or hide columns."},
};

// Whether the q-quantile of `count` durations says more than the longest one: at least one zone lies above its rank.
bool stats_percentile_known(double q, uint64_t count) {
    return count > 0 && (q <= 0.5 || double(count) * (1.0 - q) >= 1.0 - 1e-9);
}

// A filled square the height of a text line's glyphs, as a color key.
void color_swatch(ImU32 col) {
    const float s = std::round(ImGui::GetFontSize() * 0.7f), lh = ImGui::GetTextLineHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float y = std::round(p.y + (lh - s) / 2);
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + s, y + s), col);
    ImGui::Dummy(ImVec2(s, lh));
}

constexpr ImU32 kThisZoneMarker = IM_COL32(240, 240, 240, 255);
constexpr float kDistributionWidthEm = 24;

// The distribution of a name's durations over a log time axis, with the percentiles and a color key (in a tooltip).
// this_ns >= 0: the duration of one zone of that name (Find, Selection), marked "this zone".
void distribution_body(const StatsRow& r, int64_t this_ns = -1) {
    const float fs = ImGui::GetFontSize();
    ImGui::TextDisabled("%s zones  \xC2\xB7  min %s  \xC2\xB7  mean %s  \xC2\xB7  max %s",
                        format_count(r.count).c_str(), format_duration(r.min_ns).c_str(),
                        format_duration(int64_t(std::llround(r.mean_ns()))).c_str(), format_duration(r.max_ns).c_str());
    // Marker names left out where they would overlap, in this order: this zone, p50, p99, p95, p99.9.
    std::vector<HistogramMarker> markers;
    if (this_ns >= 0) markers.push_back({this_ns, kThisZoneMarker, "this zone"});
    static constexpr size_t kOrder[] = {0, 2, 1, 3};
    for (size_t i : kOrder) {
        const StatsPercentile& pc = kStatsPercentiles[i];
        if (stats_percentile_known(pc.q, r.count)) markers.push_back({r.hist.quantile(pc.q), pc.marker, pc.label});
    }
    draw_duration_histogram(r.hist, std::round(fs * kDistributionWidthEm), std::round(fs * 6), markers);
    bool first = true;
    for (const StatsPercentile& pc : kStatsPercentiles) {
        if (!first) ImGui::SameLine(0, fs);
        first = false;
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(pc.marker), "%s", pc.label);
        ImGui::SameLine();
        if (stats_percentile_known(pc.q, r.count))
            ImGui::TextUnformatted(format_duration(r.hist.quantile(pc.q)).c_str());
        else ImGui::TextDisabled("\xE2\x80\x94");
    }
    if (this_ns >= 0) {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kThisZoneMarker), "this zone");
        ImGui::SameLine();
        ImGui::TextUnformatted(format_duration(this_ns).c_str());
        // Its rank: the share of zones of this name at most as long (from the buckets: about, near its bucket).
        uint64_t below = 0;
        const uint32_t tb = reader::DurationHistogram::bucket_of(uint64_t(this_ns));
        for (uint32_t b = r.hist.first_bucket(); b < r.hist.end_bucket() && b <= tb; ++b) below += r.hist.at(b);
        if (r.count > 0) {
            ImGui::SameLine();
            ImGui::TextDisabled("(longer than about %.1f %% of them)",
                                100.0 * double(below - std::min<uint64_t>(below, r.hist.at(tb))) / double(r.count));
        }
    }
    color_swatch(histogram_solid_color());
    ImGui::SameLine();
    ImGui::TextDisabled("zones per duration");
    ImGui::SameLine(0, fs);
    color_swatch(histogram_pale_color());
    ImGui::SameLine();
    ImGui::TextDisabled("the same on a log scale");
}

// Tooltip of a Statistics row.
void stats_distribution_tooltip(const StatsRow& r) {
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::round(ImGui::GetFontSize() * kDistributionWidthEm));
    ImGui::TextUnformatted(r.name.c_str());
    ImGui::PopTextWrapPos();
    distribution_body(r);
    ImGui::TextDisabled("Click to list the zones with this name in the Find tab (all of the trace).");
}

}  // namespace

void App::draw_bottom_panel() {
    if (!ImGui::BeginTabBar("##bottom_tabs")) return;
    struct T {
        Tab tab;
        const char* label;
        const char* help;
    };
    static const T tabs[] = {
        {Tab::Selection, "Selection",
         "Details, arguments, flows and related zones of the zone selected in the timeline."},
        {Tab::Statistics, "Statistics",
         "Count and durations per zone name, for the visible range, a selected range or all."},
        {Tab::Messages, "Messages", "Log messages of all processes in time order, filtered by text and level."},
        {Tab::Find, "Find", "Search zones by name (Ctrl+F)."},
        {Tab::Log, "Log", "What the viewer did: files opened, connections, saves, errors."}};
    stats_visible_ = false;
    msgs_visible_ = false;
    for (const T& t : tabs) {
        ImGuiTabItemFlags flags = 0;
        if (tab_pending_ && pending_tab_ == t.tab) flags |= ImGuiTabItemFlags_SetSelected;
        const bool open = ImGui::BeginTabItem(t.label, nullptr, flags);
        // A tab squeezed below its label's width (narrow window) names itself in the tooltip.
        const bool cut =
            ImGui::GetItemRectSize().x < ImGui::CalcTextSize(t.label).x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::SetItemTooltip("%s%s%s", cut ? t.label : "", cut ? "\n" : "", t.help);
        if (open) {
            current_tab_ = t.tab;
            switch (t.tab) {
                case Tab::Selection: draw_selection_panel(); break;
                case Tab::Statistics:
                    stats_visible_ = true;
                    draw_stats_panel();
                    break;
                case Tab::Messages:
                    msgs_visible_ = true;
                    draw_messages_panel();
                    break;
                case Tab::Find: draw_find_panel(); break;
                case Tab::Log: draw_log_panel(); break;
            }
            ImGui::EndTabItem();
        }
    }
    tab_pending_ = false;
    ImGui::EndTabBar();
}

// ---------------------------------------------------------------------------------------------------------------
// Selection
// ---------------------------------------------------------------------------------------------------------------
void App::draw_selection_panel() {
    Timeline& tl = timeline_;
    const ZoneRef ref = tl.selected();
    const Zone* z = ref.valid() ? model_.resolve(ref) : nullptr;
    if (!z) {
        // Next / previous problem went to an item that is not a zone (instant, message, ...).
        if (const SeverityItem cp = tl.current_problem(); cp.valid() && cp.kind != ItemKind::Zone) {
            draw_problem_item(cp);
            return;
        }
        ImGui::TextDisabled("Click a zone in the timeline to select it.");
        if (ref.valid()) ImGui::TextDisabled("(the selected zone is no longer available: evicted or replaced)");
        return;
    }
    const Zone zc = *z;  // copy: positions may change when the panel triggers navigation
    const Track& t = model_.track(ref.track);
    const Stream& s = model_.stream(t.stream);
    const std::string_view name = model_.zone_name(zc);
    const bool open = ref.lane == ZoneRef::kOpenLane;
    const bool fiber = (zc.flags & zflags::FiberSlice) != 0;
    const int64_t b = s.to_timeline(zc.begin);
    const int64_t e = open ? model_.timeline_now() : s.to_timeline(zc.end);
    const float fs = ImGui::GetFontSize();

    // Details on the left, arguments / flows on the right, with a draggable divider between them. Until it is
    // dragged the split follows the panel width (sel_left_w_ == 0); a dragged width is kept as set, clamped to the
    // panel without storing the clamp, so a window shrunk and grown again gets it back.
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float split_w = std::round(fs * 0.6f), gap = std::round(fs * 0.4f);
    const float min_left = fs * 12, max_left = std::max(min_left, avail_w - split_w - 2 * gap - fs * 8);
    const float shown_left_w =
        std::clamp(sel_left_w_ > 0 ? sel_left_w_ : std::round(std::max(fs * 26, avail_w * 0.45f)), min_left, max_left);
    float left_w = shown_left_w;
    ImGui::BeginChild("##sel_left", ImVec2(left_w, 0));
    {
        // The name, as a link to the zone (double-click brings the selection back into view). A selectable as wide as
        // the name (or the panel): item_cut_off cannot tell that it clips its label, so the width is compared here.
        const float name_w = ImGui::CalcTextSize(name.data(), name.data() + name.size()).x;
        const float avail = ImGui::GetContentRegionAvail().x;
        // (Drawn over an unlabeled selectable: a name may contain "##", which ImGui would take for an ID suffix.)
        const ImVec2 text_pos = ImGui::GetCursorScreenPos();
        ImGui::Selectable("##sel_name", false, ImGuiSelectableFlags_AllowDoubleClick,
                          ImVec2(std::min(name_w, avail), fs));
        const ImVec2 n1 = ImGui::GetItemRectMax();
        const ImVec4 clip(text_pos.x, text_pos.y, n1.x, n1.y);
        ImGui::GetWindowDrawList()->AddText(nullptr, 0.0f, text_pos,
                                            col32(mix_rgb(model_.zone_color(zc), 0xffffff, 0.3f)), name.data(),
                                            name.data() + name.size(), 0.0f, &clip);
        zone_link(tl, ref);
        if (ImGui::BeginItemTooltip()) {
            if (name_w > avail) {
                ImGui::PushTextWrapPos(fs * 50);
                ImGui::TextUnformatted(name.data(), name.data() + name.size());
                ImGui::PopTextWrapPos();
            }
            ImGui::TextUnformatted(kZoneLinkHint);
            if (!fiber) name_distribution_tooltip(name, open ? -1 : zc.duration());
            ImGui::EndTooltip();
        }
    }
    draw_related_bar(ref);  // at the top: used often, and the details below can be long
    if (ImGui::BeginTable("##props", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        // A tooltip, when given, explains the row: shown over its name and its value. A value the panel cuts off
        // (a long function name or location) shows whole in its tooltip. Returns whether the name or the value is
        // hovered long enough for a tooltip (for rows that build theirs only then).
        auto row = [](const char* k, const std::string& v, const char* tip = nullptr) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", k);
            bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
            if (tip) ImGui::SetItemTooltip("%s", tip);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(v.c_str());
            hovered = hovered || ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
            full_text_tooltip(v, tip);
            return hovered;
        };
        static constexpr const char* kTimeTip = "Time from the origin (the first event on the timeline).";
        if (const proto::Severity sev = zc.severity(); is_problem(sev)) {
            ImGui::TableNextRow();
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, col32(severity_rgb(sev), 45));
            ImGui::TableNextColumn();
            ImGui::TextDisabled("severity");
            ImGui::SetItemTooltip("%s", kSeverityTip);
            ImGui::TableNextColumn();
            ImGui::TextColored(severity_col4(sev), "%s", sev == proto::Severity::Error ? "ERROR" : "WARNING");
            ImGui::SetItemTooltip("%s", kSeverityTip);
        }
        row("duration", open ? "open (running " + format_duration_precise(sat_sub(e, b)) + ")"
                             : format_duration_precise(zc.duration()));
        time_tooltip(row("begin", format_axis_time(sat_sub(b, tl.origin()), 1)), tl, t.stream, b, 9, kTimeTip);
        if (!open) time_tooltip(row("end", format_axis_time(sat_sub(e, tl.origin()), 1)), tl, t.stream, e, 9, kTimeTip);
        // Wall clock of the begin, from this producer's own clock samples (what its machine's clock said).
        if (int64_t wall = 0; s.wall_clock_ns(zc.begin, wall)) {
            row("wall clock", tl.format_wall(wall, 6));
            ImGui::SetItemTooltip(
                "Begin of the zone by the wall clock of %s (approx.).\n"
                "%s\n"
                "As accurate as that machine's clock (NTP: milliseconds; unsynchronised: possibly minutes).\n"
                "Times relative to other zones stay exact. Time zone: right-click the time ruler.",
                s.info.host_name.empty() ? "the producer's machine" : s.info.host_name.c_str(),
                format_wall_clock(wall, 0, 6).c_str());
        }
        row("process", s.display_name());
        row("track", tl.track_label(ref.track) + (t.is_async() ? " (async)" : t.is_fiber() ? " (fiber)" : ""));
        // A fiber's zone: the thread that ran the fiber when it began, as a link to that fiber slice.
        if (!fiber && !t.fiber_slices().empty()) {
            static constexpr const char* kRanOnTip =
                "The thread that ran this fiber when the zone began (its fiber slice).";
            const ZoneRef sr = model_.fiber_slice_at(ref.track, zc.begin);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("ran on");
            ImGui::SetItemTooltip("%s", kRanOnTip);
            ImGui::TableNextColumn();
            if (sr.valid()) {
                const std::string tn = tl.track_label(sr.track);
                ImGui::Selectable((tn + "##ran_on").c_str(), false, ImGuiSelectableFlags_AllowDoubleClick,
                                  ImVec2(ImGui::CalcTextSize(tn.c_str()).x, 0));
                if (zone_link(tl, sr)) ImGui::SetItemTooltip("%s\n%s", kRanOnTip, kZoneLinkHint);
            } else {
                ImGui::TextDisabled("(slice not retained)");
            }
        }
        const bool overflow = ref.lane < 0 && !open;
        row("depth", std::to_string(zc.depth) + (overflow ? " (overflow row)" : ""),
            overflow ? "Nesting level on its track (0 = outermost).\nShown in the overflow row: it overlapped a "
                       "neighbour at its depth, is CROSS_CONTEXT\nor is deeper than the model limit."
                     : "Nesting level on its track (0 = outermost).");
        if (fiber) {
            const bool async_slice = zc.loc < model_.tracks().size() && model_.track(zc.loc).is_async();
            row(async_slice ? "async" : "fiber", tl.track_label(zc.loc),
                "This is a fiber slice: the thread ran this fiber (coroutine) during it. 'Go to fiber' shows the "
                "fiber's own zones.");
        } else {
            row("level", level_name(zc.level),
                "Importance the producer recorded it with: Detail < Normal < Important < Critical.\n"
                "Lower levels are discarded first when the producer runs short of trace memory,\n"
                "and a live session's 'stream level' filters by it.");
            const LocInfo& li = model_.loc(zc.loc);
            if (zc.loc && li.defined) {
                row("function", std::string(model_.str(li.function)));
                row("location", std::string(model_.str(li.file)) + ":" + std::to_string(li.line));
            }
        }
        std::string flags;
        if (zc.flags & zflags::CrossContext) flags += "CROSS_CONTEXT ";
        if (zc.flags & zflags::Truncated) flags += "TRUNCATED ";
        if (open) flags += "OPEN ";
        if (!flags.empty())
            row("flags", flags,
                "CROSS_CONTEXT: ended in another execution context than it began (e.g. across a co_await);\n"
                "  its depth is unreliable, so it is shown in the overflow row\n"
                "TRUNCATED: the producer shortened its name, arguments or text\n"
                "OPEN: not ended in the data received so far (still running, or the data ends first)");
        // Self time: duration minus the direct children at depth + 1 (bounded work).
        if (!open && !fiber && ref.lane >= 0 && size_t(ref.lane) + 1 < t.lanes().size()) {
            const ZoneLane& child = t.lanes()[size_t(ref.lane) + 1];
            int64_t sum = 0;
            uint64_t n = 0;
            bool capped = false;
            // Explicit loop: the cap must stop the iteration (for_each_visible cannot), or a zone with millions
            // of children would cost a full scan every frame.
            for (ZoneLane::Pos p = child.first_visible(zc.begin); child.valid(p); child.next(p)) {
                const Zone& c = child.at(p);
                if (c.begin > zc.end) break;
                if (c.end < zc.begin) continue;
                if (n >= 200000) {
                    capped = true;
                    break;
                }
                if (c.begin >= zc.begin && c.end <= zc.end) {
                    sum = sat_add(sum, c.duration());
                    ++n;
                }
            }
            row("children", format_count(n) + (capped ? "+" : ""),
                "Zones nested directly in it (one level deeper). Counting stops at 200,000 (\"+\").");
            row("self time", (capped ? "<= " : "") + format_duration_precise(std::max<int64_t>(0, zc.duration() - sum)),
                "Its duration minus the durations of its direct children:\ntime spent in the zone itself, not in "
                "nested zones.");
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Zoom to")) tl.zoom_to_zone(ref, true);
    ImGui::SetItemTooltip("Zoom the timeline to this zone (or double-click it in the timeline).");
    ImGui::SameLine();
    if (ImGui::Button("Set range")) tl.set_range(b, e);
    ImGui::SetItemTooltip("Make its time span the selected range: measured on the time ruler, usable in Statistics.");
    ImGui::SameLine();
    if (ImGui::Button("Find all with this name")) find_name(std::string(name));
    ImGui::SetItemTooltip("List the zones with exactly this name in the Find tab (all processes).");
    if (fiber) {
        ImGui::SameLine();
        if (ImGui::Button("Go to fiber")) tl.select_fiber_of_slice(ref);
        ImGui::SetItemTooltip("Select the fiber's own outermost zone at this time, on the fiber's track.");
    }
    draw_related_list(ref);
    ImGui::EndChild();
    const float panel_h = ImGui::GetItemRectSize().y;
    ImGui::SameLine(0, gap);
    splitter("##sel_split", true, split_w, panel_h, &left_w, min_left, max_left, false);
    // Only a drag stores a width: a click leaves the split as it is, and the button held after a double-click must
    // not turn a few pixels of mouse movement into a new width right after the reset.
    const bool sel_split_active = ImGui::IsItemActive();
    const bool reset_click = ImGui::GetIO().MouseClickedLastCount[ImGuiMouseButton_Left] >= 2;
    if (sel_split_active && !reset_click && left_w != shown_left_w) sel_left_w_ = left_w;
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
        sel_left_w_ = 0;  // back to the default split
    if (!sel_split_active && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("Drag to resize, double-click to reset.");
    splitter_line(true);
    ImGui::SameLine(0, gap);
    ImGui::BeginChild("##sel_right", ImVec2(0, 0));
    // Args.
    Payload p;
    if (zc.payload) p = model_.payload(t.stream, zc.payload);
    if (!p.args.empty()) {
        ImGui::TextDisabled("Arguments");
        ImGui::SetItemTooltip("Key / value pairs the producer recorded with this zone.");
        if (ImGui::BeginTable("##args", 2,
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
            for (const Arg& a : p.args) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextColored(ImVec4(0.6f, 0.8f, 1, 1), "%.*s", int(a.key.size()), a.key.data());
                full_text_tooltip(a.key);
                ImGui::TableNextColumn();
                const std::string v = format_arg_value(a);
                ImGui::TextUnformatted(v.c_str());
                full_text_tooltip(v);
            }
            ImGui::EndTable();
        }
    }
    // Flows: every point of every chain, with navigation.
    const std::vector<uint64_t> flows = tl.flows_of(ref);
    {
        SelChains& sc = sel_chains_;
        const uint64_t now = monotonic_ns();
        const uint64_t npts = model_.flow_points_added() * 2 + model_.flow_point_count();  // changes on add and evict
        const bool stale = !(sc.ref == ref) || sc.gen != model_.flow_generation() ||
                           sc.chains.size() != std::min<size_t>(flows.size(), 32) ||
                           (sc.points != npts && now - sc.built_ns >= 250000000ull);
        if (stale) {
            sc.ref = ref;
            sc.gen = model_.flow_generation();
            sc.points = npts;
            sc.built_ns = now;
            sc.chains.clear();
            for (size_t fi = 0; fi < flows.size() && fi < 32; ++fi) sc.chains.push_back(model_.flow_chain(flows[fi]));
        }
    }
    if (!flows.empty()) {
        ImGui::TextDisabled("Flows");
        ImGui::SetItemTooltip(
            "Flows link zones across threads and processes (the arrows in the timeline),\n"
            "e.g. a request handed from one thread to another. Every point of each flow, in order.\n"
            "Hover a flow or a point to mark it in the timeline; double-click a point to show it there,\n"
            "right-click it for the zone menu.");
        static constexpr const char* kTimeHint = "Double-click: show this time in the timeline.";
        for (size_t fi = 0; fi < flows.size() && fi < 32 && fi < sel_chains_.chains.size(); ++fi) {
            ImGui::PushID(static_cast<int>(fi));
            const auto& chain = sel_chains_.chains[fi];
            const uint32_t fc = hash_color(flows[fi], 0.55, 1.0);
            // Opened and closed on its arrow only: a double-click on the label shows the flow, and must not also
            // toggle the node twice.
            const bool flow_open =
                ImGui::TreeNodeEx("##flow", ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_OpenOnArrow,
                                  "flow 0x%016" PRIx64 " (%zu points)", flows[fi], chain.size());
            ImGui::SetItemTooltip(
                "The flow's id and its points: begin, steps, end.%s\n"
                "Double-click: show the whole flow in the timeline (the selection stays).",
                chain.size() > 200 ? " The first 200 are listed." : "");
            if (ImGui::IsItemHovered()) {
                tl.hover_flow(flows[fi]);
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen())
                    tl.reveal_flow(flows[fi]);
            }
            if (flow_open) {
                if (ImGui::BeginTable("##pts", 5, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
                    for (size_t k = 0; k < chain.size() && k < 200; ++k) {
                        const ResolvedFlowPoint& rp = chain[k];
                        ImGui::PushID(static_cast<int>(k));
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        // The phase is a selectable over the whole row: a link to the point's zone (zone_link), or
                        // to its time when it has none.
                        static const char* ph[] = {"?", "begin", "step", "end"};
                        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(col32(fc)));
                        ImGui::Selectable(ph[rp.phase <= 3 ? rp.phase : 0], false,
                                          ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick);
                        ImGui::PopStyleColor();
                        bool row_hovered = false;
                        if (rp.bound) {
                            // The view leans in the flow's direction: towards the next point's zone (the previous
                            // one for the end point, or when no later point has a zone). Hovered row only.
                            ZoneRef toward;
                            if (ImGui::IsItemHovered()) {
                                const ptrdiff_t n = ptrdiff_t(chain.size()), kk = ptrdiff_t(k);
                                auto find_bound = [&](ptrdiff_t dir) {
                                    for (ptrdiff_t j = kk + dir; j >= 0 && j < n && !toward.valid(); j += dir)
                                        if (chain[size_t(j)].bound && !(chain[size_t(j)].zone == rp.zone))
                                            toward = chain[size_t(j)].zone;
                                };
                                if (rp.phase != 3) find_bound(+1);
                                if (!toward.valid()) find_bound(-1);
                                if (!toward.valid()) find_bound(+1);
                            }
                            row_hovered = zone_link(tl, rp.zone, toward);
                        } else if (ImGui::IsItemHovered()) {
                            row_hovered = true;
                            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                                tl.center_on(rp.t_timeline, true);
                                tl.flash_time(rp.t_timeline);
                            }
                        }
                        const char* const hint = rp.bound ? kZoneLinkHint : kTimeHint;
                        ImGui::SetItemTooltip("%s", hint);
                        ImGui::TableNextColumn();
                        // What the point is: the name it was recorded with (none: an empty cell).
                        if (rp.name) {
                            const std::string_view pn = model_.str(rp.name);
                            ImGui::TextDisabled("%.*s", static_cast<int>(pn.size()), pn.data());
                            const char* const what = flow_point_help(pn);
                            ImGui::SetItemTooltip("The name this point was recorded with.%s%s\n%s", what ? "\n" : "",
                                                  what ? what : "", hint);
                        }
                        ImGui::TableNextColumn();
                        text_tip(hint, "%s / %s", model_.stream(rp.stream).info.process_name.c_str(),
                                 tl.track_label(rp.track).c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%s", format_axis_time(sat_sub(rp.t_timeline, tl.origin()), 1000).c_str());
                        time_tooltip(ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip), tl, rp.stream, rp.t_timeline,
                                     6, "Time of this point from the origin.");
                        ImGui::TableNextColumn();
                        if (rp.bound) {
                            const Zone* bz = model_.resolve(rp.zone);
                            const std::string_view bn = bz ? model_.zone_name(*bz) : std::string_view("?");
                            ImGui::TextUnformatted(bn.data(), bn.data() + bn.size());
                            full_text_tooltip(bn, kZoneLinkHint);
                            if (rp.zone == ref) {
                                ImGui::SameLine();
                                ImGui::TextDisabled("(this zone)");
                                ImGui::SetItemTooltip("The selected zone.");
                            }
                        } else if (rp.source == 1) {
                            ImGui::TextDisabled("zone not retained");
                            ImGui::SetItemTooltip(
                                "This point was recorded in a zone that is not in the trace any more (dropped\n"
                                "or evicted). Only the point's time is known.\n%s",
                                kTimeHint);
                        } else if (rp.source == 2) {
                            ImGui::TextDisabled("instant");
                            ImGui::SetItemTooltip("This point belongs to an instant event, not to a zone.\n%s",
                                                  kTimeHint);
                        } else {
                            ImGui::TextDisabled("outside any zone");
                            ImGui::SetItemTooltip(
                                "No zone was open on this track when the point was recorded (e.g. an event loop\n"
                                "that starts or resumes a coroutine), or that zone is not in the trace any more.\n"
                                "Put a zone around the code that records it to give the arrow a zone to end in.\n%s",
                                kTimeHint);
                        }
                        if (row_hovered) {
                            tl.hover_flow(flows[fi]);
                            if (rp.bound) tl.hover_zone(rp.zone);
                            else tl.hover_time(rp.t_timeline);
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    }
    if (p.args.empty() && flows.empty()) ImGui::TextDisabled("no arguments or flows");
    ImGui::EndChild();
}

// Related zones of the selection, like the preceding / following events of Chrome's trace viewer: a checkbox per
// direction shows the count (updating while the search runs) and toggles the highlight in the timeline, with the
// highlight color as a bar between box and label (like the process colors); the highlighted directions are listed in
// time order by draw_related_list, below the zone's details. Toggles are checkboxes and actions are buttons, as in
// the toolbar.
void App::draw_problem_item(const SeverityItem& it) {
    Timeline& tl = timeline_;
    if (it.track >= model_.tracks().size() || it.stream >= model_.streams().size()) return;
    const Stream& s = model_.stream(it.stream);
    const float fs = ImGui::GetFontSize();
    // Positions (index, series, flow point) hold until the model changes: an item is used only when it still has its
    // time there.
    auto at = [](const auto& series, uint64_t i, int64_t t) -> decltype(&series[0]) {
        return i < series.size() && series[i].t == t ? &series[i] : nullptr;
    };
    ImGui::TextColored(severity_col4(it.severity), "%s", it.severity == proto::Severity::Error ? "ERROR" : "WARNING");
    ImGui::SameLine();
    ImGui::Text("%s", item_kind_name(it.kind));
    ImGui::SetItemTooltip("%s", kSeverityTip);
    if (ImGui::BeginTable("##problem", 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        auto row = [](const char* k, const std::string& v) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", k);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(v.c_str());
            full_text_tooltip(v);
        };
        row("time", format_axis_time(sat_sub(it.t_timeline, tl.origin()), 1));
        time_tooltip(ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip), tl, it.stream, it.t_timeline, 9,
                     "Time from the origin (the first event on the timeline).");
        row("process", s.display_name());
        row("track", tl.track_label(it.track));
        switch (it.kind) {
            case ItemKind::Instant:
                if (const Instant* i = at(model_.track(it.track).instants(), it.index, it.t_local)) {
                    row("name", std::string(instant_name(model_, *i)));
                    row("level", level_name(i->level));
                    if (i->payload)
                        for (const Arg& a : model_.payload(it.stream, i->payload).args)
                            // cppcheck-suppress danglingTempReference ; binding .args extends the Payload's life
                            row(std::string(a.key).c_str(), format_arg_value(a));
                }
                break;
            case ItemKind::Message:
                if (const LogMessage* lm = at(s.messages(), it.index, it.t_local)) {
                    row("level", level_name(lm->level));
                    const std::string_view text = model_.message_text(it.stream, *lm);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("text");
                    ImGui::TableNextColumn();
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() +
                                           std::max(fs * 10, ImGui::GetContentRegionAvail().x));
                    ImGui::TextColored(severity_col4(it.severity), "%.*s", int(text.size()), text.data());
                    ImGui::PopTextWrapPos();
                }
                break;
            case ItemKind::Counter:
                if (it.series < s.counters().size()) {
                    const CounterSeries& c = s.counters()[it.series];
                    row("counter", std::string(model_.str(c.name)));
                    if (const CounterSample* cs = at(c.samples(), it.index, it.t_local))
                        row("value", format_value(cs->v));
                }
                break;
            case ItemKind::Frame:
                if (it.series < s.frame_sets().size()) {
                    row("frames", std::string(model_.str(s.frame_sets()[it.series].name)));
                    row("frame", "#" + std::to_string(it.index));
                }
                break;
            case ItemKind::Flow:
                if (const FlowPointData* fpp = model_.flow_point(it.flow_point);
                    fpp && fpp->track == it.track && fpp->t == it.t_local) {  // (handles are reused after eviction)
                    const FlowPointData& fp = *fpp;
                    char id[32];
                    std::snprintf(id, sizeof(id), "0x%016" PRIx64, fp.flow_id);
                    row("flow", id);
                    static const char* ph[] = {"?", "begin", "step", "end"};
                    row("phase", ph[fp.phase < 4 ? fp.phase : 0]);
                    if (fp.name) row("name", std::string(model_.str(fp.name)));
                }
                break;
            case ItemKind::Zone: break;
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Show")) {
        tl.center_on(it.t_timeline, true);
        tl.flash_time(it.t_timeline);
    }
    ImGui::SetItemTooltip("Centre the timeline on it again.");
    ImGui::SameLine();
    if (ImGui::Button("Previous")) goto_problem(false);
    ImGui::SetItemTooltip("Previous warning or error (Shift+E).");
    ImGui::SameLine();
    if (ImGui::Button("Next")) goto_problem(true);
    ImGui::SetItemTooltip("Next warning or error (E).");
    if (it.kind == ItemKind::Message) {
        ImGui::SameLine();
        if (ImGui::Button("In Messages")) show_tab(Tab::Messages);
        ImGui::SetItemTooltip("Show the Messages tab (filter: warnings + errors there lists only those).");
    }
}

void App::draw_related_bar(const ZoneRef& ref) {
    Timeline& tl = timeline_;
    static const char* const kLabel[] = {"preceding", "following", "all connected"};
    static const char* const kHelp[] = {"Ancestors, zones with a flow arrow into it, and so on transitively.",
                                        "Descendants, zones its flow arrows lead to, and so on transitively.",
                                        "Everything reachable through nesting and flow arrows in either direction."};
    const unsigned mask = tl.related_mask();
    // The counts shown here are what starts the searches: up to kRelatedCountLimit zones for a direction that is not
    // highlighted (cheap for every selection), the full limit for a highlighted one (its zones are drawn and listed).
    auto request = [&](int k, bool on) {
        if (on) tl.request_related(RelatedDirection(k));
        else tl.request_related(RelatedDirection(k), Timeline::kRelatedCountLimit);
    };
    for (int k = 0; k < 3; ++k) request(k, (mask & (1u << k)) != 0);
    auto limit_text = [](size_t n) {
        return n % 1000 == 0 ? std::to_string(n / 1000) + "k" : format_count(n);  // "1k", not "1.0k"
    };
    // The panel can be narrower than the bar (and has no horizontal scrollbar): an item that does not fit on the
    // line starts a new one.
    const ImGuiStyle& style = ImGui::GetStyle();
    const float x_max = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    auto place = [&](float w) {
        const bool fits = ImGui::GetItemRectMax().x + style.ItemSpacing.x + w <= x_max;
        if (fits) ImGui::SameLine();
        return fits;
    };
    auto button_w = [&](const char* label) {
        return ImGui::CalcTextSize(label, nullptr, true).x + style.FramePadding.x * 2;
    };
    auto checkbox_w = [&](const char* label) {
        return ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(label, nullptr, true).x;
    };
    ImGui::AlignTextToFramePadding();  // level with the checkboxes
    ImGui::TextDisabled("Related");
    ImGui::SetItemTooltip(
        "Zones connected to this one through nesting and flow arrows, like the preceding /\n"
        "following events in Chrome's trace viewer.");
    // The label starts with spaces that make room for the color bar, so that the label stays part of the checkbox
    // (clicking it toggles).
    static constexpr char kGap[] = "   ";
    const float gap_w = ImGui::CalcTextSize(kGap).x;
    for (int k = 0; k < 3; ++k) {
        const Timeline::RelatedState& rs = tl.related(RelatedDirection(k));
        std::string label = std::string(kGap);
        if (rs.active && rs.cur.start() == ref) {
            // ">1k": the search stopped at its zone limit; "12+": at a flow chain or flow point limit.
            if (rs.at_limit()) label += ">" + limit_text(rs.max_zones) + " ";
            else label += format_count(rs.cur.zones().size()) + (rs.cur.truncated() ? "+ " : " ");
        }
        label += kLabel[k];
        if (rs.active && rs.cur.start() == ref && !rs.cur.done()) label += "...";
        label += "##rel" + std::to_string(k);
        place(checkbox_w(label.c_str()));
        bool on = (mask & (1u << k)) != 0;
        if (ImGui::Checkbox(label.c_str(), &on)) {
            tl.set_related_mask(mask ^ (1u << k));
            request(k, on);  // the list below already wants the full search this frame
        }
        const ImVec2 r0 = ImGui::GetItemRectMin();
        const float fh = ImGui::GetFrameHeight(), bx = r0.x + fh + style.ItemInnerSpacing.x;
        const float bw = std::min(4.0f, gap_w * 0.5f), inset = std::max(2.0f, (fh - ImGui::GetFontSize()) * 0.5f);
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(bx, r0.y + inset), ImVec2(bx + bw, r0.y + fh - inset),
                                                  col32(Timeline::related_rgb(RelatedDirection(k))));
        ImGui::SetItemTooltip(
            "%s\nThe count updates while the search runs. Unchecked, it counts up to %s zones (>%s: more);\n"
            "checked, up to %s (+: a very long flow chain was cut short).\n"
            "Check to highlight them in the timeline (in this color) and list them below; it stays on\n"
            "for the next selections.",
            kHelp[k], limit_text(Timeline::kRelatedCountLimit).c_str(),
            limit_text(Timeline::kRelatedCountLimit).c_str(), limit_text(RelatedSearch::kDefaultMaxZones).c_str());
    }
    const char* arrange_label = tl.arrange_pending() ? "arranging...##arrange" : "arrange tracks##arrange";
    if (place(ImGui::CalcTextSize("|").x + style.ItemSpacing.x + button_w(arrange_label))) {
        ImGui::TextDisabled("|");  // only between items on the same line
        ImGui::SameLine();
    }
    if (ImGui::Button(arrange_label)) tl.arrange_related();
    ImGui::SetItemTooltip(
        "Move the threads and fibers of the highlighted related zones (preceding + following if none is\n"
        "highlighted) to the top of the timeline, in flow order: earlier hops above this zone's track, later\n"
        "ones below. Stays until cleared or arranged again (R; Shift+R clears).");
    if (!tl.arranged_tracks().empty()) {
        place(button_w("clear##arrange"));
        if (ImGui::Button("clear##arrange")) tl.clear_arrangement();
        ImGui::SetItemTooltip("Put the arranged tracks back into their processes (Shift+R).");
    }
    place(ImGui::GetFrameHeight() + style.ItemInnerSpacing.x +
          ImGui::CalcTextSize("only these##afocus", nullptr, true).x);
    bool focus = tl.arrange_focus();
    if (ImGui::Checkbox("only these##afocus", &focus)) tl.set_arrange_focus(focus);
    ImGui::SetItemTooltip(
        "While tracks are arranged, show only them (O). Stays on for later arrangements; jumping to\n"
        "a zone on another track (Find, related list) turns it off.");
}

void App::draw_related_list(const ZoneRef& ref) {
    Timeline& tl = timeline_;
    static const char* const kTag[] = {"prec", "fol", "conn"};
    const unsigned mask = tl.related_mask();
    if (!mask) return;
    ImGui::Separator();
    ImGui::TextDisabled("Related zones");
    // The highlighted directions merged into one list in time order (a zone found in several directions is listed
    // once, under the first of preceding / following / connected). Rebuilt for a new result or new stream offsets,
    // and while a search grows at most every 250 ms.
    RelList& rl = rel_list_;
    uint64_t serial = mask, total = 0;
    bool all_done = true, any_truncated = false, stale = false;
    for (int k = 0; k < 3; ++k) {
        if (!(mask & (1u << k))) continue;
        const Timeline::RelatedState& st = tl.related(RelatedDirection(k));
        if (!st.active || !(st.cur.start() == ref)) {
            stale = true;  // the selection changed this frame; the searches follow next frame
            continue;
        }
        serial = (serial ^ st.serial) * 1099511628211ull;
        total += st.cur.zones().size();
        all_done = all_done && st.cur.done();
        any_truncated = any_truncated || st.cur.truncated();
    }
    if (stale) {
        ImGui::TextDisabled("searching...");
        return;
    }
    uint64_t sig = 1469598103934665603ull;
    for (const auto& sp : model_.streams())
        sig = (sig ^ static_cast<uint64_t>(sp->display_offset())) * 1099511628211ull;
    const uint64_t now = monotonic_ns();
    if (rl.serial != serial || rl.sig != sig || (rl.n != total && (all_done || now - rl.built_ns >= 250000000ull))) {
        rl.serial = serial;
        rl.sig = sig;
        rl.built_ns = now;
        rl.n = total;
        rl.rows.clear();
        rl.rows.reserve(total);
        for (int k = 0; k < 3; ++k) {
            if (!(mask & (1u << k))) continue;
            for (const RelatedZone& z : tl.related(RelatedDirection(k)).cur.zones()) {
                const ZoneRef& r = z.ref;
                const int64_t t = r.track < model_.tracks().size()
                                      ? model_.stream(model_.track(r.track).stream).to_timeline(r.begin)
                                      : 0;
                rl.rows.push_back(RelList::Row{t, r, uint8_t(k)});
            }
        }
        auto key = [](const RelList::Row& x) { return std::tuple(x.begin_tl, x.ref.track, x.ref.lane, x.ref.begin); };
        std::sort(rl.rows.begin(), rl.rows.end(), [&](const RelList::Row& x, const RelList::Row& y) {
            return key(x) != key(y) ? key(x) < key(y) : x.dir < y.dir;
        });
        rl.rows.erase(std::unique(rl.rows.begin(), rl.rows.end(),
                                  [&](const RelList::Row& x, const RelList::Row& y) { return key(x) == key(y); }),
                      rl.rows.end());
    }
    if (rl.rows.empty()) {
        ImGui::TextDisabled(all_done ? "none" : "searching...");
        return;
    }
    if (any_truncated) ImGui::TextDisabled("(a search stopped at its zone limit or a very long flow chain)");
    constexpr size_t kMaxRows = 500;
    const bool several = (mask & (mask - 1)) != 0;
    // The table fits the panel width (which has no horizontal scrollbar): the fixed columns and the select button
    // come first, then the name and the track, clipped when they do not fit (full text in the tooltip). Names have
    // priority: the track column gets what the longest name leaves, but at least a third of the space (or its
    // content, if less). ImGui re-applies a fixed width each frame for a non-resizable table.
    struct Cell {
        const RelList::Row* row;
        std::string time, name, track;
    };
    std::vector<Cell> cells;
    cells.reserve(std::min(rl.rows.size(), kMaxRows));
    const ImGuiStyle& style = ImGui::GetStyle();
    float time_w = 0, name_w = 0, track_w = 0;
    for (size_t k = 0; k < rl.rows.size() && k < kMaxRows; ++k) {
        const RelList::Row& row = rl.rows[k];
        const Zone* z = model_.resolve(row.ref);
        if (!z) continue;
        Cell& c = cells.emplace_back(Cell{&row, format_axis_time(sat_sub(row.begin_tl, tl.origin()), 1000),
                                          std::string(model_.zone_name(*z)), tl.track_label(row.ref.track)});
        time_w = std::max(time_w, ImGui::CalcTextSize(c.time.c_str()).x);
        name_w = std::max(name_w, ImGui::CalcTextSize(c.name.c_str()).x);
        track_w = std::max(track_w, ImGui::CalcTextSize(c.track.c_str()).x);
    }
    const float fs = ImGui::GetFontSize();
    const int ncols = several ? 5 : 4;
    const float pad = std::max(style.CellPadding.x, fs * 0.5f);  // visible gaps between the columns
    float dir_w = 0;  // the direction tags, shown when several directions are listed
    for (int k = 0; several && k < 3; ++k)
        if (mask & (1u << k)) dir_w = std::max(dir_w, ImGui::CalcTextSize(kTag[k]).x);
    // A table without borders has its padding between the columns only, not at the outer edges.
    const float fixed_w =
        dir_w + time_w + ImGui::CalcTextSize("select").x + style.FramePadding.x * 2 + 2 * pad * float(ncols - 1);
    const float free_w = ImGui::GetContentRegionAvail().x - fixed_w;
    const float track_col = std::max(fs * 2, std::clamp(free_w - name_w, std::min(track_w, free_w / 3), track_w));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(pad, style.CellPadding.y));
    if (ImGui::BeginTable("##related", ncols, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        if (several) ImGui::TableSetupColumn("dir", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("time", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("select", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("track", ImGuiTableColumnFlags_WidthFixed, track_col);
        for (size_t k = 0; k < cells.size(); ++k) {
            const Cell& c = cells[k];
            const RelList::Row& row = *c.row;
            ImGui::PushID(static_cast<int>(k));
            ImGui::TableNextRow();
            if (several) {
                ImGui::TableNextColumn();
                const uint32_t rgb = Timeline::related_rgb(RelatedDirection(row.dir));
                ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(col32(rgb)), "%s", kTag[row.dir]);
                static const char* const kTagHelp[] = {"preceding", "following", "all connected"};
                ImGui::SetItemTooltip("Found by the '%s' search", kTagHelp[row.dir]);
            }
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", c.time.c_str());
            time_tooltip(ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip), tl, model_.track(row.ref.track).stream,
                         row.begin_tl, 6, "Begin of the zone, from the origin.");
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("select")) tl.select(row.ref, true);
            ImGui::SetItemTooltip("Select it and inspect it here (this list then follows the new selection).");
            ImGui::TableNextColumn();
            if (ImGui::Selectable(c.name.c_str(), false, ImGuiSelectableFlags_None, ImVec2(0, 0))) tl.reveal(row.ref);
            zone_link(tl, row.ref);
            ImGui::SetItemTooltip(
                "%s\n%s\nClick: show it in the timeline (keeps this list). Select: inspect it.\n"
                "Right-click: menu.",
                c.name.c_str(), c.track.c_str());
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", c.track.c_str());
            ImGui::SetItemTooltip("%s", c.track.c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    if (rl.rows.size() > kMaxRows) ImGui::TextDisabled("... %s more", format_count(rl.rows.size() - kMaxRows).c_str());
}

// ---------------------------------------------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------------------------------------------
void App::draw_stats_panel() {
    const float fs = ImGui::GetFontSize();
    ImGui::SetNextItemWidth(fs * 9);
    ImGui::Combo("range", &stats_range_mode_, "visible range\0selected range\0whole trace\0");
    ImGui::SetItemTooltip(
        "Time span the statistics cover. Visible range follows the view as you pan and zoom;\n"
        "selected range: right-drag or Shift+drag in the timeline. Zones overlapping the span count.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fs * 12);
    std::string scope_label = stats_scope_ < 0 || size_t(stats_scope_) >= model_.streams().size()
                                  ? std::string("all processes")
                                  : model_.stream(uint32_t(stats_scope_)).display_name();
    if (ImGui::BeginCombo("scope", scope_label.c_str())) {
        if (ImGui::Selectable("all processes", stats_scope_ < 0)) stats_scope_ = -1;
        for (uint32_t i = 0; i < model_.streams().size(); ++i)
            if (ImGui::Selectable(model_.stream(i).display_name().c_str(), stats_scope_ == int(i)))
                stats_scope_ = int(i);
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Count the zones of all processes or of one.");
    ImGui::SameLine();
    ImGui::Checkbox("fiber slices", &stats_fibers_);
    ImGui::SetItemTooltip(
        "Also count fiber slices: the spans in which a thread ran a fiber, named after the fiber.\n"
        "Off by default: that time is usually covered by the fiber's own zones already.");
    ImGui::SameLine();
    ImGui::Checkbox("clip to range", &stats_clip_);
    ImGui::SetItemTooltip(
        "Count only the part of each zone inside the range.\n"
        "Off: a zone overlapping the range counts with its full duration.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fs * 10);
    ImGui::InputTextWithHint("##filter", "filter names", stats_filter_, sizeof(stats_filter_));
    ImGui::SetItemTooltip("Show only names containing this text (case-insensitive).");
    if (stats_range_mode_ == 1 && !timeline_.has_range()) {
        ImGui::SameLine();
        ImGui::TextDisabled("(no range selected: right-drag in the timeline; using the visible range)");
    }
    // Summary line. Always laid out at frame height (the progress bar's height) so the table below and the text don't
    // move when the bar comes and goes. The bar goes after the text, and only once a run has lasted a while: most runs
    // (live data restarts one every second) finish within a few frames and would only flash it.
    ImGui::AlignTextToFramePadding();
    const bool show_progress = stats_busy_ns_ != 0 && monotonic_ns() - stats_busy_ns_ >= 300000000ull;
    auto progress_bar = [&] {
        if (!show_progress) return;
        ImGui::SameLine();
        char buf[64];
        std::snprintf(buf, sizeof(buf), "computing... %.0f%%", stats_.progress() * 100);
        ImGui::ProgressBar(float(stats_.progress()), ImVec2(fs * 12, 0), buf);
    };
    if (!stats_.has_results()) {
        ImGui::TextDisabled(stats_.running() ? "computing..." : "no results yet");
        progress_bar();
        return;
    }
    const auto& res = stats_.results();
    const auto& rp = stats_.result_params();
    const bool whole = rp.t0 == kTimeMin;
    const int64_t span = whole ? 0 : sat_sub(rp.t1, rp.t0);
    text_disabled_tip(nullptr, "%s zones, %zu names over %s  (%.1f ms)",
                      format_count(stats_.zones_in_results()).c_str(), res.size(),
                      whole ? "the whole trace" : format_duration(span).c_str(), stats_.last_duration_ms());
    progress_bar();
    // Sorting.
    const std::string filter = to_lower_ascii(stats_filter_);
    // Columns: 0 name, 1 count, 2 total, 3 mean, 4 min, 5..8 percentiles (kStatsPercentiles), 9 max, 10 percent.
    constexpr int kFirstPct = 5, kMaxCol = kFirstPct + int(std::size(kStatsPercentiles));
    if (ImGui::BeginTable("##stats", kMaxCol + 2,
                          ImGuiTableFlags_Sortable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_Resizable | ImGuiTableFlags_Hideable | ImGuiTableFlags_BordersInnerV |
                              ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoHide, 3.0f);
        ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_PreferSortDescending);
        ImGui::TableSetupColumn("Total",
                                ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending);
        ImGui::TableSetupColumn("Mean", ImGuiTableColumnFlags_PreferSortDescending);
        ImGui::TableSetupColumn("Min", ImGuiTableColumnFlags_PreferSortDescending);
        for (const StatsPercentile& pc : kStatsPercentiles)
            ImGui::TableSetupColumn(pc.label, ImGuiTableColumnFlags_PreferSortDescending |
                                                  (pc.shown ? 0 : ImGuiTableColumnFlags_DefaultHide));
        ImGui::TableSetupColumn("Max", ImGuiTableColumnFlags_PreferSortDescending);
        ImGui::TableSetupColumn(whole ? "% of total" : "% of range", ImGuiTableColumnFlags_PreferSortDescending);
        static_assert(std::size(kStatsPercentiles) == 4);
        // NOLINTBEGIN(bugprone-suspicious-missing-comma): the first tooltip is one string over two lines
        headers_row(
            {"Zone name. Click a row to list its zones in the Find tab; hover it for the distribution of\n"
             "durations. Right-click a header to show or hide columns (p95, p99.9, ...).",
             "Number of zones with this name.",
             "Sum of their durations. Nested zones of the same name count each time.", "Average duration.",
             "Shortest zone.", kStatsPercentiles[0].tip, kStatsPercentiles[1].tip, kStatsPercentiles[2].tip,
             kStatsPercentiles[3].tip, "Longest zone.",
             whole ? "Share of the sum of all totals (nested zones count in every level)."
                   : "Total divided by the length of the range. Above 100 % when the zones\n"
                     "run in parallel on several threads (or nest within each other)."});
        // NOLINTEND(bugprone-suspicious-missing-comma)
        ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs();
        if (specs && specs->SpecsDirty) {
            stats_sort_dirty_ = true;
            specs->SpecsDirty = false;
        }
        if (stats_sort_dirty_ || stats_order_.size() != res.size()) {
            stats_order_.resize(res.size());
            for (uint32_t i = 0; i < res.size(); ++i) stats_order_[i] = i;
            if (specs && specs->SpecsCount > 0) {
                const ImGuiTableColumnSortSpecs& sp = specs->Specs[0];
                const bool asc = sp.SortDirection == ImGuiSortDirection_Ascending;
                const int col = sp.ColumnIndex;
                auto key = [&](const StatsRow& r) -> double {
                    if (col >= kFirstPct && col < kMaxCol) {  // a percentile; none (too few zones) sorts lowest
                        const double q = kStatsPercentiles[size_t(col - kFirstPct)].q;
                        return stats_percentile_known(q, r.count) ? double(r.hist.quantile(q)) : -1.0;
                    }
                    switch (col) {
                        case 1: return double(r.count);
                        case 3: return r.mean_ns();
                        case 4: return double(r.min_ns);
                        case kMaxCol: return double(r.max_ns);
                        default: return double(r.total_ns);
                    }
                };
                std::stable_sort(stats_order_.begin(), stats_order_.end(), [&](uint32_t a, uint32_t b) {
                    if (sp.ColumnIndex == 0) return asc ? res[a].name < res[b].name : res[a].name > res[b].name;
                    const double ka = key(res[a]), kb = key(res[b]);
                    return asc ? ka < kb : ka > kb;
                });
            }
            stats_sort_dirty_ = false;
        }
        int64_t grand_total = 0;
        if (whole)
            for (const auto& r : res) grand_total = sat_add(grand_total, r.total_ns);
        std::vector<uint32_t> shown;
        shown.reserve(stats_order_.size());
        for (uint32_t i : stats_order_)
            if (filter.empty() || icontains(res[i].name, filter)) shown.push_back(i);
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(shown.size()));
        while (clip.Step()) {
            for (int k = clip.DisplayStart; k < clip.DisplayEnd; ++k) {
                const StatsRow& r = res[shown[size_t(k)]];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(k);
                if (ImGui::Selectable(r.name.c_str(), false, ImGuiSelectableFlags_SpanAllColumns))
                    find_name(r.unnamed ? std::string() : r.name);
                if (ImGui::BeginItemTooltip()) {
                    stats_distribution_tooltip(r);
                    ImGui::EndTooltip();
                }
                ImGui::PopID();
                // A number its column cuts off shows whole in a tooltip (in place of the row's).
                auto cell = [](const std::string& v) {
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(v.c_str());
                    full_text_tooltip(v);
                };
                cell(format_count(r.count));
                cell(format_duration(r.total_ns));
                cell(format_duration(int64_t(std::llround(r.mean_ns()))));
                cell(format_duration(r.min_ns));
                for (const StatsPercentile& pc : kStatsPercentiles) {
                    if (!ImGui::TableNextColumn()) continue;  // hidden column
                    if (!stats_percentile_known(pc.q, r.count)) {
                        ImGui::TextDisabled("\xE2\x80\x94");
                        ImGui::SetItemTooltip("Too few zones: the %s would be the longest one.", pc.label);
                        continue;
                    }
                    const std::string v = format_duration(r.hist.quantile(pc.q));
                    ImGui::TextUnformatted(v.c_str());
                    full_text_tooltip(v);
                }
                cell(format_duration(r.max_ns));
                ImGui::TableNextColumn();
                const double denom = whole ? double(grand_total) : double(span);
                text_tip(nullptr, "%.1f", denom > 0 ? 100.0 * double(r.total_ns) / denom : 0.0);
            }
        }
        ImGui::EndTable();
    }
}

const StatsRow* App::whole_trace_stats(std::string_view name) {
    name_stats_wanted_ns_ = monotonic_ns();
    if (!name_stats_.has_results()) return nullptr;
    const auto it = name_stats_index_.find(name.empty() ? std::string("<unnamed>") : std::string(name));
    return it == name_stats_index_.end() ? nullptr : &name_stats_.results()[it->second];
}

void App::name_distribution_tooltip(std::string_view name, int64_t this_ns) {
    const StatsRow* r = whole_trace_stats(name);
    ImGui::Separator();
    if (!r) {
        if (name_stats_.running() || !name_stats_.has_results())
            ImGui::TextDisabled("Durations of this name over the whole trace: computing... %.0f %%",
                                name_stats_.progress() * 100);
        else ImGui::TextDisabled("No zone with this name in the whole-trace statistics yet.");
        return;
    }
    ImGui::TextDisabled("All zones with this name (whole trace, all processes):");
    distribution_body(*r, this_ns);
}

// ---------------------------------------------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------------------------------------------
void App::draw_messages_panel() {
    const float fs = ImGui::GetFontSize();
    ImGui::SetNextItemWidth(fs * 14);
    ImGui::InputTextWithHint("##mfilter", "filter text", msg_filter_, sizeof(msg_filter_));
    ImGui::SetItemTooltip("Show only messages containing this text (case-insensitive).");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fs * 8);
    ImGui::Combo("min level", &msg_level_, "Detail\0Normal\0Important\0Critical\0");
    ImGui::SetItemTooltip("Hide messages below this level (Detail < Normal < Important < Critical).");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fs * 9.5f);
    ImGui::Combo("##msg_sev", &msg_severity_, "any severity\0warnings + errors\0errors only\0");
    ImGui::SetItemTooltip(
        "Only messages the program marked as warnings or errors (SVKT_MESSAGE with svkt::Severity::Warning / Error, "
        "...).\n"
        "They are tinted orange / red in the list and in the timeline.");
    ImGui::SameLine();
    ImGui::Checkbox("auto-scroll", &msg_autoscroll_);
    ImGui::SetItemTooltip(
        "While following live data, keep the newest message in view.\nScroll up to stop, back to the bottom to "
        "resume.");
    ImGui::SameLine();
    ImGui::TextDisabled("%s of %s messages%s", format_count(msgs_.rows().size()).c_str(),
                        format_count(msgs_.total_messages()).c_str(), msgs_.building() ? " (updating)" : "");
    draw_message_table("##msgs", 0, msgs_.rows().size(), msg_autoscroll_);
}

void App::draw_message_table(const char* id, size_t begin, size_t end, bool autoscroll) {
    const float fs = ImGui::GetFontSize();
    const auto& rows = msgs_.rows();
    end = std::min(end, rows.size());
    begin = std::min(begin, end);
    // Times as the time axis shows them (View > Time axis). The table's ID differs per form, so that each gets the
    // initial width of its time column.
    const bool wall = timeline_.settings.time_axis != TimeAxis::Relative;
    ImGui::PushID(wall ? "wall" : "rel");
    if (ImGui::BeginTable(id, 4,
                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                              ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, fs * (wall ? 8.5f : 8.0f));
        ImGui::TableSetupColumn("Process / thread", ImGuiTableColumnFlags_WidthFixed, fs * 13);
        ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, fs * 7);
        ImGui::TableSetupColumn("Message", ImGuiTableColumnFlags_WidthStretch);
        headers_row({wall ? "Wall clock time of day, as on the time axis (View > Time axis); hover a time for its date "
                            "and its time from the origin.\nClick a row to show that moment in the timeline."
                          : "Time from the origin, as on the time axis (View > Time axis); hover a time for its wall "
                            "clock.\nClick a row to show that moment in the timeline.",
                     nullptr, nullptr, nullptr});
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(end - begin));
        while (clip.Step()) {
            for (int k = clip.DisplayStart; k < clip.DisplayEnd; ++k) {
                const size_t i = begin + size_t(k);
                const MessageRow& r = rows[i];
                const LogMessage* mp = MessageIndex::resolve(model_, r);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                if (!mp) {
                    ImGui::TextDisabled("(no longer available)");
                    continue;
                }
                const Stream& s = model_.stream(r.stream);
                const LogMessage& m = *mp;
                const int64_t t_tl = s.to_timeline(m.t);  // current alignment, not the one at indexing time
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::Selectable(timeline_.time_label(r.stream, t_tl).c_str(), false,
                                      ImGuiSelectableFlags_SpanAllColumns)) {
                    timeline_.center_on(t_tl, true);
                    timeline_.flash_time(t_tl);
                }
                // The row is one item (the selectable spans it): over the Time column it shows the wall clock, over
                // a process / thread or level that is cut off its whole text, and elsewhere the whole text of a
                // message that is cut off.
                const bool row_hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
                const bool time_hovered = row_hovered && ImGui::TableGetHoveredColumn() == 0;
                if (time_hovered) ImGui::SetTooltip("%s", timeline_.time_label_tip(r.stream, t_tl).c_str());
                ImGui::PopID();
                // Warnings and errors: the row tinted, "warning" / "error" after the level and the text in their
                // colour.
                const proto::Severity sev = m.severity();
                if (is_problem(sev)) ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, col32(severity_rgb(sev), 40));
                ImGui::TableNextColumn();
                const std::string who = s.info.process_name + " / " + timeline_.track_label(m.track);
                ImGui::TextDisabled("%s", who.c_str());
                bool cell_tip = full_text_tooltip(who);
                ImGui::TableNextColumn();
                const std::string level = is_problem(sev) ? std::string(level_name(m.level)) + ", " + severity_name(sev)
                                                          : level_name(m.level);
                ImGui::TextColored(
                    is_problem(sev) ? severity_col4(sev) : ImGui::ColorConvertU32ToFloat4(col32(level_color(m.level))),
                    "%s", level.c_str());
                cell_tip = full_text_tooltip(level) || cell_tip;
                ImGui::TableNextColumn();
                const std::string_view text = model_.message_text(r.stream, m);
                const bool tinted = m.color || is_problem(sev);
                if (tinted)
                    ImGui::PushStyleColor(
                        ImGuiCol_Text, is_problem(sev)
                                           ? severity_col4(sev)
                                           : ImGui::ColorConvertU32ToFloat4(col32(mix_rgb(m.color, 0xffffff, 0.3f))));
                ImGui::TextUnformatted(text.data(), text.data() + text.size());
                if (tinted) ImGui::PopStyleColor();
                // A message longer than its column (or with several lines) is cut off: the whole text on hover.
                const ImVec2 tsz = ImGui::GetItemRectSize();
                if (row_hovered && !time_hovered && !cell_tip &&
                    (tsz.x > ImGui::GetContentRegionAvail().x || tsz.y > fs * 1.5f)) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(fs * 50);
                    ImGui::TextUnformatted(text.data(), text.data() + text.size());
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }
            }
        }
        if (autoscroll && timeline_.follow_live && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - fs * 3)
            ImGui::SetScrollHereY(1.0f);
        ImGui::EndTable();
    }
    ImGui::PopID();
}

void App::draw_message_window() {
    if (!show_msg_window_) return;
    const float fs = ImGui::GetFontSize();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(fs * 46, fs * 16), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - fs * 1.5f, vp->WorkPos.y + fs * 5),
                            ImGuiCond_FirstUseEver, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.94f);
    if (!ImGui::Begin("Messages in view###msg_window", &show_msg_window_, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    // The time span: the selected range, else what the timeline shows.
    const Timeline& tl = timeline_;
    const bool range = tl.has_range();
    const int64_t t0 = range ? tl.range_begin() : tl.view_begin(), t1 = range ? tl.range_end() : tl.view_end();
    const auto& rows = msgs_.rows();
    const auto by_time = [](const MessageRow& r, int64_t t) { return r.t_tl < t; };
    const size_t begin = size_t(std::lower_bound(rows.begin(), rows.end(), t0, by_time) - rows.begin());
    const size_t end =
        size_t(std::lower_bound(rows.begin() + ptrdiff_t(begin), rows.end(), sat_add(t1, 1), by_time) - rows.begin());
    ImGui::SetNextItemWidth(fs * 10);
    ImGui::InputTextWithHint("##mw_filter", "filter text", msg_filter_, sizeof(msg_filter_));
    ImGui::SetItemTooltip(
        "Show only messages containing this text (case-insensitive).\nShared with the Messages tab, "
        "as its level and severity filters are.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fs * 9.5f);
    ImGui::Combo("##mw_sev", &msg_severity_, "any severity\0warnings + errors\0errors only\0");
    ImGui::SetItemTooltip("Only messages the program marked as warnings or errors (shared with the Messages tab).");
    ImGui::SameLine();
    ImGui::TextDisabled("%s in the %s%s", format_count(end - begin).c_str(), range ? "selected range" : "visible time",
                        msgs_.building() ? " (updating)" : "");
    ImGui::SetItemTooltip(
        "Messages of all processes between %s and %s: the selected time range,\nor while there is none, the time the "
        "timeline shows (follows zooming and panning).\nFilters as in the Messages tab (also its minimum level).",
        tl.time_label(kNone, t0).c_str(), tl.time_label(kNone, t1).c_str());
    if (begin == end) {
        ImGui::TextDisabled("%s", msgs_.building() && rows.empty() ? "Indexing messages..."
                                  : range                          ? "No messages in the selected range."
                                                                   : "No messages in view.");
    } else {
        draw_message_table("##mw_table", begin, end, true);
    }
    ImGui::End();
}

// ---------------------------------------------------------------------------------------------------------------
// Find
// ---------------------------------------------------------------------------------------------------------------
void App::start_find() {
    find_pending_ = false;
    find_.start(model_, find_query_, find_exact_, find_fibers_, find_keep_, find_args_, find_skip_streams(),
                static_cast<proto::Severity>(find_severity_));
}

std::vector<uint32_t> App::find_skip_streams() const {
    std::vector<uint32_t> skip;
    if (find_hidden_) return skip;
    for (uint32_t si = 0; si < model_.streams().size(); ++si)
        if (!timeline_.stream_visible(si)) skip.push_back(si);
    return skip;
}

namespace {

// The arguments of a zone as "key=value, key=value" for the Find table, those matching the query first (when the
// search covers arguments). Bounded: a zone can carry 255 arguments with long strings.
std::string find_args_text(const TraceModel& m, uint32_t stream, const Zone& z, const FindJob& fj) {
    constexpr size_t kMaxBytes = 2000;
    std::string out;
    if (!z.payload) return out;
    bool more = false;
    auto add = [&](const Arg& a) {
        if (out.size() >= kMaxBytes) {
            more = true;
            return false;
        }
        if (!out.empty()) out += ", ";
        out.append(a.key.data(), a.key.size());
        out += '=';
        out += format_arg_value(a);
        return true;
    };
    const bool sorted = fj.args();
    if (sorted) m.for_each_arg(stream, z.payload, [&](const Arg& a) { return !fj.arg_matches(a) || add(a); });
    m.for_each_arg(stream, z.payload, [&](const Arg& a) { return (sorted && fj.arg_matches(a)) || add(a); });
    if (out.size() > kMaxBytes) {
        out.resize(utf8_prefix_bytes(out, kMaxBytes));  // (cut between characters)
        more = true;
    }
    if (more) out += " ...";
    return out;
}

}  // namespace

void App::draw_find_panel() {
    const float fs = ImGui::GetFontSize();
    if (focus_find_) {
        ImGui::SetKeyboardFocusHere();
        focus_find_ = false;
    }
    ImGui::SetNextItemWidth(fs * 16);
    const bool enter =
        ImGui::InputTextWithHint("##find", find_args_ ? "zone name or argument" : "zone name (substring)", find_query_,
                                 sizeof(find_query_), ImGuiInputTextFlags_EnterReturnsTrue);
    // Search as you type once the query has been unchanged for a moment (update_jobs); Enter / Find search now.
    if (ImGui::IsItemEdited()) {
        find_pending_ = true;
        find_edit_ns_ = monotonic_ns();
    }
    ImGui::SetItemTooltip(find_args_
                              ? "Part of a zone name, or of an argument's key or value, case-insensitive (Ctrl+F).\n"
                                "key=value finds an argument with that value, e.g. camera=left. Searches as you type."
                              : "Part of a zone name, case-insensitive (Ctrl+F). Searches as you type.");
    ImGui::SameLine();
    // A search by name (find_name) stays one when only the fiber slices, hidden processes or severity change; the
    // text options and the field go back to a text search.
    bool text_search = ImGui::Button("Find") || enter;
    ImGui::SetItemTooltip("Search now (Enter).");
    ImGui::SameLine();
    text_search |= ImGui::Checkbox("exact", &find_exact_);
    ImGui::SetItemTooltip(
        "Match the whole name (or an argument's whole key, value or key=value), not a part of it.\n"
        "Still case-insensitive.");
    ImGui::SameLine();
    text_search |= ImGui::Checkbox("args", &find_args_);
    ImGui::SetItemTooltip(
        "Also find zones by their arguments: the key / value pairs recorded with a zone\n"
        "(a key, a value as the Arguments column shows it, or key=value).");
    ImGui::SameLine();
    bool search_now = ImGui::Checkbox("fiber slices", &find_fibers_);
    ImGui::SetItemTooltip("Also find fiber slices: the spans in which a thread ran a fiber, named after the fiber.");
    ImGui::SameLine();
    search_now |= ImGui::Checkbox("hidden processes", &find_hidden_);
    ImGui::SetItemTooltip(
        "Also search the processes hidden in the timeline (View > Processes, or the checkbox in Sources).\n"
        "Selecting a match there shows its process again.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fs * 9.5f);
    search_now |= ImGui::Combo("##find_sev", &find_severity_, "any severity\0warnings + errors\0errors only\0");
    ImGui::SetItemTooltip(
        "Only zones the program marked as warnings or errors (SVKT_WARN, SVKT_ERROR, a zone's .severity(), ...).\n"
        "With an empty search text: all such zones.");
    if (text_search || (search_now && !find_.by_name())) start_find();
    else if (search_now)
        find_.start_name(model_, find_.query(), find_fibers_, find_keep_, find_skip_streams(),
                         static_cast<proto::Severity>(find_severity_));
    const auto& hits = find_.hits();
    // Prev / next relative to the selection (or the view centre).
    auto navigate = [&](int dir) {
        if (hits.empty()) return;
        int64_t ref_t = mid_point(timeline_.view_begin(), timeline_.view_end());
        if (const Zone* z = timeline_.selected().valid() ? model_.resolve(timeline_.selected()) : nullptr)
            ref_t = model_.stream(model_.track(timeline_.selected().track).stream).to_timeline(z->begin);
        auto it = std::upper_bound(hits.begin(), hits.end(), ref_t,
                                   [](int64_t t, const FindHit& h) { return t < h.begin_tl; });
        size_t idx;
        if (dir > 0) idx = it == hits.end() ? 0 : size_t(it - hits.begin());
        else {
            size_t k = size_t(it - hits.begin());
            while (k > 0 && hits[k - 1].begin_tl >= ref_t) --k;
            idx = k == 0 ? hits.size() - 1 : k - 1;
        }
        timeline_.select(hits[idx].ref, true);
        timeline_.zoom_to_zone(hits[idx].ref, true);
    };
    ImGui::SameLine();
    ImGui::BeginDisabled(hits.empty() || find_.running());
    if (ImGui::ArrowButton("##prev", ImGuiDir_Left)) navigate(-1);
    ImGui::SetItemTooltip("Select and zoom to the previous match before the selected zone (or the view centre).");
    ImGui::SameLine();
    if (ImGui::ArrowButton("##next", ImGuiDir_Right)) navigate(+1);
    ImGui::SetItemTooltip("Select and zoom to the next match after the selected zone (or the view centre).");
    ImGui::EndDisabled();
    if (find_.running()) {
        ImGui::SameLine();
        ImGui::ProgressBar(float(find_.progress()), ImVec2(fs * 10, 0), "searching...");
        return;
    }
    if (!find_.has_results() || !find_.active()) {
        ImGui::TextDisabled(
            "Search zone names%s across all %sprocesses (case-insensitive), or list the warnings and errors (the "
            "severity filter alone). Click Begin or Duration to sort the results.",
            find_args_ ? " and arguments" : "", find_hidden_ ? "" : "shown ");
        return;
    }
    // What was searched: the query and / or the severity filter.
    std::string what = find_.by_name() ? (find_.query().empty() ? "unnamed zones" : "name '" + find_.query() + "'")
                       : find_.query().empty() ? std::string()
                                               : "'" + find_.query() + "'";
    if (find_.min_severity() != proto::Severity::Info)
        what += std::string(what.empty() ? "" : ", ") +
                (find_.min_severity() == proto::Severity::Error ? "errors only" : "warnings and errors");
    char trunc[64] = "";
    if (find_.truncated()) {
        static constexpr const char* kKept[] = {"earliest", "latest", "shortest", "longest"};
        std::snprintf(trunc, sizeof(trunc), "  (list shows the %s %s)", format_count(hits.size()).c_str(),
                      kKept[size_t(find_.keep())]);
    }
    // (How many of the matches are zones found through an argument, when the search covered arguments.)
    std::string by_arg;
    if (find_.args() && find_.matches_by_arg() > 0)
        by_arg = " (" + format_count(find_.matches_by_arg()) + " by argument)";
    // (Hidden processes left out of the search.)
    char skipped[64] = "";
    if (const size_t n = find_.skip_streams().size())
        std::snprintf(skipped, sizeof(skipped), "  (%zu hidden process%s not searched)", n, n == 1 ? "" : "es");
    text_disabled_tip(
        nullptr, "%s: %s matches%s, total %s, mean %s, min %s, max %s%s%s", what.c_str(),
        format_count(find_.total_matches()).c_str(), by_arg.c_str(), format_duration(find_.total_ns()).c_str(),
        format_duration(find_.total_matches() ? find_.total_ns() / int64_t(find_.total_matches()) : 0).c_str(),
        format_duration(find_.min_ns()).c_str(), format_duration(find_.max_ns()).c_str(), trunc, skipped);
    if (ImGui::BeginTable("##hits", 7,
                          ImGuiTableFlags_Sortable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoSort, fs * 4);
        ImGui::TableSetupColumn("Begin", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultSort, fs * 8);
        ImGui::TableSetupColumn("Duration",
                                ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, fs * 6);
        ImGui::TableSetupColumn("Severity", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoSort, fs * 4.5f);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoSort);
        ImGui::TableSetupColumn("Arguments", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoSort);
        ImGui::TableSetupColumn("Process / track", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoSort);
        headers_row({"Click a row to select the zone and zoom to it.",
                     "Time from the origin (hover a time for its wall clock).\n"
                     "Click to sort by time (again: latest first).",
                     "Click to sort by duration (again: shortest first).",
                     "Warning or error, as the program marked the zone (empty: neither).\n"
                     "The filter right of the search options lists only those.",
                     nullptr,
                     "The zone's arguments (key=value), those matching the search first.\n"
                     "Dimmed: the zone was found by its name.",
                     nullptr});
        // hits are sorted by begin; the display order is an index sorted by the header's sort spec (stable, so
        // equal durations stay in time order).
        ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs();
        if (specs && specs->SpecsDirty) {
            find_sort_dirty_ = true;
            specs->SpecsDirty = false;
            if (specs->SpecsCount > 0) {
                const ImGuiTableColumnSortSpecs& sp = specs->Specs[0];
                const bool asc = sp.SortDirection == ImGuiSortDirection_Ascending;
                find_keep_ = sp.ColumnIndex == 2 ? (asc ? FindJob::Keep::Shortest : FindJob::Keep::Longest)
                                                 : (asc ? FindJob::Keep::Earliest : FindJob::Keep::Latest);
            }
        }
        // A truncated list holds only the first kMaxHits of the order it was searched with: search again for the
        // first ones of the new order.
        if (find_.truncated() && find_.keep() != find_keep_) {
            find_.restart(model_, find_keep_, find_.skip_streams());
            ImGui::EndTable();
            return;
        }
        if (find_sort_dirty_ || find_order_gen_ != find_.generation() || find_order_.size() != hits.size()) {
            find_order_.resize(hits.size());
            for (uint32_t i = 0; i < hits.size(); ++i) find_order_[i] = i;
            if (specs && specs->SpecsCount > 0) {
                const ImGuiTableColumnSortSpecs& sp = specs->Specs[0];
                const bool asc = sp.SortDirection == ImGuiSortDirection_Ascending;
                if (sp.ColumnIndex == 2)
                    std::stable_sort(find_order_.begin(), find_order_.end(), [&](uint32_t a, uint32_t b) {
                        return asc ? hits[a].duration < hits[b].duration : hits[a].duration > hits[b].duration;
                    });
                else if (!asc) std::reverse(find_order_.begin(), find_order_.end());
            }
            find_order_gen_ = find_.generation();
            find_sort_dirty_ = false;
        }
        ImGuiListClipper clip;
        clip.Begin(static_cast<int>(find_order_.size()));
        while (clip.Step()) {
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                const FindHit& h = hits[find_order_[size_t(i)]];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(i);
                const bool sel = timeline_.selected() == h.ref;
                char idx[32];
                std::snprintf(idx, sizeof(idx), "%d", i + 1);
                if (ImGui::Selectable(idx, sel, ImGuiSelectableFlags_SpanAllColumns)) {
                    timeline_.select(h.ref, true);
                    timeline_.zoom_to_zone(h.ref, true);
                }
                zone_link(timeline_, h.ref);  // (hover mark and menu; a click already selects and zooms)
                // The row is one item (the selectable spans it): the wall clock shows over the Begin column only
                // (below the whole time, if that is cut off); the other cells show their whole text when cut off.
                const bool row_hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
                const bool begin_hovered = row_hovered && ImGui::TableGetHoveredColumn() == 1;
                const bool name_hovered = row_hovered && ImGui::TableGetHoveredColumn() == 4;
                ImGui::PopID();
                // Warnings and errors: a tint over the row.
                if (is_problem(h.severity))
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, col32(severity_rgb(h.severity), 38));
                ImGui::TableNextColumn();
                const std::string begin = format_timestamp(sat_sub(h.begin_tl, timeline_.origin()));
                ImGui::TextUnformatted(begin.c_str());
                time_tooltip(begin_hovered, timeline_,
                             h.ref.track < model_.tracks().size() ? model_.track(h.ref.track).stream : UINT32_MAX,
                             h.begin_tl, 6, item_cut_off() ? begin.c_str() : nullptr);
                ImGui::TableNextColumn();
                const std::string duration = format_duration(h.duration);
                ImGui::TextUnformatted(duration.c_str());
                full_text_tooltip(duration);
                ImGui::TableNextColumn();
                if (is_problem(h.severity)) {
                    ImGui::TextColored(severity_col4(h.severity), "%s", severity_name(h.severity));
                    full_text_tooltip(severity_name(h.severity));
                }
                ImGui::TableNextColumn();
                if (h.ref.track < model_.tracks().size()) {
                    const Zone* z = model_.resolve(h.ref);
                    const std::string_view n = z ? model_.zone_name(*z) : model_.str(h.name);
                    ImGui::TextUnformatted(n.data(), n.data() + n.size());
                    // The whole name and the whole-trace distribution of the name (not for fiber slices: the
                    // statistics leave them out).
                    if (name_hovered && !(z && (z->flags & zflags::FiberSlice))) {
                        ImGui::BeginTooltip();
                        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 50);
                        ImGui::TextUnformatted(n.data(), n.data() + n.size());
                        ImGui::PopTextWrapPos();
                        name_distribution_tooltip(n, h.duration);
                        ImGui::EndTooltip();
                    } else {
                        full_text_tooltip(n);
                    }
                    ImGui::TableNextColumn();
                    const Track& t = model_.track(h.ref.track);
                    if (z && z->payload) {
                        // Found by an argument: as bright as the name; otherwise they are context only.
                        const std::string args = find_args_text(model_, t.stream, *z, find_);
                        if (!h.by_arg) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetColorU32(ImGuiCol_TextDisabled));
                        ImGui::TextUnformatted(args.data(), args.data() + args.size());
                        if (!h.by_arg) ImGui::PopStyleColor();
                        full_text_tooltip(args);
                    }
                    ImGui::TableNextColumn();
                    text_disabled_tip(nullptr, "%s / %s", model_.stream(t.stream).info.process_name.c_str(),
                                      timeline_.track_label(h.ref.track).c_str());
                } else {
                    ImGui::TableNextColumn();
                    ImGui::TableNextColumn();
                }
            }
        }
        ImGui::EndTable();
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Log
// ---------------------------------------------------------------------------------------------------------------
void App::draw_log_panel() {
    if (ImGui::SmallButton("Clear")) log_.clear();
    ImGui::SetItemTooltip("Empty the log (the trace data is not affected).");
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy")) {
        std::string all;
        for (const auto& l : log_) all += l + "\n";
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::SetItemTooltip("Copy the whole log to the clipboard.");
    ImGui::BeginChild("##logscroll", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    ImGuiListClipper clip;
    clip.Begin(static_cast<int>(log_.size()));
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) ImGui::TextUnformatted(log_[size_t(i)].c_str());
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - ImGui::GetFontSize() * 2) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
}

}  // namespace svkt::viewer
