// SVKT viewer application: owns the TraceModel, the sources (files, live connections, discovery, synthetic data),
// the timeline and the panels (DESIGN 4). Platform independent: the GLFW/OpenGL shell (main.cpp) creates the ImGui
// context and calls App::frame() once per frame between ImGui::NewFrame() and ImGui::Render(). The headless unit
// tests drive it the same way without any GL.
//
// Threading: everything here runs on the UI thread. Live connections and discovery have their own network
// threads, which only touch their internal (synchronised) queues; the model pulls from them inside frame() with a
// per-frame time budget (time-sliced ingestion), so frame time stays bounded regardless of the event rate.
#pragma once

#include "auth_prompt.hpp"
#include "file_dialog.hpp"
#include "jobs.hpp"
#include "synth.hpp"
#include "timeline.hpp"

#include <svkt/reader/connection.hpp>
#include <svkt/reader/discovery.hpp>
#include <svkt/reader/model.hpp>
#include <svkt/reader/ssh.hpp>

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace svkt::viewer {

struct AppOptions {
    bool discovery = true;  // registry scanning (+ multicast listener if `multicast`)
    bool multicast = true;
    std::string registry_dir;  // the registry directory discovery scans ("": the default; tests)
    // List the producers of the remote hosts (TimelineSettings::remote_hosts): one ssh login per host while the
    // viewer runs. Off: the hosts are shown without their producers (tests).
    bool remote_listing = true;
    double ingest_budget_ms = 6.0;     // time-sliced ingestion per frame
    uint64_t memory_budget_bytes = 0;  // model memory budget (0 = unlimited), enforced while live
    // Credentials from the command line (--auth-user, --auth-key); the App adds the SVKT_AUTH_* environment variables
    // (reader::auth_from_environment). Sent only to endpoints named on the command line (connect(.., true)); for any
    // other endpoint they only prefill the authentication prompt.
    reader::AuthOptions command_line_auth;
    // Ask for credentials when a producer requires them (AuthPrompt). Off in automated runs (--selftest,
    // --screenshot): such a session just shows its error.
    bool auth_prompt = true;
};

// Loads the embedded UI font at the given scale into the current ImGui context's atlas and applies the style.
// Returns false if the font could not be added (the default font is used then).
bool setup_fonts_and_style(float scale);

class App {
public:
    enum class Tab : int { Selection, Statistics, Messages, Find, Log };

    explicit App(const AppOptions& opt = {});
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    // ---- sources ----
    bool open_file(const std::string& path);
    // "host[:port]", or through an ssh tunnel "ssh://[user@]host[:port]" (reader::parse_endpoint); the latter also
    // remembers the host (add_remote_host). Credentials for a producer that requires authentication: those entered in
    // the prompt for this endpoint in this run, else (command_line: an endpoint named on the command line) the
    // command line's and the environment's, then the settings' key file and the default key file. A stored password
    // or token is not sent by itself when the discovery rows of the endpoint show another producer than the one that
    // accepted it (auth_for): the prompt asks.
    bool connect(const std::string& endpoint, bool command_line = false);
    // A machine whose producers the Sources panel lists over ssh: "ssh://[user@]host" (a producer's port after it
    // is dropped). Kept in the settings (TimelineSettings::remote_hosts), so it is there again at the next start.
    // False if not such a text.
    bool add_remote_host(const std::string& url);
    void remove_remote_host(const std::string& url);
    // What "Connect" does with the text of the address field: an ssh:// address without a producer port adds the
    // host (its producers are then listed), anything else connects.
    bool connect_or_add(const std::string& text);
    // Synthetic data: batch mode is generated incrementally over frames; realtime mode streams forever.
    void add_synthetic(const SynthOptions& o);

    // ---- per frame ----
    void frame();
    // Ingestion only, no UI (e.g. while the window is minimised).
    void background_tick();
    bool needs_redraw() const;
    bool quit_requested() const { return quit_; }

    // ---- access for drivers (selftest, screenshot, tests) ----
    reader::TraceModel& model() { return model_; }
    const reader::Discovery* discovery() const { return discovery_.get(); }  // (null: AppOptions::discovery off)
    Timeline& timeline() { return timeline_; }
    void show_tab(Tab t) {
        pending_tab_ = t;
        tab_pending_ = true;
    }
    void show_bottom_panel(bool v) { show_bottom_ = v; }
    void show_sources_panel(bool v) { show_sources_ = v; }
    // The floating "Messages in view" window: the messages of the selected range, else of the visible time (M).
    void show_message_window(bool v) { show_msg_window_ = v; }
    bool message_window_shown() const { return show_msg_window_; }
    // The frame rate in the status bar (screenshot --settle leaves it out: it differs from run to run).
    void show_frame_rate(bool v) { show_frame_rate_ = v; }
    // Searches in the Find tab (and shows it); min_severity: its severity filter (Warning: warnings and errors).
    void find(const std::string& query, proto::Severity min_severity = proto::Severity::Info);
    // Lists the zones with exactly this name in the Find tab (FindJob::start_name; empty: the unnamed zones), whatever
    // its text search options say: "Find all with this name", a click on a Statistics row.
    void find_name(const std::string& name);
    const StatsJob& stats_job() const { return stats_; }
    // Whole-trace statistics per name (all processes, full durations, no fiber slices) for the distribution in the
    // tooltip of a zone name in Selection and Find. Computed in the background while tooltips ask for it (the first
    // time, and again after the data changed, at most every 2 s); null until computed or for an unknown name.
    const StatsRow* whole_trace_stats(std::string_view name);
    const StatsJob& name_stats_job() const { return name_stats_; }
    const FindJob& find_job() const { return find_; }
    const MessageIndex& message_index() const { return msgs_; }
    void log(std::string line);
    const reader::IngestStats& last_ingest() const { return last_ingest_; }
    double max_ingest_ms() const { return max_ingest_ms_; }
    // Ingestion is paused (e.g. while the selftest measures a pure render sweep).
    void set_ingest_paused(bool p) { ingest_paused_ = p; }
    void set_ingest_budget_ms(double ms) { timeline_.settings.ingest_budget_ms = float(ms); }
    bool dialog_open() const { return dialog_.is_open(); }
    // The live session of an endpoint (as Connection::endpoint(); the latest one): its status (none: no session),
    // and what its Disconnect / Reconnect buttons do (false: it is not running / still running).
    std::optional<reader::ConnectionStatus> session_status(const std::string& endpoint) const;
    bool disconnect(const std::string& endpoint);
    bool reconnect(const std::string& endpoint);
    const std::deque<std::string>& log_lines() const { return log_; }
    // The authentication prompt (drawn from frame(); tests fill and press it).
    AuthPrompt& auth_prompt() { return auth_prompt_; }
    // Credentials entered in the prompt for an endpoint (as Connection::endpoint()) in this run; null if none.
    const reader::AuthOptions* stored_auth(const std::string& endpoint) const;
    // Opens the prompt for the live session of this endpoint (the latest one), as its row's context menu does.
    // False when there is none, it is still running, its producer did not ask for authentication, or a prompt is
    // already open.
    bool prompt_credentials(const std::string& endpoint);
    // Saves everything loaded into path (chrome: as Chrome JSON) at the start of the frame after next (the save
    // dialog's result). False, with the reason in *why, for a file that is still being loaded: writing it would cut
    // off what is not read yet (on Windows the open file only makes the save fail).
    bool request_save(const std::string& path, bool chrome, std::string* why = nullptr);
    // True for sources that never finish (live connections, realtime synthetic data).
    bool is_endless_source(reader::SourceId id) const;
    void show_settings(bool v) { show_settings_ = v; }
    void show_help(bool v) { show_help_ = v; }
    // Next / previous warning or error (E / Shift+E; Timeline::goto_problem): shows the Selection tab, or a note in
    // the toolbar when there is none. Returns whether one was found.
    bool goto_problem(bool forward);
    // Back / forward through the selection history (Timeline::go_back / go_forward): shows the Selection tab.
    // Returns whether there was an entry to go to.
    bool go_back_forward(bool forward);

private:
    struct SessionUi {
        reader::SourceId source = reader::kNone;
        std::shared_ptr<reader::Connection> conn;
        std::string endpoint;
        uint64_t last_events = 0, last_bytes = 0, last_ns = 0;
        double events_per_s = 0, bytes_per_s = 0;
        char tag[64] = "";
        int format = 0;
        int level = 0;
        std::vector<std::string> responses;
        bool command_line = false;  // the endpoint was named on the command line (connect(.., true))
        bool from_prompt = false;   // connected with credentials just entered in the prompt
        bool prompted = false;      // the prompt was shown for this session (it does not come back by itself)
        bool auth_done = false;     // its authentication outcome was taken into the stored entry
    };
    // An entry of the credential store: what was entered in the prompt for an endpoint, and the producer its password
    // and token belong to: the discovery row the prompt showed when it was confirmed, then the producer whose Hello
    // accepted them (instance id and pid).
    struct AuthEntry {
        reader::AuthOptions auth;
        bool bound = false;  // instance_id and pid name that producer
        uint64_t instance_id = 0;
        uint32_t pid = 0;
        bool discovered = false;  // a discovery or remote-listing row has shown that instance on the endpoint
        // Its password or token went to the prompt's connection while bound was false (no row, not accepted yet):
        // they go by themselves to no other connection until a Hello accepts them (else the next process on that
        // address, which may be another one, would get them without a prompt).
        bool handed_out = false;
    };
    struct RemoteHostUi {
        std::string url;  // as in TimelineSettings::remote_hosts
        reader::SshTarget target;
        std::unique_ptr<reader::SshDiscovery> listing;  // null: not listed (AppOptions::remote_listing off)
    };
    struct SynthUi {
        reader::SourceId source = reader::kNone;
        std::unique_ptr<SynthGenerator> gen;
        uint64_t start_ns = 0;
        uint64_t zones_per_frame = 20000;
        bool finished = false;
    };

    void pump_sources();
    // The session's Disconnect button; its Reconnect button (the session is replaced by a new one).
    void disconnect_session(SessionUi& s);
    void reconnect_session(size_t i);
    // Index of the latest session of the endpoint, else SIZE_MAX.
    size_t session_index(const std::string& endpoint) const;
    // Brings remote_hosts_ in step with the settings' list (a listing starts for a new host, ends for a removed one).
    void sync_remote_hosts();
    // One producer of the Sources panel's lists: a connect button, its name, pid and endpoint. via: how it was
    // found ("registry", "ssh", ...), for the tooltip.
    void draw_producer_row(const reader::Announcement& ann, const std::string& endpoint, const char* via);
    void update_jobs();
    void handle_shortcuts();
    void draw_menu_bar();
    void draw_toolbar();
    void draw_status_bar();
    void draw_sources_panel();
    void draw_track_filter();
    void draw_bottom_panel();
    void draw_selection_panel();
    void draw_related_bar(const reader::ZoneRef& ref);
    void draw_related_list(const reader::ZoneRef& ref);
    // Selection panel of the current problem item when it is not a zone (Timeline::current_problem).
    void draw_problem_item(const reader::SeverityItem& it);
    // The problem navigation group of the toolbar: counts, previous / next, errors only.
    void draw_problem_toolbar();
    void draw_stats_panel();
    // Part of a zone's tooltip: the whole-trace distribution of its name, this_ns (>= 0) marked as "this zone".
    void name_distribution_tooltip(std::string_view name, int64_t this_ns);
    void draw_messages_panel();
    // The rows [begin, end) of msgs_ as a table (Messages tab, message window); autoscroll: keep the newest row in
    // view while following live data and scrolled to the bottom.
    void draw_message_table(const char* id, size_t begin, size_t end, bool autoscroll);
    void draw_message_window();
    void draw_find_panel();
    void start_find();  // searches for find_query_ with the current options now
    // The processes Find skips: the hidden ones (sorted), none while find_hidden_ is on.
    std::vector<uint32_t> find_skip_streams() const;
    void draw_log_panel();
    void draw_dialogs();
    // Authentication: the credentials connect() gives a connection to `endpoint`; takes a session's outcome into the
    // stored entry (pump_sources); the prompt's request for a session; the prompt itself (one at a time, sessions
    // that need it wait their turn).
    reader::AuthOptions auth_for(const std::string& endpoint, bool command_line) const;
    // The instance ids and pids of the endpoint's rows in discovery and the remote hosts' listings.
    std::vector<std::pair<uint64_t, uint32_t>> discovered_instances(const std::string& endpoint) const;
    // The stored entry is bound to another producer than the one the endpoint's rows show now (or a row showed it and
    // none does now): its password and token are not sent without asking.
    bool other_producer(const AuthEntry& e, const std::string& endpoint) const;
    // Its password and token are not sent without asking: other_producer, or handed out while not bound.
    bool hold_secrets(const AuthEntry& e, const std::string& endpoint) const;
    void take_auth_outcome(SessionUi& s, const reader::ConnectionStatus& st);
    AuthPrompt::Request auth_request(const SessionUi& s, const reader::ConnectionStatus& st) const;
    void open_auth_prompt(SessionUi& s, const reader::ConnectionStatus& st);
    void update_auth_prompt();
    void do_pending_save();
    // Why path must not be saved to (empty: it may): a file source still loading.
    std::string save_target_problem(const std::string& path) const;
    uint64_t stream_events(const reader::SourceInfo& si) const;

    AppOptions opt_;
    reader::TraceModel model_;
    Timeline timeline_;
    std::unique_ptr<reader::Discovery> discovery_;
    std::vector<SessionUi> sessions_;
    std::vector<RemoteHostUi> remote_hosts_;
    std::vector<SynthUi> synths_;
    reader::IngestStats last_ingest_;
    double max_ingest_ms_ = 0;
    bool ingest_paused_ = false;
    double ingest_rate_bps_ = 0;  // bytes/s ingested (smoothed)
    uint64_t rate_last_ns_ = 0, rate_bytes_ = 0;
    size_t memory_usage_ = 0;
    uint64_t memory_ns_ = 0;
    uint64_t memory_cost_ns_ = 0;  // duration of the last memory_usage() walk

    // jobs
    StatsJob stats_;
    FindJob find_;
    MessageIndex msgs_;
    StatsJob::Params stats_desired_;
    uint64_t stats_desired_ns_ = 0, stats_started_ns_ = 0;
    // Since when stats_ has been running without a break (0 = idle): restarts while running don't reset it.
    uint64_t stats_busy_ns_ = 0;
    uint32_t stats_stable_frames_ = 0;               // frames the requested parameters stayed unchanged (debounce)
    int stats_range_mode_ = 0;                       // 0 visible, 1 selection, 2 whole trace
    int stats_scope_ = -1;                           // -1 all processes, else stream index
    bool stats_fibers_ = false, stats_clip_ = true;  // clipped: "time spent inside the range"
    char stats_filter_[128] = "";
    std::vector<uint32_t> stats_order_;  // sorted indices into stats_.results()
    bool stats_sort_dirty_ = true;
    bool stats_visible_ = false;
    StatsJob name_stats_;                                         // see whole_trace_stats()
    std::unordered_map<std::string, uint32_t> name_stats_index_;  // name -> row of name_stats_.results()
    uint64_t name_stats_wanted_ns_ = 0, name_stats_started_ns_ = 0;
    char find_query_[256] = "";
    bool find_exact_ = false, find_fibers_ = false, find_args_ = true;
    bool find_hidden_ = false;  // also search processes hidden in the timeline
    bool focus_find_ = false;
    bool find_pending_ = false;  // query edited: search once it has been unchanged for kFindDebounceNs
    uint64_t find_edit_ns_ = 0;  // time of the last query edit
    static constexpr uint64_t kFindDebounceNs = 200000000ull;
    FindJob::Keep find_keep_ = FindJob::Keep::Earliest;  // follows the results table's sort order
    std::vector<uint32_t> find_order_;                   // display order: sorted indices into find_.hits()
    uint64_t find_order_gen_ = ~uint64_t(0);
    bool find_sort_dirty_ = true;
    // Severity filters of Find and Messages: 0 all, 1 warnings and errors, 2 errors.
    int find_severity_ = 0;
    int msg_severity_ = 0;
    // "No next error" and the like, shown in the toolbar for a moment after goto_problem found nothing.
    std::string problem_note_;
    uint64_t problem_note_ns_ = 0;
    char msg_filter_[256] = "";
    int msg_level_ = 0;
    bool msg_autoscroll_ = true;
    bool msgs_visible_ = false;
    bool show_msg_window_ = false;
    bool show_frame_rate_ = true;
    // Threads and fibers filter (sources panel): text filter (ImGuiTextFilter syntax), kind (0 all, 1 threads,
    // 2 fibers), only hidden names.
    ImGuiTextFilter track_filter_;
    int track_filter_kind_ = 0;
    bool track_filter_hidden_only_ = false;
    // Matching filter_entries() indices: the names that change the timeline when toggled first (filter_relevance),
    // then the others. track_filter_split_: number of the first ones (rows.size() when there are no others).
    std::vector<uint32_t> track_filter_rows_;
    size_t track_filter_split_ = 0;
    uint64_t track_filter_key_ = ~0ull;  // inputs track_filter_rows_ was built for
    // A click on a name (not its checkbox) toggles it once the double-click time has passed without a second click:
    // a double-click goes to the name in the timeline instead (Timeline::go_to_name) and leaves it as it was. The
    // release of the double-click's second click is not a click (track_filter_skip_release_).
    bool track_filter_click_ = false, track_filter_click_fiber_ = false, track_filter_skip_release_ = false;
    std::string track_filter_click_name_;
    double track_filter_click_t_ = 0;  // ImGui::GetTime() of the click
    void apply_track_filter_click(bool now);
    // Selection panel: resolved flow chains of the selected zone (re-resolved when the zone, the flow data
    // generation or - at most 4x per second - the number of flow points changes; not every frame).
    struct SelChains {
        reader::ZoneRef ref;
        uint64_t gen = ~0ull;
        uint64_t points = 0;  // TraceModel::flow_points_added() + flow_point_count() when built (adds and evictions)
        uint64_t built_ns = 0;
        std::vector<std::vector<reader::ResolvedFlowPoint>> chains;
    } sel_chains_;
    struct RelList {  // the highlighted related zones merged in time order (draw_related_list)
        struct Row {
            int64_t begin_tl;
            reader::ZoneRef ref;
            uint8_t dir;  // RelatedDirection it is listed under
        };
        uint64_t serial = ~0ull, sig = 0, built_ns = 0;  // mask + RelatedState serials, stream offsets, build time
        size_t n = ~size_t(0);                           // total zones of the searches at build time
        std::vector<Row> rows;
    } rel_list_;

    // UI state
    bool show_sources_ = true, show_bottom_ = true;
    float sources_w_ = 0, bottom_h_ = 0, sel_left_w_ = 0;  // splitters (0: default)
    Tab current_tab_ = Tab::Selection;
    Tab pending_tab_ = Tab::Selection;
    bool tab_pending_ = false;
    bool quit_ = false;
    bool show_help_ = false;
    bool show_settings_ = false;
    bool show_metrics_ = false;
    char connect_buf_[128] = "127.0.0.1:47474";
    FileDialog dialog_;
    enum class DialogPurpose { None, Open, SaveSession, ExportChrome } dialog_purpose_ = DialogPurpose::None;
    std::string pending_save_path_;
    bool pending_save_chrome_ = false;
    int pending_save_frames_ = 0;
    std::deque<std::string> log_;
    uint64_t start_ns_ = 0;
    // Authentication credentials, kept in memory for the life of the viewer, never written out:
    // per endpoint, what was entered in the prompt (authoritative for that endpoint: no merge with other sources;
    // after a refusal without its password and token) and the producer that accepted it; the last values entered in
    // any prompt (prefill for the next); the command line's and environment's (AppOptions::command_line_auth).
    std::map<std::string, AuthEntry> auth_by_endpoint_;
    reader::AuthOptions auth_last_entered_;
    bool auth_entered_ = false;  // auth_last_entered_ holds a prompt's values
    reader::AuthOptions cli_auth_;
    AuthPrompt auth_prompt_;
    reader::SourceId auth_prompt_source_ = reader::kNone;  // the session the prompt is open for
    char auth_key_buf_[1024] = "";                         // View > Settings: the key file field
    float memory_budget_mb_ = 0;                           // the settings field (may be mid-edit)
    float memory_budget_applied_mb_ = 0;  // the budget last given to the model (TimelineSettings::memory_budget_mib)
};

}  // namespace svkt::viewer
