// SVKT viewer: the timeline (DESIGN 4 "Timeline", "Rendering", "Flows").
//
// One shared time axis (the model's timeline = consumer monotonic ns). Process groups (streams) are stacked
// vertically and contain, in order: frame-set rows, thread tracks (one row per nesting depth, overflow rows, open
// zones; threads of one name grouped under a collapsible header), fibers (grouped by coroutine function / name; each group is a header row with an "alive fibers" strip and,
// expanded, its fibers packed into rows by interval colouring of their lifetimes, as many rows as needed) and counter
// plots.
//
// Rendering cost is bounded by pixels, not events: only rows inside the scrolled viewport are queried, each row uses
// ZoneLane::for_each_lod (binary search to the visible range, sub-pixel zones merged into runs), instants/frames/
// messages are clustered and counters use the min/max pyramid. Text is drawn only when it fits.
//
// All state here is UI-thread only.
#pragma once

#include "format.hpp"
#include "severity.hpp"

#include <imgui.h>
#include <svkt/reader/model.hpp>
#include <svkt/reader/related.hpp>
#include <svkt/reader/wall_clock.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace svkt::viewer {

// What the time ruler shows: seconds from the origin, or the approximate wall clock in the viewer's local time zone
// or in UTC (from the producers' clock samples, TraceModel::timeline_wall_clock_ns).
enum class TimeAxis : uint8_t { Relative, LocalTime, Utc };

struct TimelineSettings {
    TimeAxis time_axis = TimeAxis::Relative;
    float lod_px = 2.0f;            // zones narrower than this many pixels are merged into runs
    bool show_fiber_slices = true;  // FiberSlice zones on OS-thread tracks
    bool show_empty_tracks = false;
    // Lay out only what has something in the view's time range (as Tracy does): threads and fibers without zones,
    // open zones or instants in view are hidden, fiber groups and fiber rows without a fiber alive in view too, and
    // depth rows below the deepest zone in view are dropped. The selection's track and arranged tracks stay.
    bool hide_idle_tracks = true;
    // With hide_idle_tracks, while the view moves (dragging, wheel zoom, keys, following live): a thread, depth row or
    // fiber row that goes idle stays laid out this long (seconds; 0 = removed at once), so that panning back and forth
    // does not make rows flicker in and out. Jumps (fit, zoom to range or zone) lay out the new view at once.
    float idle_linger_s = 1.0f;
    bool all_flows_in_view = false;
    // The name of each flow point (what it is: "create", "await", "wake", ...) next to the point, for every flow
    // drawn. Points without a name (in a zone's flows block, SVKT_FLOW_*) get none.
    bool flow_labels = false;
    // The selection, the hovered zone and the hovered flow pulse in brightness (redraws ~30 times a second while
    // something highlighted is in view).
    bool animate_highlights = true;
    // Fiber groups with at most this many fibers alive at once start expanded (the user's choice per group wins).
    uint32_t fiber_group_auto_open = 4;
    uint32_t max_flows_in_view = 400;
    uint32_t max_depth_shown = 0;  // 0 = all depths; otherwise deeper rows of a track are hidden ("+N" on its label)
    // Next / previous problem (Timeline::goto_problem): errors only (else warnings and errors), and only on the track of
    // the selection / the current problem item.
    bool problems_errors_only = false;
    bool problems_this_track = false;
    // A process's header row (name, message markers) stays at the top of the tracks area while its tracks are
    // scrolled past, until the next process's header pushes it out.
    bool sticky_process_headers = true;
    // Pinned in every process, by name, in band order (top to bottom; Timeline::pins): "counter:NAME" (counter
    // plots), "thread:NAME" (thread tracks named so) and "fibers:KEY" (a fiber group). Pins in one process are not
    // kept (Timeline::Pin). Hidden counter plots are not drawn; a counter name is pinned or hidden, not both.
    std::vector<std::string> pinned;
    std::vector<std::string> hidden_counters;
    // Highest the pinned band may get, as a share of the tracks area (drag its bottom edge; it scrolls when its
    // items need more).
    float pinned_band_share = 0.45f;
    // Not a timeline setting, but remembered with them: the machines whose producers the Sources panel lists over
    // ssh, as "ssh://[user@]host" (App::add_remote_host).
    std::vector<std::string> remote_hosts;
    // Not timeline settings either (View > Settings, used by App): the time per frame spent ingesting, and the
    // model's memory budget in MiB (0 = none), as applied (App::draw_dialogs), not the field while it is typed in.
    float ingest_budget_ms = 6.0f;
    float memory_budget_mib = 0;
    // Nor this (App::auth_for): the private key file for producers that require authentication ("" = the default key
    // file). The only credential kept between runs; passwords and tokens never are.
    std::string auth_key_file;

    // (Persisted between runs by prefs.cpp: a new field needs its entry there.)
    bool operator==(const TimelineSettings&) const = default;
};

// What the mouse is over (filled while drawing, used for tooltips and clicks).
struct Hover {
    enum class Kind : uint8_t {
        None,
        Zone,
        Merged,
        Instant,
        Instants,
        Counter,
        Frame,
        Message,
        Messages,
        Shading,
        ProcessHeader,
        TrackLabel,
        FiberGroup,
        ThreadGroup
    };
    Kind kind = Kind::None;
    reader::ZoneRef ref;  // Zone
    reader::Zone zone;    // copy of the hovered zone (Zone) or the first zone of a run (Merged)
    uint32_t stream = reader::kNone;
    uint32_t track = reader::kNone;
    uint32_t index = 0;                       // frame set / counter / fiber group / thread group index
    uint64_t count = 0;                       // Merged / clusters; FiberGroup: fibers alive at t0; ThreadGroup: busy
    int64_t t0 = 0, t1 = 0;                   // timeline extent of the hovered item
    double v_min = 0, v_max = 0, v_last = 0;  // Counter
    reader::Instant instant;                  // Instant
    reader::LogMessage message;               // Message
    std::string text;                         // Shading description
    bool open = false;                        // Zone is an open zone
    // Merged / Instants / Messages: the highest severity found among the items (Zone, Instant, Message: their own).
    proto::Severity severity = proto::Severity::Info;
};

struct DrawStats {
    uint32_t rows_drawn = 0;
    uint32_t items = 0;  // zone rects (individual + merged runs)
    uint32_t merged = 0;
    uint32_t labels = 0;       // zone names drawn
    uint32_t flows = 0;        // flow arrows
    uint32_t flow_labels = 0;  // flow point names drawn (settings.flow_labels)
    uint32_t fiber_marks = 0;  // fiber slice <-> fiber marks (draw_fiber_links)
    uint32_t fiber_links = 0;  // pairs of dashed connectors between them
    double ms = 0;             // CPU time spent in Timeline::draw
};

class Timeline {
public:
    explicit Timeline(reader::TraceModel& model);

    // Draws the toolbar-less timeline (ruler, overview, tracks) into the current window's remaining region.
    void draw(const ImVec2& size);

    // ---- view control ----
    void fit_all(bool animate = true);
    // Moves the view (no user intent: auto-fit and follow-live may move it again). User actions go through
    // zoom_to_range / zoom_to_zone / center_on, which turn both off.
    void zoom_to(int64_t t0, int64_t t1, bool animate = true);
    // "Zoom to range" (Z, toolbar, View menu): zooms onto the selected time range, if any.
    void zoom_to_range();
    // Zooms the time axis onto the zone and scrolls its row into view (as select() with reveal does).
    void zoom_to_zone(const reader::ZoneRef& ref, bool animate = true);
    void center_on(int64_t t, bool animate = true);
    void set_view(int64_t start, double ns_per_px);  // immediate, no animation (selftest)
    // Rebuilds the layout at the next frame, with the fibers packed anew (for tests; the viewer itself never calls
    // it). Without it the rows follow a view change (hide_idle_tracks) at the throttled rate of build_layout, and new
    // data of known fibers the re-pack rate of pack_fibers: a headless test that jumps the view or loads data and
    // draws a few frames may see old rows on a loaded machine.
    void invalidate_layout() {
        layout_dirty_ = true;
        for (GroupState& g : groups_) g.pack_sig = ~0ull;
    }
    void zoom_at(double factor, float x_px);  // factor < 1 zooms in, around x (pixels from area left)
    // Mouse wheel zoom around x: a short animation; notches during it compound onto its target.
    void wheel_zoom(float wheel, float x_px);
    void pan_px(double dx);
    int64_t view_begin() const { return start_; }
    int64_t view_end() const;
    double ns_per_px() const { return npp_; }
    float area_width() const { return area_w_; }
    // The label column (track names, left of the timeline area): its width, and the screen x where the area begins.
    // The divider between them is a splitter: drag to resize, double-click for kDefaultLabelWidth. draw() keeps the
    // width between 8 font sizes and half of the timeline.
    static constexpr float kDefaultLabelWidth = 230.0f;
    float label_width() const { return label_w_; }
    void set_label_width(float w) { label_w_ = w; }
    // Scrolls the track rows to `y` pixels from their top (from the next frame on; screenshots).
    void scroll_tracks_to(float y) { pending_scroll_ = std::max(0.0f, y); }
    float area_left() const { return area_x0_; }
    // Where keyboard zoom anchors (pixels from area left): the mouse while it is over the timeline, else the center.
    float zoom_anchor_x() const { return zoom_anchor_x_; }
    bool user_navigated() const { return user_navigated_; }
    void set_auto_fit(bool v) { auto_fit_ = v; }

    bool follow_live = false;
    TimelineSettings settings;

    // ---- selection ----
    const reader::ZoneRef& selected() const { return selected_; }
    void select(const reader::ZoneRef& ref, bool reveal);
    // Shows a zone in the timeline without selecting it (as select() with reveal): brings it into the time range,
    // shows its process and its name again if they are hidden, leaves the focus on an arrangement that does not hold
    // its track, expands its fiber group and scrolls to its row (draw() does the layout part). The zone is then marked
    // briefly (a ring closing in on it), so the eye finds where the view went.
    // `toward` (optional, e.g. the next zone of a flow): a second row to show as well when both fit on screen; when
    // they do not, the zone's row goes near the edge of the view away from it, so that the view shows more of the
    // direction towards it.
    void reveal(const reader::ZoneRef& ref, const reader::ZoneRef& toward = {});
    // Shows a flow: the time range of all its points (zoomed out only if needed) and, when they fit on screen, the
    // rows of its first and last zone (as reveal(first, last)); the flow is drawn emphasized for a moment.
    void reveal_flow(uint64_t id);
    // Scrolls the rows (vertically only, the time range stays) to a thread name's track or a fiber group (Threads and
    // fibers list: double-click, context menu); its label is then marked briefly. A name with several of them (a
    // thread name in several processes, threads sharing a name, a fiber group per process): the first one from the
    // top, and on each further call for the same name the next one below the last one gone to (then from the top
    // again). The name is shown again if hidden; when none of its tracks is laid out, the focus on an arrangement is
    // left and a hidden process holding it is shown. Tracks idle in the view (hide_idle_tracks) are not laid out:
    // then nothing scrolls. draw() does it, in the next frame.
    void go_to_name(bool fiber, std::string_view name) {
        goto_fiber_ = fiber;
        goto_name_ = name;
        goto_pending_ = true;
    }
    // Panel hover, for this frame: a panel item under the mouse that stands for a flow, a zone or a time (a flow point
    // not bound to a zone). The next draw() shows that flow emphasized over the others and marks the zone (a white
    // outline) or the time (a line).
    void hover_flow(uint64_t id) {
        panel_flow_ = id;
        panel_flow_set_ = true;
    }
    // Selects (and reveals) the fiber's own outermost zone in the middle of a fiber slice; false if there is none.
    bool select_fiber_of_slice(const reader::ZoneRef& slice);
    // Fiber track whose row label is marked in this frame (a hovered slice's fiber, else the selected slice's), or
    // reader::kNone.
    uint32_t linked_fiber() const { return link_fiber_; }
    void hover_zone(const reader::ZoneRef& ref) {
        panel_zone_ = ref;
        panel_mark_ = PanelMark::Zone;
    }
    void hover_time(int64_t t_timeline) {
        panel_t_ = t_timeline;
        panel_mark_ = PanelMark::Time;
    }
    // Opens the zone menu (as a right-click on the zone in the timeline does) for a panel item that stands for a
    // zone, with "Show in timeline" on top; "Select" there also brings the zone into view.
    void open_zone_menu(const reader::ZoneRef& ref) {
        ctx_ref_ = ref;
        ctx_from_panel_ = true;
        open_ctx_ = true;
    }
    // A reveal mark, a new selection's pulse or a flashed time is fading out (the window must keep redrawing).
    bool flashing() const;
    // Something highlighted was drawn in the last frame and animates (settings.animate_highlights): the window
    // should keep redrawing at a modest rate.
    bool highlight_animating() const { return settings.animate_highlights && animated_; }
    void clear_selection() {
        selected_ = {};
        problem_ = {};
    }
    // Selection history (Back / Forward, as in a browser: the mouse's back / forward buttons, Alt+Left / Alt+Right,
    // toolbar, View menu). Every new selection is recorded: a zone (select()), or a problem item that is not a zone
    // (goto_problem); clearing the selection is not. Back / forward select the entry again and reveal it (the view
    // moves to it at the same zoom, zoomed out to a zone wider than the view). Back from a cleared selection returns
    // to the last selection; a new selection after going back drops the entries ahead. Entries whose zone is no
    // longer held (evicted) are skipped. Bounded (kHistoryMax); cleared with the model.
    bool can_go_back() const { return history_target(false) != kNoEntry; }
    bool can_go_forward() const { return history_target(true) != kNoEntry; }
    // False if there is nothing to go to.
    bool go_back() { return history_step(false); }
    bool go_forward() { return history_step(true); }
    static constexpr size_t kHistoryMax = 200;
    size_t history_size() const { return history_.size(); }
    // Related zones of the selection (reader::RelatedSearch: preceding / following / connected through nesting and
    // flow arrows). A search starts on request (the Selection panel requests the counts it shows) and runs
    // time-budgeted inside draw(); a new selection stops them. Live data: a finished search is refreshed in the
    // background (rate-limited by its cost) and swapped in when done, so counts and highlights do not flicker.
    struct RelatedState {
        reader::RelatedSearch cur, next;
        bool active = false, refreshing = false;
        size_t max_zones = 0;                    // zone limit of cur / next
        uint64_t done_ns = 0;                    // when cur finished (0: still running)
        uint64_t cost_ns = 0, next_cost_ns = 0;  // time spent in run() for cur / next
        uint64_t serial = 0;                     // changes whenever cur is reset or replaced
        // cur stopped at its zone limit (more zones exist).
        bool at_limit() const { return cur.truncated() && cur.zones().size() >= max_zones; }
    };
    // Zone limit of a search that only counts (a direction that is not highlighted): cheap enough to run for every
    // selection. Connected in particular often reaches most of the trace (through a long-lived outer zone).
    static constexpr size_t kRelatedCountLimit = 1000;
    const RelatedState& related(reader::RelatedDirection d) const { return related_[int(d)]; }
    // Starts the search of a direction for the selection unless one with at least this zone limit runs or ran (a
    // smaller one restarts with the larger limit). Highlighting and arranging use the full limit.
    void request_related(reader::RelatedDirection d, size_t max_zones = reader::RelatedSearch::kDefaultMaxZones);
    // Highlighted directions (bit 1 << RelatedDirection, any combination). Sticky: kept when the selection changes,
    // and their searches start for every new selection (also while the Selection panel is hidden).
    void set_related_mask(unsigned mask) { related_mask_ = mask & 7u; }
    unsigned related_mask() const { return related_mask_; }
    // Outline color of a direction (0xRRGGBB): preceding cyan, following orange, connected violet.
    static uint32_t related_rgb(reader::RelatedDirection d);
    // Process metrics the tracing library records ("sys.*" counters, Config::metrics_interval_ms): shown under
    // their own header below the application's counters.
    static bool is_system_counter(std::string_view name) { return name.substr(0, 4) == "sys."; }
    // What a process metric measures (for tooltips); nullptr for a name the viewer does not know.
    static const char* system_counter_help(std::string_view name);
    // The highest value a whole-machine metric can reach on the producer's machine, from its SystemInfo (PROTOCOL
    // 4): installed RAM for sys.machine.mem.used MiB, logical CPUs x 100 for sys.machine.cpu %. 0 = none (other
    // counters, or no SystemInfo). The plot scale starts there, so the plot shows how full the machine is.
    static double system_counter_ceiling(std::string_view name, const reader::StreamInfo& info);
    // The producer machine in a few lines for tooltips and the Sources panel ("" without a SystemInfo):
    // os, cpu with its logical processors, RAM; further keys as "key: value".
    static std::string system_summary(const reader::StreamInfo& info);
    // ---- pinned band (DESIGN 4 "Pinned band") ----
    // Counter plots, thread tracks and fiber groups pinned to a band at the top of the tracks area that does not
    // scroll, in the order of pins() (the user sorts it: drag a label in the band, or its menu). A pin in all
    // processes goes by name (kept for the next start, settings.pinned) and stands for that item in every shown
    // process, in process order; a pin in one process lasts until the viewer closes or the data is cleared. Pinning
    // in all processes replaces the item's pins in one process (at the place of the first), unpinning there drops
    // them too; pinning a name shows it again (counter plots, thread names, fiber groups).
    enum class PinKind : uint8_t { Counter, Thread, Fibers };
    struct Pin {
        PinKind kind = PinKind::Counter;
        uint32_t stream = reader::kNone;  // kNone: in all processes, by name
        uint32_t track = reader::kNone;   // Thread in one process: that thread track (the name: its current label)
        std::string name;                 // counter name, thread name (track_label) or fiber group key
        bool operator==(const Pin&) const = default;
    };
    const std::vector<Pin>& pins() const { return pins_; }
    // Moves the pin at `from` to index `to` (both into pins()): what is shown for it moves with it.
    void move_pin(size_t from, size_t to);
    // Removes the pin at this index (a pin in all processes: everywhere).
    void remove_pin(size_t index);
    // Opens the list of all pins (also those that do not fit in the band): unpin, reorder. The band's "+N pinned"
    // badge and the menus of its labels open it.
    void open_pinned_list() { open_pins_list_ = true; }
    // Height of the line at the bottom of the band (part of pinned_height()).
    static constexpr float kBandEdge = 4.0f;
    // Its settings.pinned text ("counter:NAME", ...), and back (false: not a pin text).
    static std::string pin_text(PinKind kind, std::string_view name);
    static bool parse_pin_text(std::string_view text, PinKind& kind, std::string& name);
    // Counter plots: hidden by name (settings.hidden_counters); hiding a name unpins it everywhere.
    bool counter_pinned(std::string_view name) const;  // in all processes
    bool counter_hidden(std::string_view name) const;
    // Pinned in this process, in all processes or in this one only.
    bool counter_pinned_in(uint32_t stream, std::string_view name) const;
    void set_counter_pinned(std::string_view name, bool pinned);
    // In this process only: pinning a name pinned in all processes keeps it pinned here only; unpinning it keeps it
    // pinned in the other processes that have it (as one-process pins).
    void set_counter_pinned_in(uint32_t stream, std::string_view name, bool pinned);
    void set_counter_hidden(std::string_view name, bool hidden);
    // Fiber groups, by key: as counter plots (in all processes / in this one).
    bool fibers_pinned(std::string_view key) const;
    bool fibers_pinned_in(uint32_t stream, std::string_view key) const;
    void set_fibers_pinned(std::string_view key, bool pinned);
    void set_fibers_pinned_in(uint32_t stream, std::string_view key, bool pinned);
    // Thread tracks: one thread (in its process), or every thread of a name in all processes (track_label).
    // Pinning a name replaces the pins of its threads one by one. For a thread pinned by its name, the name's pin
    // becomes pins of single threads in its place: set_thread_pinned(track, true) keeps this thread only, false
    // every other thread of the name.
    bool thread_name_pinned(std::string_view name) const;
    bool thread_pinned(uint32_t track) const;  // this thread, or by its name
    void set_thread_name_pinned(std::string_view name, bool pinned);
    void set_thread_pinned(uint32_t track, bool pinned);
    // In the band as of the last layout (a thread track, or a fiber of a pinned group).
    bool track_in_band(uint32_t track) const;
    // Height of the pinned band in the last frame (0: nothing pinned in a shown process).
    float pinned_height() const { return pin_h_; }
    // Items of the band out of its view in the last frame ("+N pinned"; the band scrolls).
    size_t pinned_left_out() const { return pin_left_out_; }
    // The band's own scroll offset (pixels; 0 while everything fits) and the height of all its items.
    float pinned_scroll() const { return band_scroll_; }
    float pinned_content_height() const { return band_content_h_; }
    static constexpr float kDefaultBandShare = 0.45f;
    bool related_busy() const;  // also while an arrangement waits for its searches
    // Advances the related searches (draw() calls it; tools may call it to finish them) and applies a pending
    // arrangement whose searches are done.
    void update_related(double budget_ms);
    // Arrangement by flow: moves every track (thread or fiber, of any process) holding a zone related to the selection
    // into a section at the top of the timeline, ordered by the time of its first related zone (the selection's own
    // track by the selection's begin): tracks the flow passes before the selection sit above its track, later ones
    // below, the next hop next to it. Uses the highlighted directions (turns on preceding + following when none is)
    // and is applied once their searches are done. A snapshot: it stays for later selections until cleared or
    // replaced (live data does not reorder it).
    void arrange_related();
    void clear_arrangement();
    bool arrange_pending() const { return arrange_ref_.valid(); }
    const std::vector<uint32_t>& arranged_tracks() const { return arranged_; }  // top to bottom
    const reader::ZoneRef& arranged_from() const { return arranged_from_; }     // the selection it was made for
    // Focus on the arrangement: while tracks are arranged, only the arranged section is laid out (no processes).
    // Sticky: stays on for later arrangements; revealing a zone on a track outside the arrangement turns it off.
    bool arrange_focus() const { return arrange_focus_; }
    void set_arrange_focus(bool v) {
        if (v != arrange_focus_) layout_dirty_ = true;
        arrange_focus_ = v;
    }
    bool focus_active() const { return arrange_focus_ && !arranged_.empty(); }
    // ---- warnings and errors (DESIGN 4 "Warnings and errors") ----
    proto::Severity problem_min_severity() const {
        return settings.problems_errors_only ? proto::Severity::Error : proto::Severity::Warning;
    }
    // Next / previous problem (E / Shift+E): the item with severity >= problem_min_severity() after / before the
    // current problem item, else the selected zone, else the view (forward: from its begin, backward: from its end),
    // in step_severity order; with settings.problems_this_track on the track of that item / zone only. A zone is
    // selected; any other item (instant, message, counter sample, frame mark, flow point) becomes the current problem
    // item (the selection is cleared; the Selection panel shows the item). The view is centred on it (zoomed out when
    // a zone is wider than the view) and its row scrolled into view. False if there is none.
    bool goto_problem(bool forward);
    // The item goto_problem went to last, while it is still current: a zone while it is the selection, another item
    // while no zone is selected. Invalid otherwise.
    reader::SeverityItem current_problem() const;
    // Warnings and errors (Track::warning_count / error_count) of one process / of all processes. Cached: refreshed
    // when the data changed, at a bounded rate once that costs more than a fraction of a millisecond.
    struct ProblemCounts {
        uint64_t warnings = 0, errors = 0;
        uint64_t total() const { return warnings + errors; }
    };
    ProblemCounts problem_counts();
    ProblemCounts problem_counts(uint32_t stream);
    // The first `max` items of exactly severity `sev` (Warning or Error) in time order: on `track`, else on every
    // track of `stream`, else (both kNone) of all processes. Warnings are found by stepping over the errors among
    // them, at most a bounded number per track (fewer may be listed than there are).
    std::vector<reader::SeverityItem> problem_list(uint32_t stream, uint32_t track, proto::Severity sev,
                                                   size_t max) const;
    // One line for such an item: a zone's or instant's name, a message's first line, a counter's name and value, a
    // frame's name and number, a flow point's name; cut short.
    std::string problem_item_text(const reader::SeverityItem& it) const;
    // Tooltip body (inside BeginTooltip): the first warnings / errors of problem_list with time, kind and text,
    // then how many more there are of `count`.
    void problem_list_tooltip_body(uint32_t stream, uint32_t track, proto::Severity sev, uint64_t count) const;
    bool has_range() const { return range_valid_; }
    int64_t range_begin() const { return range_t0_; }
    int64_t range_end() const { return range_t1_; }
    void set_range(int64_t t0, int64_t t1);
    void clear_range() { range_valid_ = false; }
    // Briefly highlighted time (message jump).
    void flash_time(int64_t t);

    // Origin for time labels (first data on the timeline).
    int64_t origin() const { return origin_; }
    // Takes the origin from the data again. It otherwise only moves earlier, and the first event's timeline time can
    // move later while a time-sliced load still changes the streams' clock alignment.
    void reset_origin() {
        origin_ = reader::kTimeMax;
        update_origin();
    }
    // Wall-clock text in the zone chosen by settings.time_axis (UTC for Utc, else the viewer's local time zone),
    // e.g. "2026-11-17 14:03:21.482 +01:00".
    std::string format_wall(int64_t wall_ns, int frac_digits, unsigned fields = reader::kWallAll) const;
    // Tooltip text for a time shown in seconds from the origin: the approximate wall clock at timeline time
    // `t_timeline` of something that belongs to `stream`, in the viewer's local time zone and in UTC (once if they
    // are the same), and whose clock it is. That stream's own clock samples are used; if it has none (or the index
    // is not a stream), TraceModel::timeline_wall_clock_ns: another stream's samples, else the viewer's clock.
    std::string wall_clock_tip(uint32_t stream, int64_t t_timeline, int frac_digits) const;
    // The approximate wall clock (Unix ns) at timeline time `t_timeline` of something that belongs to `stream`, from
    // the clock wall_clock_tip names; `whose` (optional) receives that text.
    int64_t wall_clock_at(uint32_t stream, int64_t t_timeline, std::string* whose = nullptr) const;
    // A time as the time axis shows it (settings.time_axis): seconds from the origin with microseconds
    // (format_timestamp), or the wall clock's time of day in the axis's zone with `wall_digits` decimals.
    std::string time_label(uint32_t stream, int64_t t_timeline, int wall_digits = 6) const;
    // Tooltip text for a time shown by time_label: the other forms of it (the wall clock with date and zone, and
    // the seconds from the origin when the label is a wall clock).
    std::string time_label_tip(uint32_t stream, int64_t t_timeline) const;
    const Hover& hover() const { return hover_; }
    // Screen position of the centre of a zone as drawn in the last frame (false if its row was not laid out).
    bool screen_pos_of(const reader::ZoneRef& ref, ImVec2& out) const;
    // Screen y range of the track rows visible in the last frame (the scrolled region below ruler and overview).
    float tracks_view_top() const { return content_top_screen_ + view_y0_; }
    // Height of the sticky process header over the top of the track rows in the last frame (0: none).
    float sticky_header_height() const { return sticky_h_; }
    float tracks_view_bottom() const { return content_top_screen_ + view_y1_; }
    // Flow ids of a zone (TraceModel::zone_flows), cached per zone: for a long outer zone the lookup scans every
    // flow point inside it, which must not happen every frame. Flow points added later (live data) are checked
    // incrementally; a full rescan happens on eviction / clear and, rarely, to pick up rebinding by late zones.
    const std::vector<uint64_t>& flows_of(const reader::ZoneRef& ref);
    // Full zone_flows() scans flows_of ran so far (for tests).
    uint64_t flow_cache_full_scans() const { return flow_full_scans_; }
    // Full re-packs of a process's fibers into rows (pack_fibers) so far (for tests).
    uint64_t fiber_packs() const { return fiber_packs_; }
    // Points of a flow chain as drawn in the last frame (screen position, bound to a zone), from the cached chain;
    // empty if the chain was not drawn. For tests and tooling.
    struct FlowAnchor {
        ImVec2 pos;
        bool bound = false;
    };
    std::vector<FlowAnchor> flow_anchors(uint64_t id) const;
    const DrawStats& stats() const { return stats_; }
    float content_height() const { return content_h_; }  // laid-out height of all rows (pixels)
    bool animating() const { return animating_; }
    // True if the user clicked a zone this frame (the App switches to the selection panel).
    bool selection_changed() const { return selection_changed_; }
    // Requests raised from context menus, consumed by the App ("find all zones named X"; an empty name is a request
    // too: the unnamed zones).
    std::optional<std::string> take_find_request() { return std::exchange(find_request_, std::nullopt); }

    // ---- process groups ----
    const std::vector<uint32_t>& stream_order() const { return order_; }
    void move_stream(uint32_t stream, int delta);
    bool stream_visible(uint32_t s) const { return s < groups_.size() ? groups_[s].visible : true; }
    void set_stream_visible(uint32_t s, bool v);
    uint32_t stream_color(uint32_t s) const;
    // Track label (thread / fiber name with fallback; very long names are shortened).
    std::string track_label(uint32_t track) const;
    static constexpr size_t kMaxLabelBytes = 256;

    // ---- thread groups (DESIGN 4 "Thread groups") ----
    // Thread (and custom) tracks of one name, two or more in a process (a thread pool's workers), are grouped under a
    // header row at the place of the first of them: its strip shows how many of them are busy (a zone at depth 0)
    // over time; expanded, the threads follow it, each with its own rows; collapsed, only the header (flows and marks
    // of its threads end there). Expanded at first; the state is per process and name. Threads in the arranged
    // section or the pinned band are not in their group; hidden names hide the whole group. Revealing a zone of a
    // grouped thread expands its group.
    struct ThreadGroupInfo {
        std::string name;
        uint32_t threads = 0;  // in the group (as of the last layout)
        uint32_t shown = 0;    // laid out (not idle) in the last layout
        bool open = true;
        bool laid_out = false;  // the header row was laid out in the last layout
        float y = 0;            // its content y (scroll_tracks_to / tracks_view_top: screen y = top + y - scroll)
    };
    std::vector<ThreadGroupInfo> thread_groups(uint32_t stream) const;
    bool thread_group_open(uint32_t stream, std::string_view name) const;
    void set_thread_group_open(uint32_t stream, std::string_view name, bool open);
    // Every group of the process (as of the last layout).
    void set_thread_groups_open(uint32_t stream, bool open);

    // ---- track filter (DESIGN 4 "Track filter") ----
    // Thread (and custom) tracks are hidden by name (their track_label; one name covers every track of that name in
    // every process), fibers by fiber group key (the group they are shown in). Names stay hidden for tracks that
    // arrive later and across a cleared model. Hidden tracks are not laid out: flow arrows and related highlights skip
    // them, as for hidden processes. Revealing a zone on a hidden track (Find, related list) shows its name again.
    struct FilterEntry {
        std::string name;
        bool fiber = false;
        bool async = false;  // a fiber group of async tracks (TrackKind::Async)
        bool hidden = false;
        uint32_t tracks = 0;     // threads of this name / fibers of this group, all processes
        uint32_t processes = 0;  // processes having at least one of them
    };
    // Known names (tracks without data only with show_empty_tracks): thread names, then fiber groups, each sorted by
    // name. Rebuilt on data changes, at a bounded rate once that costs more than 1 ms (at most every max(500 ms, 20 x
    // its cost)); `hidden` is always current.
    const std::vector<FilterEntry>& filter_entries();
    // Changes whenever filter_entries() was rebuilt or a name was hidden / shown.
    uint64_t filter_version() const { return filter_entries_ns_ * 31 + filter_serial_; }
    bool name_hidden(bool fiber, std::string_view name) const;
    void set_name_hidden(bool fiber, std::string_view name, bool hidden);
    void show_all_names();
    size_t hidden_name_count() const { return hidden_threads_.size() + hidden_fibers_.size(); }
    // The filter key of a track: track_label for threads, the fiber group key for fibers.
    std::string filter_key(uint32_t track) const;
    // Hidden by the filter (as of the last layout).
    bool track_filtered(uint32_t track) const { return track < track_hidden_.size() && track_hidden_[track]; }
    // Per filter_entries() index: 1 if showing or hiding the name changes the timeline, as of the last layout. 0
    // when none of its tracks would be laid out even if the name were shown: all of them are idle in the view
    // (hide_idle_tracks), outside the arranged section while only it is shown (focus_active), or in hidden
    // processes. Tracks newer than the last layout count as relevant.
    const std::vector<uint8_t>& filter_relevance();
    // Changes whenever filter_relevance() changed.
    uint64_t filter_relevance_version() const { return filter_rel_version_; }

private:
    static constexpr float kNoRowY = -1e30f;  // a band row that is not drawn (band content y can be < 0)
    struct GroupState {
        bool visible = true;
        bool collapsed = false;
        bool fibers_collapsed = false;
        bool counters_collapsed = false;
        bool sys_counters_collapsed = true;  // the "sys.*" process metrics (own header, collapsed at first)
        // Track classification of the stream (thread/custom vs fiber), maintained incrementally (tracks are only
        // appended) with a periodic full re-check (a late TrackDef can change a track's kind). Keeps the per-frame
        // layout independent of the number of fiber tracks.
        std::vector<uint32_t> thread_tracks, fiber_tracks;
        size_t classified = 0;  // s.tracks() entries classified so far
        uint64_t classify_ns = 0, classify_cost_ns = 0;
        // Fiber packing cache.
        uint64_t pack_sig = ~0ull;
        uint64_t pack_ns = 0;
        uint64_t pack_cost_ns = 0;  // duration of the last full re-pack (throttles re-packing under fiber churn)
        // Fibers are grouped by fiber_group_key (groups sorted by key); each group's fibers are packed into rows of
        // their own (never overlapping), the rows of all groups numbered consecutively.
        std::vector<std::vector<uint32_t>> fiber_rows;     // per row: fiber track indices sorted by begin
        std::vector<std::vector<int64_t>> row_prefix_end;  // per row: running max of lifetime ends
        std::vector<uint32_t> row_lanes;                   // lanes per fiber row
        struct FiberLife {
            int64_t first = 0, second = 0;  // lifetime (local ns)
            uint32_t row = 0;               // packed row
            uint32_t group = 0;             // index in fiber_groups
            std::string label;              // fiber_short_name of the full name (row labels, fiber slices)
        };
        std::unordered_map<uint32_t, FiberLife> fiber_life;  // fiber track -> lifetime, row and group
        struct FiberGroup {
            std::string key;
            uint32_t first_row = 0, rows = 0;  // its rows: fiber_rows[first_row, first_row + rows)
            uint32_t fibers = 0, peak = 0;     // fibers, most fibers alive at once
            bool async = false;                // its fibers are async tracks (one operation each, PROTOCOL 4)
            // Fibers alive over time (local ns): step_n[i] from step_t[i] until step_t[i + 1]; 0 before the first.
            std::vector<int64_t> step_t;
            std::vector<uint32_t> step_n;
            // Layout of the last build_layout().
            bool layout_open = false;
            bool layout_hidden = false;  // hidden by the track filter (not laid out)
            bool layout_idle = false;    // no fiber alive in the view (hide_idle_tracks; not laid out)
            bool layout_band = false;    // pinned: in the band, not in the process (with band_gen)
            bool band_shown = false;     // in the band and drawn in the last frame (it fits)
            float y = 0;                 // content y of the group's header row (in the band: set by draw())
        };
        std::vector<FiberGroup> fiber_groups;
        // Expanded / collapsed by the user, per group key (groups without an entry follow fiber_group_auto_open).
        std::unordered_map<std::string, bool> fiber_group_open;
        // Thread groups (threads of one name) of the last build_layout(), in layout order; the names of those the
        // user collapsed (the others are expanded).
        struct ThreadGroup {
            std::string name;
            std::vector<uint32_t> members;  // thread tracks, in the process's order (idle ones too)
            uint32_t shown = 0;             // members laid out
            bool open = true;
            bool laid_out = false;  // its header row is laid out (some member is not idle)
            float y = 0;            // content y of its header row
        };
        std::vector<ThreadGroup> thread_groups;
        std::set<std::string, std::less<>> thread_group_closed;
        // Layout of the last build_layout() (fiber geometry is derived on demand, see geom_of).
        uint32_t layout_gen = 0;
        bool layout_collapsed = false, layout_fibers_collapsed = false;
        float collapsed_y = 0, fibers_collapsed_y = 0;
        float proc_y = 0;                  // content y of the process header row
        std::vector<float> row_y;          // content y of each fiber row (< 0: not laid out)
        uint32_t idle_tracks = 0;          // thread tracks hidden by hide_idle_tracks in the last layout
        std::vector<uint64_t> row_linger;  // per fiber row: laid out until then although idle (idle_linger_s)
        // Fiber groups in the pinned band: layout generation their layout_band flags belong to, and the content y of
        // their rows (set by draw() for the band's place on screen; kNoRowY: not in the band or not drawn).
        uint32_t band_gen = 0;
        std::vector<float> band_row_y;
    };
    struct TrackGeom {
        uint32_t frame = 0;     // layout generation stamp when valid
        float header_y = 0;     // content y (relative to content top) of the track header row center
        float lanes_y = 0;      // top of lane 0
        uint32_t lanes = 0;     // rows available for depths
        uint32_t overflow = 0;  // overflow rows below them
        bool collapsed = false;
    };
    // Lanes: all lanes of a thread track in one row (only the visible lanes are drawn, as Lane rows); Lane: one lane.
    enum class RowType : uint8_t {
        ArrangeHeader,  // top of the arranged section (arrange_related)
        ProcHeader,
        FrameSet,
        TrackHeader,
        Lanes,
        Lane,
        FiberHeader,
        FiberGroup,
        FiberRow,
        ThreadGroup,
        CounterHeader,
        Counter,
        Gap
    };
    struct Row {
        RowType type;
        float y, h;
        uint32_t stream;
        uint32_t track;  // track index (TrackHeader / Lanes / Lane), fiber group / row index, thread group index,
                         // set/counter index
        int32_t lane;    // Lane: depth lane (>=0) or overflow (-1 - i); Lanes: number of depth lanes;
                         // TrackHeader: 1 in the arranged section, kGroupLane in a thread group; kBandLane: in the
                         // pinned band (TrackHeader, FiberGroup, FiberRow, Counter)
        uint32_t count;  // Lanes: depth lanes + overflow rows; in the band: index of its pin in pins_
    };
    static constexpr int32_t kBandLane = 2;
    static constexpr int32_t kGroupLane = 3;

    void ensure_groups();
    void update_origin();
    void update_track_filter();      // track_hidden_ for all tracks (build_layout)
    bool unhide_track(uint32_t ti);  // shows the name hiding track ti; true if it was hidden
    void apply_arrangement();        // a pending arrangement whose searches are done
    bool is_arranged(uint32_t ti) const { return ti < track_arranged_.size() && track_arranged_[ti]; }
    void build_layout();
    uint64_t layout_signature() const;
    uint32_t depth_rows(const reader::Track& t) const;  // lanes laid out for the depths of a thread track
    // What of a track has something in [l0, l1] (local ns): depth rows needed (deepest zone or open zone in view + 1),
    // any overflow-row zone, any instant. Used by hide_idle_tracks.
    struct ViewUse {
        uint32_t depth_rows = 0;
        bool overflow = false, instants = false;
        bool any() const { return depth_rows > 0 || overflow || instants; }
    };
    ViewUse view_use(const reader::Track& t, int64_t l0, int64_t l1) const;
    // Linger (settings.idle_linger_s): what of a track is laid out, given what of it is in view now. Rows that were
    // laid out stay until they have been idle for idle_linger_s; what comes into view is added at once.
    struct Linger {
        uint64_t until = 0;  // monotonic ns
        ViewUse use;
    };
    ViewUse linger_use(uint32_t track, const ViewUse& use);
    // The selection's track keeps the row of the selected zone (hide_idle_tracks).
    void keep_selection_row(uint32_t track, const reader::Track& t, ViewUse& use) const;
    // Scroll anchoring across layout rebuilds: an item on screen (a track, a process header, a fiber group, a counter
    // plot, ...) keeps its screen position. Several candidates in order of preference: the first one still laid out
    // after the rebuild is held (the preferred one may itself have gone idle).
    struct ScrollAnchor {
        enum class Kind : uint8_t { None, Track, Process, Row } kind = Kind::None;
        RowType type = RowType::Gap;  // Row: the row's type
        uint32_t stream = 0;          // Process, Row
        uint64_t id = 0;              // Track: track index; Row: the row within its stream (row_anchor)
        float y = 0;                  // content y in the old layout
        bool same(const ScrollAnchor& o) const {
            if (kind != o.kind) return false;
            if (kind == Kind::Track) return id == o.id;
            if (kind == Kind::Process) return stream == o.stream;
            return type == o.type && stream == o.stream && id == o.id;
        }
    };
    struct ScrollAnchors {
        static constexpr uint32_t kMax = 10;
        ScrollAnchor a[kMax];
        uint32_t n = 0;
        void add(const ScrollAnchor& c) {
            if (c.kind == ScrollAnchor::Kind::None || n == kMax) return;
            for (uint32_t i = 0; i < n; ++i)
                if (a[i].same(c)) return;
            a[n++] = c;
        }
    };
    ScrollAnchor row_anchor(const Row& r) const;  // the item row r belongs to (None: a gap)
    // focus_y: content y the user looks at (the mouse over the rows), < 0: none (the top of the view counts).
    ScrollAnchors pick_scroll_anchors(float scroll, float view_h, float focus_y) const;
    // The first candidate still laid out: its index (-1: none) and its content y now.
    int resolve_scroll_anchor(const ScrollAnchors& c, float& y) const;
    void pack_fibers(uint32_t stream, GroupState& g);
    // Whether pack_fibers lays out this fiber (not retired, something to show, a known lifetime), and its lifetime.
    bool fiber_packable(const reader::Track& t, const reader::Stream& s, Interval& life) const;
    uint64_t fiber_packs_ = 0;  // fiber_packs()
    bool fiber_group_open(const GroupState& g, const GroupState::FiberGroup& fg) const;
    // Expands the fiber group (and the fibers section) holding fiber track ti, or requests a re-pack if the fiber is
    // not packed yet; true if the layout must be rebuilt (then call it again).
    bool expand_fiber_group_of(uint32_t ti);
    // Expands the collapsed thread group holding thread track ti; true if the layout must be rebuilt.
    bool expand_thread_group_of(uint32_t ti);
    // Full name of a fiber: its track name, or the name of its first depth-0 zone when the track name is a cut-off
    // prefix of it (producers store at most 47 bytes of a fiber name; coroutine wrappers name the lifetime zone the
    // same, in full). Only an empty name or one of at least 44 bytes counts as cut off (47 less a UTF-8 character cut
    // short): a shorter one is complete, so an async zone "Commands" whose zone is named "Commands reset" keeps its
    // group.
    std::string_view fiber_full_name(const reader::Track& t) const;
    // Short label of a fiber (fiber_short_name), cached by the packing.
    std::string fiber_label(uint32_t track) const;
    void classify_tracks(uint32_t stream, GroupState& g);
    // Geometry of a track as laid out this frame (false if it is not laid out). Thread tracks are stored in geom_;
    // tracks of collapsed groups and fibers are derived from their group's layout (no per-track work per frame).
    bool geom_of(uint32_t track, TrackGeom& out) const;
    void handle_input(const ImVec2& area_min, const ImVec2& area_max, bool hovered);
    void step_animation();

    // drawing
    void draw_ruler(ImDrawList* dl, const ImVec2& p0, float w, float h);
    void draw_overview(ImDrawList* dl, const ImVec2& p0, float w, float h);
    void draw_row_label(ImDrawList* dl, const Row& r, float x0, float y, float w);
    // The part of the label column's splitter in the current window: an invisible button over the last
    // kLabelSplitW pixels of the column (x0: its left edge), from screen y over height h. Returns 0, 1 (hovered) or
    // 2 (dragged); the caller draws the divider.
    static constexpr float kLabelSplitW = 5.0f;
    int label_splitter(const char* id, float x0, float y, float h);
    void draw_row_content(ImDrawList* dl, const Row& r, float y);
    void draw_proc_header(ImDrawList* dl, const Row& r, float y);
    void draw_frame_set(ImDrawList* dl, const Row& r, float y);
    void draw_track_header(ImDrawList* dl, const Row& r, float y);
    void draw_lane(ImDrawList* dl, const reader::ZoneLane& lane, uint32_t track, int32_t lane_id, float y);
    void draw_open_zones(ImDrawList* dl, uint32_t track, int depth, float y);
    void draw_fiber_row(ImDrawList* dl, const Row& r, float y);
    void draw_fiber_group(ImDrawList* dl, const Row& r, float y);
    void draw_thread_group(ImDrawList* dl, const Row& r, float y);
    void draw_counter(ImDrawList* dl, const Row& r, float y);
    void draw_track_shading(ImDrawList* dl, uint32_t track, float y0, float y1);
    // The memory budget's horizons of stream `s` over the rows [y0, y1) (labels in the top header_h_ if `labels`).
    void draw_evicted_shading(ImDrawList* dl, const reader::Stream& s, float y0, float y1, bool labels);
    void draw_flows(ImDrawList* dl, float content_top);
    void draw_related(ImDrawList* dl, float content_top);
    // Marks linking a fiber slice on a thread with the fiber's own track, for the selected and hovered zones: a slice
    // gets a band over its time span on the fiber's rows; a fiber zone marks the slices of its fiber drawn in this
    // frame where they overlap it. Light dashed connectors join both ends (time-aligned: no arrow, which would read
    // as a flow).
    void draw_fiber_links(ImDrawList* dl, float content_top, float clip_y0, float clip_y1);
    // Selection mark (on top of zones, flows and related outlines), the reveal mark and the panel-hovered flow point.
    void draw_selection(ImDrawList* dl, float content_top, float clip_y0, float clip_y1);
    void sync_related();  // a new selection stops the searches (the highlighted directions restart)
    void draw_flow_chain(ImDrawList* dl, uint64_t id, float content_top, bool highlight, bool emphasis = false);
    // Flow point names, queued by draw_flow_chain and drawn after the selection mark, so that its outline does not
    // cover them (in chain order: a later chain's labels stay on top, as its links do).
    struct FlowLabel {
        float x, y;
        uint32_t name;
        ImU32 col;
        bool below, highlight;
        uint8_t region;  // set_overlay_clip
    };
    std::vector<FlowLabel> flow_labels_;
    // Fiber slices drawn in this frame (draw_zone_box), for draw_fiber_links; bounded by kMaxDrawnSlices.
    struct DrawnSlice {
        uint32_t fiber;   // the fiber's track index
        uint32_t rgb;     // the slice's colour
        int64_t b, e;     // local ns
        float xa, xb, y;  // screen span and lane top
        uint8_t region;   // of its thread (set_overlay_clip)
    };
    static constexpr size_t kMaxDrawnSlices = 8192;
    std::vector<DrawnSlice> slices_drawn_;
    // The fiber whose row label is marked (draw_row_label), chosen at the start of a frame from the slice hovered in
    // the last frame (timeline or panel), else the selected slice; its slice's colour.
    uint32_t link_fiber_ = reader::kNone;
    uint32_t link_rgb_ = 0;
    reader::ZoneRef hover_slice_prev_;  // slice hovered in the timeline in the last frame
    void draw_flow_labels(ImDrawList* dl);
    void draw_zone_box(ImDrawList* dl, const reader::Zone& z, uint32_t track, int32_t lane_id, float xa, float xb,
                       float y, bool open_zone);
    void draw_tooltip();

    // The part of a label that can be visible in max_w pixels (plus a little, so an ellipsis still triggers): names
    // can be 64 KiB long, and measuring / drawing must not cost more than what fits on screen.
    std::string_view fit_text(std::string_view s, float max_w) const;
    float x_of(int64_t t_tl) const;  // timeline -> screen x (clamped to a sane range)
    int64_t t_of(float x) const;     // screen x -> timeline
    // Row center of a flow anchor: the zone's row (lane: ZoneRef::lane - a depth lane, an overflow row or an open
    // zone at `depth`), or the track header when that row is not shown.
    bool row_y_for(uint32_t track, int depth, int32_t lane, float content_top, float& y) const;
    // Row (counted from TrackGeom::lanes_y) of overflow row oi of a laid-out, expanded track; false if not shown.
    bool overflow_row_of(uint32_t track, const TrackGeom& g, uint64_t oi, uint32_t& row) const;
    // Content y of the centre of a zone's row in the current layout (false if that row is not laid out).
    bool zone_row_y(const reader::ZoneRef& ref, float& y) const;
    int64_t stream_now(const reader::Stream& s) const;  // where open zones end (timeline)

    reader::TraceModel& m_;
    std::vector<GroupState> groups_;
    std::vector<uint32_t> order_;
    std::vector<uint8_t> track_collapsed_;
    std::vector<TrackGeom> geom_;
    std::vector<Row> rows_;
    // ---- pinned band ----
    // Pins in band order. Those in all processes are mirrored to settings.pinned (pinned_seen_: as last written or
    // taken over; a change from outside, e.g. loaded preferences, is taken over by sync_pins).
    std::vector<Pin> pins_;
    std::vector<std::string> pinned_seen_;
    uint64_t pin_serial_ = 0;  // changes with pins_ (layout signature)
    void sync_pins();
    void pins_changed();                  // after a change to pins_: settings.pinned, layout
    size_t find_pin(const Pin& p) const;  // index in pins_, or SIZE_MAX
    bool has_pin(const Pin& p) const { return find_pin(p) != SIZE_MAX; }
    size_t find_thread_pin(uint32_t track) const;  // the pin of this one thread (in its process), or SIZE_MAX
    void refresh_thread_pins();                    // names of pinned threads renamed since (sync_pins)
    // Generic forms of the counter / fiber group functions (an item of a process found by name).
    bool item_in(PinKind kind, uint32_t stream, std::string_view name) const;
    void set_pinned_all(PinKind kind, std::string_view name, bool pinned);
    void set_pinned_in(PinKind kind, uint32_t stream, std::string_view name, bool pinned);
    void show_pinned_name(PinKind kind, std::string_view name);  // pinning shows a hidden name again
    std::string pin_title(size_t pin) const;                     // e.g. "thread main (all processes)"
    // The band (build_layout): per pin, what it stands for in each shown process, as items of rows (pinned_rows_,
    // y relative to the item): a Counter row; a thread's header and its lanes; a fiber group's header and, expanded,
    // its rows (with hide_idle_tracks: the depth rows / fiber rows in view, as in the process; the item stays when
    // idle). draw() sizes and places the items each frame (BandItem::y in all items, counter rows' heights); the band
    // shows [band_scroll_, band_scroll_ + band_view_h_) of them; pin_h_ is the band's height in the last frame.
    struct BandItem {
        uint32_t first_row = 0, rows = 0;  // in pinned_rows_
        float h = 0;                       // fixed height (tracks, fiber groups); counters: sized by draw()
        bool counter = false;
        uint32_t stream = 0;
        uint32_t track = reader::kNone;  // thread track
        uint32_t group = reader::kNone;  // fiber group index
        float y = 0;                     // y in all items (draw(); the band scrolls over them)
        bool shown = false;              // in the band's view, at least partly (draw())
    };
    std::vector<BandItem> band_items_;
    std::vector<Row> pinned_rows_;
    std::vector<uint8_t> track_band_;  // per thread track: in the band (last layout)
    bool band_tracks_ = false;         // a thread or fiber group is shown in the band (this frame)
    float pin_h_ = 0;
    size_t pin_left_out_ = 0;
    // The band scrolls when its items are higher than it may be (settings.pinned_band_share): its offset, the height
    // of all items, of its view, and its view's bottom on screen in the last frame (handle_input: the wheel over the
    // band's labels scrolls it). Its bottom edge is a splitter (band_edge_state_: 1 hovered, 2 dragged). When it
    // scrolls, its scrollbar is in the scrollbar column right of the tracks, above the rows' (which starts below the
    // band).
    float band_scroll_ = 0, band_content_h_ = 0, band_view_h_ = 0;
    // The rows' scroll and its maximum in the last frame (their scrollbar, drawn before the tracks child).
    float rows_scroll_ = 0, rows_scroll_max_ = 0;
    float pending_scroll_ = -1;  // scroll_tracks_to (-1: none)
    float sticky_h_ = 0;         // sticky_header_height
    float band_y0_screen_ = 0, band_y1_screen_ = -1e9f;
    int band_edge_state_ = 0;
    bool band_bar_active_ = false;
    // The band's edge is hovered or dragged, or its scrollbar dragged: no zone hover, no pan / range drag.
    bool band_ui_hot_ = false;
    void scroll_band_to_pin(size_t pin);  // its first item at the top of the band's view
    void build_band();
    void mark_band_groups(uint32_t stream, GroupState& g);  // FiberGroup::layout_band from the pins
    // Per fiber row of the stream: a fiber alive in the view, or the selection (hide_idle_tracks).
    // (Also the rows still lingering: settings.idle_linger_s.)
    void active_fiber_rows(uint32_t stream, GroupState& g, std::vector<uint8_t>& out);
    // Overlays (flows, related and selection marks, fiber links) are clipped to the scrolled rows, to the band or to
    // both, by where their ends are (a flow from a pinned thread to a fiber below crosses the band's edge); only
    // while band_tracks_. Bit 1: the scrolled rows, bit 2: the band.
    int overlay_clip_ = 1;
    ImVec2 overlay_rects_[4][2] = {};
    float band_mouse_y_ = -1e9f;  // mouse y while over the band, else far away
    int overlay_region(uint32_t track) const { return band_tracks_ && track_in_band(track) ? 2 : 1; }
    void set_overlay_clip(ImDrawList* dl, int region);
    // A band label: drag it onto another to reorder, its menu's move entries.
    void band_drag_drop(const Row& r);
    void band_menu_items(const Row& r);
    // The list of all pins (open_pinned_list), drawn by draw() outside the tracks child.
    bool open_pins_list_ = false;
    void draw_pinned_list();
    // The index of a stream's counter of this name in its counters(); UINT32_MAX if it has none.
    uint32_t counter_index(uint32_t stream, std::string_view name) const;
    float content_h_ = 0;
    uint32_t frame_ = 0;
    // Layout cache (build_layout).
    uint32_t layout_gen_ = 0;
    uint64_t layout_sig_ = 0, layout_ns_ = 0, layout_cost_ns_ = 0;
    bool layout_dirty_ = true;
    // Linger state of the layout being built (build_layout): per track, whether it applies, its clock; a jump of the
    // view (zoom_to, set_view) drops it.
    std::vector<Linger> linger_;
    bool linger_on_ = false, linger_reset_ = false;
    uint64_t linger_now_ = 0, linger_ns_ = 0;

    // view
    int64_t start_ = 0;
    double npp_ = 1e6;
    float area_x0_ = 0, area_w_ = 1;
    float zoom_anchor_x_ = 0;
    bool have_view_ = false;
    bool auto_fit_ = true;
    bool user_navigated_ = false;
    bool animating_ = false;
    int64_t anim_t0_ = 0, anim_t1_ = 0;
    int anim_frames_ = 0;
    double anim_rate_ = 14.0;  // 1/s: the view edges cover 1 - exp(-rate * t) of the remaining distance
    int64_t origin_ = reader::kTimeMax;

    // interaction
    int drag_button_ = -1;
    bool dragging_ = false;
    ImVec2 drag_start_;
    int64_t drag_start_view_ = 0;
    float drag_start_scroll_ = 0;
    int64_t sel_anchor_ = 0;
    uint32_t offset_drag_stream_ = reader::kNone;
    int64_t offset_drag_start_ = 0;
    bool overview_drag_ = false;

    reader::ZoneRef selected_;
    bool selection_changed_ = false;
    // Selection history: a zone, or (zone invalid) a problem item that is not a zone.
    struct HistoryEntry {
        reader::ZoneRef zone;
        reader::SeverityItem item;
        // An item's track as recorded (Track::id; record_history fills it): a retired fiber slot reused for another
        // fiber has another id, and the entry is then skipped (history_usable).
        uint64_t track_id = 0;
    };
    static constexpr size_t kNoEntry = SIZE_MAX;
    std::vector<HistoryEntry> history_;
    size_t history_pos_ = 0;       // the entry selected last (history_ not empty)
    bool history_replay_ = false;  // going back / forward: select() and goto_problem do not record
    static bool same_entry(const HistoryEntry& a, const HistoryEntry& b);
    void record_history(const HistoryEntry& e);
    bool history_usable(const HistoryEntry& e) const;
    size_t history_target(bool forward) const;  // entry back / forward goes to, else kNoEntry
    bool history_step(bool forward);
    // Makes a problem item that is not a zone current: clears the zone selection, centres the view on the item,
    // marks its time and scrolls its track's header into view (goto_problem, history).
    void show_problem_item(const reader::SeverityItem& it);
    reader::ZoneRef ctx_ref_;  // zone of the open context menu
    bool open_ctx_ = false;
    bool ctx_from_panel_ = false;  // opened by open_zone_menu
    bool zone_menu_open_ = false;  // in the last frame
    std::optional<std::string> find_request_;
    bool range_valid_ = false;
    int64_t range_t0_ = 0, range_t1_ = 0;
    int64_t flash_t_ = 0;
    uint64_t flash_until_ns_ = 0;
    static constexpr uint64_t kRevealFlashNs = 1200000000ull;
    // With the highlight animation off, a new selection pulses fast for a moment instead.
    static constexpr uint64_t kSelPulseNs = 1600000000ull;
    uint64_t sel_pulse_until_ns_ = 0;
    // Highlight animation (settings.animate_highlights): brightness 0..1 of this frame, and whether anything that
    // uses it was drawn.
    static constexpr uint64_t kGlowPeriodNs = 1000000000ull;
    float glow_ = 0.5f;
    bool animated_ = false;
    // Flow whose point (dot or arrow head) is under the mouse in the timeline: found while drawing the chains,
    // emphasized in the next frame.
    uint64_t arrow_hover_ = 0;
    bool arrow_hover_set_ = false;
    reader::ZoneRef flash_ref_;  // zone marked after a reveal, until flash_ref_until_ns_
    uint64_t flash_ref_until_ns_ = 0;
    uint64_t flash_flow_ = 0;  // flow emphasized after reveal_flow, until flash_flow_until_ns_
    uint64_t flash_flow_until_ns_ = 0;
    // Panel hover (hover_flow / hover_zone / hover_time): set by a panel, used and reset by the next draw().
    enum class PanelMark : uint8_t { None, Zone, Time };
    uint64_t panel_flow_ = 0;
    bool panel_flow_set_ = false;
    PanelMark panel_mark_ = PanelMark::None;
    reader::ZoneRef panel_zone_;
    int64_t panel_t_ = 0;

    Hover hover_;
    DrawStats stats_;
    float mouse_x_ = -1, mouse_y_ = -1;
    float label_w_ = kDefaultLabelWidth;
    // Label column splitter: one button over the ruler corner, one in the tracks child (label_splitter).
    float label_grab_ = 0;       // mouse x minus the divider's x when the drag began
    int label_split_state_ = 0;  // 1 hovered, 2 dragged (row labels under it show no tooltip meanwhile)
    // Narrowest glyph advance of the current font (fit_text), recomputed when the font changes.
    float min_glyph_w_ = 1.0f;
    const void* glyph_key_ = nullptr;
    int glyph_key_n_ = 0;
    float glyph_key_fs_ = 0;
    float lane_h_ = 20, header_h_ = 18, proc_h_ = 24, frame_h_ = 16, counter_h_ = 46;
    float content_top_screen_ = 0;
    float view_y0_ = 0, view_y1_ = 0;  // visible content y range
    // Zone to scroll into view (select with reveal, zoom_to_zone): draw() shows its track and scrolls to its row, and
    // keeps doing so while a zoom animation runs (rows come and go with hide_idle_tracks).
    reader::ZoneRef reveal_;
    reader::ZoneRef reveal_also_;  // reveal(ref, toward) / reveal_flow: the row to show with reveal_ or to lean towards
    // go_to_name: the request (until draw() handles it), the place it went to last (the next call for the same name
    // goes on from there) and the label marked after it, until goto_flash_until_ns_.
    struct NameTarget {
        RowType type = RowType::Gap;  // TrackHeader, FiberGroup, or the collapsed ProcHeader / FiberHeader holding it
        uint32_t stream = reader::kNone;
        uint32_t id = reader::kNone;  // TrackHeader: track; FiberGroup: group index (others: unused)
        int band = -1;                // index in band_items_ (pinned), else -1
        float y = 0;                  // not pinned: content y of the row's center
        bool same(const NameTarget& o) const { return type == o.type && stream == o.stream && id == o.id; }
    };
    // The laid-out places of a name, pinned ones first (in band order), then from the top.
    std::vector<NameTarget> name_targets(bool fiber, std::string_view name) const;
    bool goto_pending_ = false, goto_fiber_ = false;
    std::string goto_name_;
    bool goto_last_fiber_ = false;
    std::string goto_last_name_;
    NameTarget goto_last_;
    NameTarget goto_flash_;
    uint64_t goto_flash_until_ns_ = 0;
    struct FlowCacheEntry {
        reader::ZoneRef ref;
        uint64_t points_seen = 0;  // TraceModel::flow_points_added() covered by ids (newer: checked incrementally)
        uint64_t built_ns = 0;     // last full zone_flows() (0 = empty entry; refreshed rarely)
        uint64_t cost_ns = 0;      // its duration
        uint64_t data_gen = 0;     // TraceModel::data_generation() of the last full scan
        uint64_t used = 0;         // flow_cache_tick_ of its last use (the least recently used entry is replaced)
        std::vector<uint64_t> ids;
    };
    FlowCacheEntry flow_cache_[4];
    uint64_t flow_gen_ = ~0ull;  // TraceModel::flow_generation() the cache entries were built with
    uint64_t flow_cache_tick_ = 0;
    uint64_t flow_full_scans_ = 0;  // flow_cache_full_scans()
    // Drawn flow chains (TraceModel::flow_chain binds every point: milliseconds for a long-lived flow id), cached
    // per id and refreshed at a bounded rate when the chain grows, alignment changes or the model's data changed
    // (zones that arrive after their flow points rebind them: TraceModel::data_generation()).
    struct ChainPoint {
        int64_t t = 0, zb = 0, ze = 0;  // local times (the point; its zone's begin / end, ze = kTimeMax: open)
        uint32_t track = 0;
        uint32_t stream = 0;
        int32_t lane = 0;    // ZoneRef::lane of the bound zone (overflow rows are < 0)
        uint16_t depth = 0;  // depth to draw at (innermost for unbound points)
        bool bound = false;
        uint8_t phase = 0;  // proto::FlowPhase
        uint32_t name = 0;  // the point's name (TraceModel::str), 0 = none
    };
    struct ChainCache {
        std::vector<ChainPoint> pts;  // the first kMaxChainPoints of the chain order
        uint32_t size_seen = 0;       // flow_chain_size() when built
        uint64_t offsets_sig = 0;     // alignment when built (it orders points of different processes)
        uint64_t data_gen = 0;        // TraceModel::data_generation() when built (bindings)
        uint64_t built_ns = 0, cost_ns = 0;
        uint32_t used_frame = 0;
    };
    static constexpr size_t kMaxChainPoints = 1000;
    const ChainCache* chain_of(uint64_t id, uint64_t now);
    std::unordered_map<uint64_t, ChainCache> chain_cache_;
    uint64_t chain_gen_ = ~0ull;      // flow_generation() of the cached chains
    uint64_t chain_offsets_sig_ = 0;  // per frame
    uint64_t chain_build_ns_ = 0;     // building time spent this frame
    RelatedState related_[3];
    reader::ZoneRef related_ref_;  // selection the searches belong to
    unsigned related_mask_ = 0;
    // Arrangement (arrange_related).
    reader::ZoneRef arrange_ref_;  // selection of the pending arrangement (invalid: none pending)
    unsigned arrange_mask_ = 0;    // its directions
    reader::ZoneRef arranged_from_;
    std::vector<uint32_t> arranged_;       // arranged tracks, top to bottom
    std::vector<uint64_t> arranged_ids_;   // their Track::id when arranged (drop_reused_arranged)
    uint64_t arranged_from_id_ = 0;        // arranged_from_'s Track::id
    uint64_t arranged_reuse_gen_ = 0;      // TraceModel::track_reuse_generation() last checked
    std::vector<uint8_t> track_arranged_;  // per track: in arranged_
    uint64_t arrange_serial_ = 0;          // changes with arranged_ (layout signature)
    // Drops arranged tracks whose fiber slot was reused for another fiber since (build_layout).
    void drop_reused_arranged();
    bool arrange_focus_ = false;  // only the arranged section is laid out (while there is one)
    // Track filter: hidden thread names and fiber group keys, per-track result of the last layout, known names.
    std::set<std::string, std::less<>> hidden_threads_, hidden_fibers_;
    std::vector<uint8_t> track_hidden_;
    uint64_t filter_serial_ = 0;  // changes with the hidden sets (layout signature)
    std::vector<FilterEntry> filter_entries_;
    uint64_t filter_entries_ns_ = 0, filter_entries_cost_ns_ = 0, filter_entries_serial_ = ~0ull;
    uint64_t filter_entries_sig_ = 0;  // data generation and show_empty_tracks when built
    size_t filter_entries_tracks_ = 0;
    std::vector<uint32_t> filter_entry_of_track_;  // per track: its filter_entries_ index (kNone: not listed)
    // Per track: would be laid out if its name were shown (last layout; fibers in process rows: by group, below).
    std::vector<uint8_t> track_relevant_;
    std::vector<uint8_t> filter_rel_;
    uint32_t filter_rel_layout_gen_ = 0;
    uint64_t filter_rel_entries_ns_ = 0, filter_rel_version_ = 0;
    // Warnings and errors. problem_: the item goto_problem went to last (see current_problem).
    reader::SeverityItem problem_;
    // Per stream and total counts (problem_counts), read from the model's per-stream sums (O(streams)).
    std::vector<ProblemCounts> stream_problems_;
    ProblemCounts all_problems_;
    void update_problem_counts();
    // Items looked at per frame to find warnings and errors in clusters of instants and messages
    // (series_max_severity); reset by draw(). (Merged zone runs carry theirs: LodItem::max_severity.)
    static constexpr uint64_t kSeverityBudget = uint64_t(1) << 20;
    uint64_t sev_budget_ = 0;
    // Overview strip: the highest severity per column of the data extent [ov_t0_, ov_t1_] (severity_columns),
    // rebuilt when the data or the width changed, at most every max(250 ms, 20 x its cost).
    std::vector<proto::Severity> ov_sev_;
    int64_t ov_t0_ = 0, ov_t1_ = -1;
    uint64_t ov_gen_ = ~0ull, ov_ns_ = 0, ov_cost_ns_ = 0, ov_offsets_ = 0;
    // Warning / error counts as small chips ("3" on red, "12" on orange) ending at x_right, text line at y; returns
    // their width (0 when there is nothing to show). dl == nullptr: only measures. `bounds` (optional): where each
    // chip is ([0] warnings, [1] errors; empty when not drawn), for its tooltip (chip_under_mouse).
    struct ChipBounds {
        ImVec2 a[2] = {}, b[2] = {};
    };
    float draw_problem_chips(ImDrawList* dl, float x_right, float y, const ProblemCounts& c,
                             ChipBounds* bounds = nullptr) const;
    // The severity of the chip under the mouse (Info: none), within ImGui's clip rect.
    static proto::Severity chip_under_mouse(const ChipBounds& c);
    // Tracks with flow points ("all flows in view"), refreshed at a bounded rate.
    std::vector<uint32_t> flow_tracks_;
    size_t flow_tracks_n_ = ~size_t(0), flow_tracks_pts_ = 0;
    uint64_t flow_tracks_gen_ = 0, flow_tracks_ns_ = 0, flow_tracks_cost_ns_ = 0;
};

}  // namespace svkt::viewer
