// svkt_viewer entry point: GLFW window + OpenGL3 + Dear ImGui shell around svkt::viewer::App.
//
// Modes:
//   interactive (default)       --open f.svkt ... --connect host:port ... --synth N --demo
//   --selftest [--zones N]      generate synthetic data in memory, ingest it time-sliced while rendering, sweep
//                               zoom/pan over the whole range, print frame-time percentiles + ingestion rate, exit 0/1
//   --screenshot out.png        load (--open / --synth), render a frame offscreen and write a PNG
#include "app.hpp"
#include "file_dialog.hpp"
#include "format.hpp"
#include "gl_util.hpp"
#include "png.hpp"
#include "prefs.hpp"
#include "synth.hpp"

#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "imgui_impl_opengl3_loader.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

// The library's version header (include/svkt), not on this target's include path (it links svkt::reader only).
#include "../../include/svkt/version.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

using namespace svkt::viewer;
using svkt::reader::monotonic_ns;

namespace {

struct Options {
    std::vector<std::string> open, connect;
    std::vector<std::string> remote_hosts;  // --remote-host
    bool selftest = false, show = false, demo = false;
    uint64_t zones = 2000000;
    uint64_t synth = 0;
    int frames = 600;
    double max_p95_ms = 0;
    std::string screenshot;
    int width = 1600, height = 900;
    std::string focus;
    bool have_focus = false;
    double view_a = -1, view_b = -1;
    float mouse_x = 0, mouse_y = 0;  // --mouse: where the mouse rests in a screenshot
    bool have_mouse = false;
    std::string tab;
    std::string find;       // --find: search for this in the Find tab
    int find_severity = 0;  // --find-severity: 1 warnings and errors, 2 errors only
    float label_width = 0;  // --label-width: width of the timeline's label column (0: default)
    bool discovery = true, multicast = true;
    double ingest_budget_ms = 6.0;
    uint64_t memory_budget_bytes = 0;  // 0 = unlimited
    float scale = 0;
    uint32_t streams = 3, threads = 8, fibers = 6;
    bool flows = false;
    bool flow_labels = false;       // --flow-names: the name of each flow point next to it
    unsigned related = 0;           // --related: highlighted directions of the focused zone (bit 1 << RelatedDirection)
    bool arrange = false;           // --arrange: arrange the tracks of its related zones at the top
    std::vector<std::string> hide;  // --hide: hide thread names / fiber groups containing this text
    std::vector<std::string> pin_counters, hide_counters;  // --pin-counter / --hide-counter NAME
    std::vector<std::string> pin_threads, pin_fibers;      // --pin-thread NAME / --pin-fibers KEY
    std::vector<std::string> collapse_groups;              // --collapse-group NAME
    bool all_tracks = false;                               // --all-tracks: also lay out tracks idle in the view
    bool arrange_only = false;    // --arrange-only: --arrange, then show only the arranged tracks
    int problem = 0;              // --problem N: go to the next warning / error N times (N < 0: previous)
    bool errors_only = false;     // --errors-only: --problem goes to errors only
    bool message_window = false;  // --message-window: show the floating "Messages in view" window
    float scroll_px = -1;         // --scroll PX: scroll the track rows down by PX pixels
    bool settle = false;          // --settle: steady highlights, capture after fades and throttled rebuilds are over
    // Given on the command line: override the saved settings for this run.
    bool have_max_depth = false, have_time_axis = false, have_ingest_budget = false, have_memory_budget = false;
    uint32_t max_depth = 0;
    TimeAxis time_axis = TimeAxis::Relative;
    bool settings_file = true;  // --no-settings: neither read nor write the settings file
    double wait_s = -1;         // screenshot: extra seconds to render before capturing (default 3 with live sources)
    bool frame_stats = false;   // screenshot: print frame / ingest / eviction times during the --wait loop
    svkt::reader::AuthOptions auth;  // --auth-user, --auth-key
    bool auth_prompt = false;        // screenshot: --auth-prompt (automated runs show no prompt otherwise)
};

void usage() {
    std::printf(
        "svkt_viewer - SVKT trace viewer\n\n"
        "usage: svkt_viewer [options]\n"
        "  --version                 print the version and exit\n"
        "  --open FILE.svkt          open a trace file (repeatable; files are also accepted without --open)\n"
        "  --connect HOST[:PORT]     connect to a live producer (repeatable); through an ssh tunnel:\n"
        "                            ssh://[USER@]HOST[:PORT] (PORT: the producer's port there)\n"
        "  --remote-host [USER@]HOST list that machine's producers over ssh in the Sources panel\n"
        "                            (repeatable; remembered like a host added there)\n"
        "  --auth-user NAME          user name for producers that require a password (else $SVKT_AUTH_USER)\n"
        "  --auth-key FILE           private key file for producers that require a key (else $SVKT_AUTH_KEY,\n"
        "                            else the settings' key file, else the default key file)\n"
        "                            These, $SVKT_AUTH_PASSWORD and $SVKT_AUTH_TOKEN go to the --connect endpoints\n"
        "                            only; any other producer that requires authentication asks for it\n"
        "  --synth N                 generate N synthetic zones in memory\n"
        "  --demo                    endless realtime synthetic data (exercises follow-live / open zones)\n"
        "     --streams/--threads/--fibers N   synthetic data for --synth, --demo and --selftest: processes,\n"
        "                            threads and fibers per process (default 3/8/6; --demo: at most 4 threads)\n"
        "  --no-discovery            do not scan for producers;  --no-multicast: registry only\n"
        "  --ingest-budget-ms X      time slice per frame for ingestion (default 6)\n"
        "  --memory-budget-mb N      model memory budget while live (default unlimited); --screenshot of files\n"
        "                            or --synth applies it once after loading\n"
        "  --scale S                 UI scale (default: monitor content scale)\n"
        "  --selftest                headless performance self test (synthetic data), exit 0/1\n"
        "     --zones N              zones to generate (default 2e6; accepts 1e7)\n"
        "     --frames N             frames in the zoom/pan sweep (default 600)\n"
        "     --max-p95-ms X         fail if the sweep's p95 frame time exceeds X\n"
        "     --show                 show the window while testing\n"
        "  --screenshot OUT.png      render one frame after loading and write a PNG\n"
        "     --width W --height H   image size (default 1600x900)\n"
        "     --view A:B             view fractions of the whole range (e.g. 0.4:0.41); with --focus: zoom\n"
        "                            there after selecting the focused zone\n"
        "     --focus [NAME]         zoom to a zone (with args) whose name contains NAME, select and hover it\n"
        "     --tab NAME             bottom panel tab: selection|statistics|messages|find|log\n"
        "     --message-window       show the floating 'Messages in view' window (M)\n"
        "     --scroll PX            scroll the track rows down by PX pixels\n"
        "     --settle               capture a settled frame (for images that should look the same every run):\n"
        "                            highlights steady (no pulse), no frame rate in the status bar, render 2 s\n"
        "                            first so that flashes have faded and throttled rebuilds (overview, fiber\n"
        "                            packing) have caught up\n"
        "     --find TEXT           search for TEXT (zone names and arguments) and show the Find tab\n"
        "     --find-severity warnings|errors  only zones with warnings and errors / errors (also without --find)\n"
        "     --label-width W        width of the track name column in pixels\n"
        "     --mouse X,Y            rest the mouse at this pixel (instead of on the --focus zone), long enough\n"
        "                            for the tooltip there to show\n"
        "     --flows               enable 'all flows in view'\n"
        "     --flow-names          enable 'flow point names'\n"
        "     --related prec|fol|both|all  with --focus: highlight its preceding / following / both / connected\n"
        "                            zones and fit the view to them\n"
        "     --arrange              with --focus: arrange the tracks of its related zones (the --related\n"
        "                            directions, else preceding + following) at the top\n"
        "     --arrange-only         as --arrange, and show only the arranged tracks\n"
        "     --wait S               keep rendering S seconds before capturing (default 3 s with live sources)\n"
        "     --frame-stats          during --wait: print the slowest frame, ingest and memory-budget times and\n"
        "                            the model memory every second, and the frame time distribution at the end\n"
        "     --hide TEXT            hide thread names and fiber groups containing TEXT (repeatable)\n"
        "     --pin-counter NAME     pin the counter plots named NAME to the band at the top (repeatable)\n"
        "     --hide-counter NAME    hide the counter plots named NAME (repeatable)\n"
        "     --pin-thread NAME      pin the threads named NAME to the band at the top (repeatable)\n"
        "     --pin-fibers KEY       pin the fiber group KEY (as its header shows it) to the band (repeatable)\n"
        "                            (pins in the order given: counters, then threads, then fiber groups)\n"
        "     --collapse-group NAME  collapse the thread group of the threads named NAME, in every process\n"
        "                            (repeatable)\n"
        "     --all-tracks           also show tracks with nothing in the view (turns off 'Hide idle tracks')\n"
        "     --problem N            go to the next warning or error N times (E; negative: previous, Shift+E),\n"
        "                            from the start (end) of the view or the --focus zone\n"
        "     --errors-only          --problem goes to errors only\n"
        "     --auth-prompt          ask for credentials when a --connect producer requires them, as the\n"
        "                            interactive viewer does (a screenshot run otherwise shows the error only)\n"
        "  --max-depth N             show at most N depth rows per track (0 = all)\n"
        "  --time-axis seconds|local|utc  time ruler: seconds from the origin (default) or wall clock\n"
        "  --no-settings             neither read nor write the settings file (View menu and View > Settings,\n"
        "                            saved in %%APPDATA%%\\svkt\\viewer.ini or ~/.config/svkt/viewer.ini;\n"
        "                            --screenshot and --selftest never use it)\n");
}

bool parse_u64(const char* s, uint64_t& out) {
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || *end || !(v >= 0) || v > 1e15) return false;
    out = static_cast<uint64_t>(std::llround(v));
    return true;
}

// A memory budget in MiB (fractions allowed; 0 = none). Values whose byte count does not fit size_t are rejected
// instead of wrapping to a tiny budget (or to 0 = unlimited).
bool parse_budget_mib(const char* s, uint64_t& bytes) {
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || *end || !(v >= 0) || v > double(SIZE_MAX >> 20)) return false;
    const double b = v * 1048576.0;
    if (v > 0 && b < 1.0) return false;
    bytes = static_cast<uint64_t>(b);  // b <= 2^64 - 2^20: in range
    return true;
}

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* what) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", what);
                return nullptr;
            }
            return argv[++i];
        };
        auto num = [&](uint64_t& out) {
            const char* v = next(a.c_str());
            if (!v || !parse_u64(v, out)) {
                std::fprintf(stderr, "invalid number for %s\n", a.c_str());
                return false;
            }
            return true;
        };
        uint64_t u = 0;
        if (const int r = parse_auth_arg(argc, argv, i, o.auth); r != 0) {
            if (r < 0) {
                std::fprintf(stderr, "missing value for %s\n", a.c_str());
                return false;
            }
        } else if (a == "--help" || a == "-h") {
            usage();
            std::exit(0);
        } else if (a == "--version") {
            std::printf("svkt_viewer %s\n", SVKT_VERSION_STRING);
            std::exit(0);
        } else if (a == "--open") {
            const char* v = next("--open");
            if (!v) return false;
            o.open.push_back(v);
        } else if (a == "--connect") {
            const char* v = next("--connect");
            if (!v) return false;
            o.connect.push_back(v);
        } else if (a == "--remote-host") {
            const char* v = next("--remote-host");
            if (!v) return false;
            namespace rd = svkt::reader;
            const std::string url = rd::is_ssh_endpoint(v) ? std::string(v) : "ssh://" + std::string(v);
            rd::SshTarget t;
            uint16_t port = 0;
            std::string err;
            if (!rd::parse_ssh_endpoint(url, t, port, &err) || port) {
                std::fprintf(stderr, "bad --remote-host '%s': %s\n", v,
                             port ? "expected [user@]host (a machine, without a producer's port)" : err.c_str());
                return false;
            }
            o.remote_hosts.push_back(t.url());
        } else if (a == "--selftest") o.selftest = true;
        else if (a == "--show") o.show = true;
        else if (a == "--demo") o.demo = true;
        else if (a == "--flows") o.flows = true;
        else if (a == "--flow-names") o.flow_labels = true;
        else if (a == "--arrange") o.arrange = true;
        else if (a == "--all-tracks") o.all_tracks = true;
        else if (a == "--errors-only") o.errors_only = true;
        else if (a == "--problem") {
            const char* v = next("--problem");
            if (!v) return false;
            o.problem = std::clamp(std::atoi(v), -100000, 100000);
        } else if (a == "--arrange-only") o.arrange = o.arrange_only = true;
        else if (a == "--related") {
            const char* nv = next("--related");
            if (!nv) return false;
            const std::string v = nv;
            o.related = v == "prec" ? 1u : v == "fol" ? 2u : v == "both" ? 3u : v == "all" ? 4u : 0u;
            if (!o.related) {
                std::fprintf(stderr, "--related: expected prec, fol, both or all\n");
                return false;
            }
        } else if (a == "--no-settings") o.settings_file = false;
        else if (a == "--auth-prompt") o.auth_prompt = true;
        else if (a == "--no-discovery") o.discovery = false;
        else if (a == "--no-multicast") o.multicast = false;
        else if (a == "--zones") {
            if (!num(o.zones)) return false;
        } else if (a == "--synth") {
            if (!num(o.synth)) return false;
        } else if (a == "--frames") {
            if (!num(u)) return false;
            o.frames = static_cast<int>(std::clamp<uint64_t>(u, 10, 1000000));
        } else if (a == "--streams") {
            if (!num(u)) return false;
            o.streams = static_cast<uint32_t>(std::clamp<uint64_t>(u, 1, 64));
        } else if (a == "--threads") {
            if (!num(u)) return false;
            o.threads = static_cast<uint32_t>(std::clamp<uint64_t>(u, 1, 256));
        } else if (a == "--fibers") {
            if (!num(u)) return false;
            o.fibers = static_cast<uint32_t>(std::min<uint64_t>(u, 4096));
        } else if (a == "--max-p95-ms") {
            const char* v = next("--max-p95-ms");
            if (!v) return false;
            o.max_p95_ms = std::atof(v);
        } else if (a == "--screenshot") {
            const char* v = next("--screenshot");
            if (!v) return false;
            o.screenshot = v;
        } else if (a == "--width") {
            if (!num(u)) return false;
            o.width = static_cast<int>(std::clamp<uint64_t>(u, 320, 8192));
        } else if (a == "--height") {
            if (!num(u)) return false;
            o.height = static_cast<int>(std::clamp<uint64_t>(u, 240, 8192));
        } else if (a == "--focus") {
            o.have_focus = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') o.focus = argv[++i];
        } else if (a == "--view") {
            const char* v = next("--view");
            if (!v || std::sscanf(v, "%lf:%lf", &o.view_a, &o.view_b) != 2 || !(o.view_b > o.view_a)) {
                std::fprintf(stderr, "invalid --view (expected A:B with 0 <= A < B <= 1)\n");
                return false;
            }
        } else if (a == "--hide") {
            const char* v = next("--hide");
            if (!v) return false;
            o.hide.push_back(v);
        } else if (a == "--pin-counter" || a == "--hide-counter") {
            const char* v = next(a == "--pin-counter" ? "--pin-counter" : "--hide-counter");
            if (!v) return false;
            (a == "--pin-counter" ? o.pin_counters : o.hide_counters).push_back(v);
        } else if (a == "--pin-thread" || a == "--pin-fibers") {
            const char* v = next(a == "--pin-thread" ? "--pin-thread" : "--pin-fibers");
            if (!v) return false;
            (a == "--pin-thread" ? o.pin_threads : o.pin_fibers).push_back(v);
        } else if (a == "--collapse-group") {
            const char* v = next("--collapse-group");
            if (!v) return false;
            o.collapse_groups.push_back(v);
        } else if (a == "--message-window") {
            o.message_window = true;
        } else if (a == "--settle") {
            o.settle = true;
        } else if (a == "--scroll") {
            const char* v = next("--scroll");
            if (!v) return false;
            o.scroll_px = std::strtof(v, nullptr);
        } else if (a == "--tab") {
            const char* v = next("--tab");
            if (!v) return false;
            o.tab = v;
        } else if (a == "--find") {
            const char* v = next("--find");
            if (!v) return false;
            o.find = v;
        } else if (a == "--find-severity") {
            const char* nv = next("--find-severity");
            if (!nv) return false;
            const std::string_view v = nv;
            o.find_severity = v == "warnings" ? 1 : v == "errors" ? 2 : 0;
            if (!o.find_severity) {
                std::fprintf(stderr, "--find-severity: expected warnings or errors\n");
                return false;
            }
        } else if (a == "--label-width") {
            if (!num(u)) return false;
            o.label_width = static_cast<float>(std::min<uint64_t>(u, 8192));
        } else if (a == "--ingest-budget-ms") {
            const char* v = next(a.c_str());
            if (!v) return false;
            o.ingest_budget_ms = std::clamp(std::atof(v), 0.5, 100.0);
            o.have_ingest_budget = true;
        } else if (a == "--memory-budget-mb") {
            const char* v = next(a.c_str());
            if (!v || !parse_budget_mib(v, o.memory_budget_bytes)) {
                std::fprintf(stderr, "invalid --memory-budget-mb (MiB, 0 = unlimited, at most %llu)\n",
                             static_cast<unsigned long long>(SIZE_MAX >> 20));
                return false;
            }
            o.have_memory_budget = true;
        } else if (a == "--mouse") {
            const char* v = next("--mouse");
            if (!v || std::sscanf(v, "%f,%f", &o.mouse_x, &o.mouse_y) != 2) {
                std::fprintf(stderr, "invalid --mouse (expected X,Y in pixels)\n");
                return false;
            }
            o.have_mouse = true;
        } else if (a == "--wait") {
            const char* v = next("--wait");
            if (!v) return false;
            o.wait_s = std::clamp(std::atof(v), 0.0, 3600.0);
        } else if (a == "--frame-stats") {
            o.frame_stats = true;
        } else if (a == "--time-axis") {
            const char* v = next("--time-axis");
            if (!v) return false;
            const std::string_view t = v;
            o.have_time_axis = true;
            if (t == "seconds") o.time_axis = TimeAxis::Relative;
            else if (t == "local") o.time_axis = TimeAxis::LocalTime;
            else if (t == "utc") o.time_axis = TimeAxis::Utc;
            else {
                std::fprintf(stderr, "invalid --time-axis (seconds, local or utc)\n");
                return false;
            }
        } else if (a == "--max-depth") {
            if (!num(u)) return false;
            o.max_depth = static_cast<uint32_t>(std::min<uint64_t>(u, 4096));
            o.have_max_depth = true;
        } else if (a == "--scale") {
            const char* v = next("--scale");
            if (!v) return false;
            o.scale = static_cast<float>(std::atof(v));
        } else if (!a.empty() && a[0] != '-') {
            o.open.push_back(a);  // bare file argument
        } else {
            std::fprintf(stderr, "unknown option %s (see --help)\n", a.c_str());
            return false;
        }
    }
    return true;
}

App* g_app = nullptr;
bool g_rescale = false;

void glfw_error(int code, const char* desc) { std::fprintf(stderr, "GLFW error %d: %s\n", code, desc); }

void drop_callback(GLFWwindow*, int count, const char** paths) {
    if (!g_app) return;
    for (int i = 0; i < count; ++i) g_app->open_file(paths[i]);
}

void scale_callback(GLFWwindow*, float, float) { g_rescale = true; }

// One rendered frame. `mouse` (optional) overrides the mouse position; `target` renders offscreen.
struct FrameTiming {
    double total_ms = 0, ui_ms = 0, ingest_ms = 0, timeline_ms = 0;
};

FrameTiming render_frame(GLFWwindow* window, App& app, const ImVec2* mouse, gl::Offscreen* target, int fixed_w = 0,
                         int fixed_h = 0) {
    FrameTiming ft;
    const uint64_t t0 = monotonic_ns();
    glfwPollEvents();
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGuiIO& io = ImGui::GetIO();
    if (fixed_w > 0) {
        io.DisplaySize = ImVec2(float(fixed_w), float(fixed_h));
        io.DisplayFramebufferScale = ImVec2(1, 1);
    }
    if (mouse) io.AddMousePosEvent(mouse->x, mouse->y);
    ImGui::NewFrame();
    const uint64_t t_ui = monotonic_ns();
    app.frame();
    ft.ui_ms = double(monotonic_ns() - t_ui) / 1e6;
    ft.ingest_ms = app.last_ingest().ms;
    ft.timeline_ms = app.timeline().stats().ms;
    ImGui::Render();
    int fbw = fixed_w, fbh = fixed_h;
    if (target) target->bind();
    else glfwGetFramebufferSize(window, &fbw, &fbh);
    glViewport(0, 0, fbw, fbh);
    glClearColor(0.08f, 0.085f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    if (target) target->unbind();
    else glfwSwapBuffers(window);
    gl::finish();
    ft.total_ms = double(monotonic_ns() - t0) / 1e6;
    return ft;
}

struct Pct {
    double p50 = 0, p95 = 0, max = 0, mean = 0;
};
Pct percentiles(std::vector<double> v) {
    Pct p;
    if (v.empty()) return p;
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return v[std::min(v.size() - 1, size_t(q * double(v.size() - 1) + 0.5))]; };
    p.p50 = at(0.5);
    p.p95 = at(0.95);
    p.max = v.back();
    double s = 0;
    for (double x : v) s += x;
    p.mean = s / double(v.size());
    return p;
}

// Loads all sources completely while rendering (time-sliced). Returns false on timeout.
bool load_all(GLFWwindow* window, App& app, double timeout_s, std::vector<FrameTiming>* timings = nullptr,
              const std::vector<int>* fixed = nullptr) {
    const uint64_t t0 = monotonic_ns();
    for (;;) {
        const FrameTiming ft =
            render_frame(window, app, nullptr, nullptr, fixed ? (*fixed)[0] : 0, fixed ? (*fixed)[1] : 0);
        if (timings) timings->push_back(ft);
        // Live connections never finish: only files / in-memory sources are waited for.
        bool done = true;
        bool live = false;
        for (const auto& si : app.model().sources()) {
            if (app.is_endless_source(si.id)) live = true;
            else if (!si.done) done = false;
        }
        if (!live && app.last_ingest().pending) done = false;
        if (done) return true;
        if (double(monotonic_ns() - t0) / 1e9 > timeout_s) return false;
    }
}

int run_selftest(GLFWwindow* window, App& app, const Options& o) {
    using namespace svkt::reader;
    bool ok = true;
    auto fail = [&](const char* why) {
        std::printf("selftest: FAIL: %s\n", why);
        ok = false;
    };
    app.show_sources_panel(true);
    app.set_ingest_budget_ms(o.ingest_budget_ms);
    TraceModel& m = app.model();

    // ---- 1. generate in memory ----
    SynthOptions so;
    so.zones = o.zones;
    so.streams = o.streams;
    so.threads = o.threads;
    so.fibers = o.fibers;
    so.batch_bytes = 1u << 20;
    const SourceId src = m.add_manual_source("selftest synthetic");
    uint64_t t0 = monotonic_ns();
    SynthGenerator gen(so, [&](uint32_t sid, std::vector<uint8_t>&& b) { m.feed(src, sid, b.data(), b.size()); });
    while (gen.step(1000000)) {
    }
    gen.finish();
    m.end_manual_source(src);
    const double gen_s = double(monotonic_ns() - t0) / 1e9;
    std::printf("selftest: generated %llu zones + %llu fiber slices (%llu events, %s) in %.2f s (%.2f M zones/s)\n",
                static_cast<unsigned long long>(gen.zones()), static_cast<unsigned long long>(gen.fiber_slices()),
                static_cast<unsigned long long>(gen.events()), format_bytes(gen.bytes()).c_str(), gen_s,
                double(gen.zones()) / gen_s / 1e6);
    std::fflush(stdout);

    // ---- 2. time-sliced ingestion while rendering ----
    std::vector<FrameTiming> ingest_frames;
    t0 = monotonic_ns();
    if (!load_all(window, app, 900.0, &ingest_frames)) fail("ingestion did not finish within 900 s");
    const double ingest_wall = double(monotonic_ns() - t0) / 1e9;
    double ingest_busy = 0;
    std::vector<double> ft_ingest;
    for (const auto& f : ingest_frames) {
        ingest_busy += f.ingest_ms;
        ft_ingest.push_back(f.total_ms);
    }
    const Pct pi = percentiles(ft_ingest);
    const uint64_t events = m.total_events();
    std::printf(
        "selftest: ingested %llu events in %.2f s wall over %zu frames (%.2f M events/s wall, %.2f M events/s "
        "in ingest slices of <= %.1f ms; longest ingest call %.1f ms)\n",
        static_cast<unsigned long long>(events), ingest_wall, ingest_frames.size(), double(events) / ingest_wall / 1e6,
        ingest_busy > 0 ? double(events) / (ingest_busy / 1e3) / 1e6 : 0.0, o.ingest_budget_ms, app.max_ingest_ms());
    std::printf("selftest: frame time while ingesting: p50 %.2f ms, p95 %.2f ms, max %.2f ms\n", pi.p50, pi.p95,
                pi.max);
    const uint64_t expect = gen.zones() + gen.fiber_slices();
    uint64_t dups = 0;
    for (const auto& s : m.streams()) dups += s->duplicates_dropped();
    std::printf("selftest: model: %zu streams, %zu tracks, %llu zones (expected %llu, %llu duplicates), memory %s\n",
                m.streams().size(), m.tracks().size(), static_cast<unsigned long long>(m.total_zones()),
                static_cast<unsigned long long>(expect), static_cast<unsigned long long>(dups),
                format_bytes(m.memory_usage()).c_str());
    if (m.streams().size() != so.streams) fail("unexpected number of streams");
    if (m.total_zones() != expect) fail("zone count mismatch");

    // ---- 3. sweep zoom / pan over the whole range ----
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    tl.follow_live = false;
    const int64_t first = m.timeline_first(), last = m.timeline_last();
    const double span = double(last - first);
    int fbw = 0, fbh = 0;
    glfwGetWindowSize(window, &fbw, &fbh);
    // Render once so the layout (area width) is known.
    render_frame(window, app, nullptr, nullptr);
    const float area_w = tl.area_width();
    std::vector<double> ft_total, ft_ui, ft_tl;
    uint64_t items = 0, hovers = 0, frames_with_items = 0;
    uint64_t rng = 12345;
    auto rnd = [&]() {
        rng = svkt::proto::splitmix64(rng);
        return double(rng >> 11) * (1.0 / 9007199254740992.0);
    };
    app.find("infer");
    const int N = o.frames;
    int hold = 0;
    double hold_c = 0.5, hold_w = 1.0;
    for (int i = 0; i < N; ++i) {
        const double u = double(i) / double(std::max(1, N - 1));
        double center = 0.5, width = 1.0;  // fractions of the whole range
        if (u < 0.25) {                    // A: zoom from everything down to 1e-6 of the range around the middle
            const double k = u / 0.25;
            width = std::pow(1e-6, k);
            center = 0.5;
        } else if (u < 0.5) {  // B: pan across the range at 1e-3 zoom
            const double k = (u - 0.25) / 0.25;
            width = 1e-3;
            center = k;
            if (i % 50 == 0) app.show_tab(App::Tab::Statistics);
        } else if (u < 0.75) {  // C: zoom out from 1e-7 at 25% to everything while panning to 75%
            const double k = (u - 0.5) / 0.25;
            width = std::pow(1e-7, 1.0 - k);
            center = 0.25 + 0.5 * k;
            tl.settings.all_flows_in_view = true;
        } else {  // D: random jumps, held for a few frames so jobs can settle
            if (hold <= 0) {
                hold_c = rnd();
                hold_w = std::pow(10.0, -6.0 * rnd());
                hold = 8;
                if (i % 3 == 0) app.show_tab(App::Tab::Messages);
                else if (i % 3 == 1) app.show_tab(App::Tab::Statistics);
                else app.show_tab(App::Tab::Selection);
            }
            --hold;
            center = hold_c;
            width = hold_w;
            tl.settings.all_flows_in_view = (i / 40) % 2 == 0;
        }
        const double w_ns = std::max(1000.0, span * width);
        const double s_ns = double(first) + span * center - w_ns / 2;
        tl.set_view(static_cast<int64_t>(s_ns), w_ns / std::max(1.0f, area_w));
        // Mouse in the middle of the timeline area, sweeping vertically over the tracks.
        const ImVec2 mouse(float(fbw) * 0.62f, float(fbh) * (0.2f + 0.5f * float((i * 7) % 100) / 100.0f));
        const FrameTiming ft = render_frame(window, app, &mouse, nullptr);
        ft_total.push_back(ft.total_ms);
        ft_ui.push_back(ft.ui_ms);
        ft_tl.push_back(ft.timeline_ms);
        const DrawStats& ds = tl.stats();
        items += ds.items;
        if (ds.items > 0) ++frames_with_items;
        if (tl.hover().kind == Hover::Kind::Zone || tl.hover().kind == Hover::Kind::Merged) ++hovers;
        if (i == N / 3 && tl.hover().kind == Hover::Kind::Zone) tl.select(tl.hover().ref, false);
    }
    // Let the jobs finish (bounded): statistics over the final view, and the find started above.
    app.show_tab(App::Tab::Statistics);
    const uint64_t t_jobs = monotonic_ns();
    for (int i = 0; i < 100000 && double(monotonic_ns() - t_jobs) < 30e9; ++i) {
        render_frame(window, app, nullptr, nullptr);
        if (i > 10 && !app.find_job().running() && !app.stats_job().running() && app.stats_job().has_results()) break;
    }
    const Pct pt = percentiles(ft_total), pu = percentiles(ft_ui), pl = percentiles(ft_tl);
    std::printf(
        "selftest: sweep %d frames (%dx%d): frame time p50 %.2f ms, p95 %.2f ms, max %.2f ms (mean %.2f ms, %.0f "
        "fps)\n",
        N, fbw, fbh, pt.p50, pt.p95, pt.max, pt.mean, pt.mean > 0 ? 1000.0 / pt.mean : 0.0);
    std::printf(
        "selftest:   UI build (CPU) p50 %.2f / p95 %.2f / max %.2f ms; timeline draw p50 %.2f / p95 %.2f / max %.2f "
        "ms\n",
        pu.p50, pu.p95, pu.max, pl.p50, pl.p95, pl.max);
    std::printf(
        "selftest:   %.0f items/frame on average; %llu frames hovered a zone; find('infer'): %llu matches; stats: %s\n",
        double(items) / double(N), static_cast<unsigned long long>(hovers),
        static_cast<unsigned long long>(app.find_job().total_matches()),
        app.stats_job().has_results() ? (std::to_string(app.stats_job().results().size()) + " names").c_str() : "none");
    const uint32_t gl_err = gl::error();
    if (gl_err != 0) fail("OpenGL error reported");
    if (frames_with_items < uint64_t(N) * 9 / 10) fail("too many frames drew nothing");
    if (hovers == 0) fail("hover never hit a zone");
    if (!app.find_job().has_results() || app.find_job().total_matches() == 0) fail("find returned nothing");
    if (!app.stats_job().has_results()) fail("statistics never completed");
    if (o.max_p95_ms > 0 && pt.p95 > o.max_p95_ms) fail("p95 frame time above --max-p95-ms");
    std::printf("selftest: %s\n", ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    return ok ? 0 : 1;
}

int run_screenshot(GLFWwindow* window, App& app, const Options& o) {
    using namespace svkt::reader;
    const std::vector<int> fixed{o.width, o.height};
    std::vector<FrameTiming> load_frames;
    const uint64_t t_load = monotonic_ns();
    if (!load_all(window, app, 900.0, &load_frames, &fixed))
        std::fprintf(stderr, "screenshot: loading timed out; capturing anyway\n");
    {
        std::vector<double> ft;
        for (const auto& f : load_frames) ft.push_back(f.total_ms);
        const Pct p = percentiles(ft);
        std::printf(
            "screenshot: loaded %llu events in %.2f s over %zu frames (frame p50 %.1f ms, p95 %.1f ms, max %.1f ms; "
            "longest ingest call %.1f ms)\n",
            static_cast<unsigned long long>(app.model().total_events()), double(monotonic_ns() - t_load) / 1e9,
            load_frames.size(), p.p50, p.p95, p.max, app.max_ingest_ms());
    }
    Timeline& tl = app.timeline();
    TraceModel& m = app.model();
    bool live = false;
    for (const auto& si : m.sources())
        if (app.is_endless_source(si.id)) live = true;
    const double wait = o.wait_s >= 0 ? o.wait_s : (live ? 3.0 : 0.0);
    if (!o.frame_stats) {
        for (uint64_t tw = monotonic_ns(); double(monotonic_ns() - tw) / 1e9 < wait;)
            render_frame(window, app, nullptr, nullptr, o.width, o.height);
    } else {
        // One line per second: the slowest frame and what it spent in ingest() and in budget enforcement (part of
        // ingest), the model memory and events; at the end the distribution over the whole loop.
        std::vector<double> all;
        const uint64_t tw = monotonic_ns();
        uint64_t next_line = tw + 1'000'000'000ull;
        double sec_max = 0, sec_ingest = 0, sec_budget = 0;
        uint64_t sec_frames = 0, budget_calls = m.budget_stats().calls;
        while (double(monotonic_ns() - tw) / 1e9 < wait) {
            const FrameTiming ft = render_frame(window, app, nullptr, nullptr, o.width, o.height);
            all.push_back(ft.total_ms);
            ++sec_frames;
            const auto& bs = m.budget_stats();
            const double budget_ms = bs.calls != budget_calls ? bs.last_ms : 0.0;
            budget_calls = bs.calls;
            if (ft.total_ms > sec_max) {
                sec_max = ft.total_ms;
                sec_ingest = ft.ingest_ms;
                sec_budget = budget_ms;
            }
            const uint64_t now = monotonic_ns();
            if (now >= next_line) {
                std::printf(
                    "frames: t %6.1f s  %4llu frames  max %7.1f ms (ingest %7.1f, budget %7.1f)  mem %8.1f "
                    "MiB  events %llu  tracks %zu (retired %llu, slots free %zu)\n",
                    double(now - tw) / 1e9, static_cast<unsigned long long>(sec_frames), sec_max, sec_ingest,
                    sec_budget, double(m.memory_usage()) / 1048576.0, static_cast<unsigned long long>(m.total_events()),
                    m.tracks().size(), static_cast<unsigned long long>(m.tracks_retired()), m.retired_slots());
                std::fflush(stdout);
                next_line = now + 1'000'000'000ull;
                sec_max = sec_ingest = sec_budget = 0;
                sec_frames = 0;
            }
        }
        const Pct p = percentiles(all);
        size_t over50 = 0, over100 = 0, over250 = 0;
        for (double x : all) {
            over50 += x > 50;
            over100 += x > 100;
            over250 += x > 250;
        }
        const auto& bs = m.budget_stats();
        std::printf(
            "frames: %zu frames, p50 %.1f ms, p95 %.1f ms, max %.1f ms; > 50 ms: %zu, > 100 ms: %zu, > 250 ms: "
            "%zu; budget enforcement: %llu calls, max %.1f ms, total %.1f ms\n",
            all.size(), p.p50, p.p95, p.max, over50, over100, over250, static_cast<unsigned long long>(bs.calls),
            bs.max_ms, bs.total_ms);
        for (auto& l : m.take_log())
            if (l.find("memory budget") != std::string::npos) std::printf("log: %s\n", l.c_str());
        std::fflush(stdout);
    }
    if (!live && o.memory_budget_bytes != 0) {
        // The model enforces its budget only while live: show what a live viewer with this budget would hold (down
        // to 90 %, as while live; nothing is kept back from the end, the data may be shorter than a second).
        const size_t before = m.memory_usage();
        m.evict_to(static_cast<size_t>(o.memory_budget_bytes / 10 * 9));
        std::printf("screenshot: memory budget applied: %.1f -> %.1f MiB\n", double(before) / 1048576.0,
                    double(m.memory_usage()) / 1048576.0);
    }
    if (!live) {
        tl.set_auto_fit(false);
        tl.reset_origin();  // (the same times in every run of the same data)
    }
    tl.settings.all_flows_in_view = o.flows;
    tl.settings.flow_labels = o.flow_labels;
    // (The pulse follows the wall clock. Off, a new selection still pulses for kSelPulseNs: the capture loop waits.)
    if (o.settle) {
        tl.settings.animate_highlights = false;
        app.show_frame_rate(false);
    }
    if (o.all_tracks) tl.settings.hide_idle_tracks = false;
    if (!o.hide.empty()) {
        size_t n = 0;
        for (const Timeline::FilterEntry& e : tl.filter_entries())
            for (const std::string& h : o.hide)
                if (e.name.find(h) != std::string::npos) {
                    tl.set_name_hidden(e.fiber, e.name, true);
                    ++n;
                    break;
                }
        std::printf("screenshot: hid %zu thread names / fiber groups\n", n);
    }
    for (const std::string& c : o.pin_counters) tl.set_counter_pinned(c, true);
    for (const std::string& c : o.hide_counters) tl.set_counter_hidden(c, true);
    for (const std::string& t : o.pin_threads) tl.set_thread_name_pinned(t, true);
    for (const std::string& f : o.pin_fibers) tl.set_fibers_pinned(f, true);
    for (const std::string& n : o.collapse_groups)
        for (uint32_t si = 0; si < m.streams().size(); ++si) tl.set_thread_group_open(si, n, false);
    // Settle the layout.
    for (int i = 0; i < 2; ++i) render_frame(window, app, nullptr, nullptr, o.width, o.height);
    const int64_t first = m.timeline_first(), last = m.timeline_last();
    if (o.view_a >= 0 && last > first) {
        const double span = double(last - first);
        tl.zoom_to(first + int64_t(span * o.view_a), first + int64_t(span * o.view_b), false);
    } else if (!tl.follow_live) {
        tl.fit_all(false);
    }
    ImVec2 mouse(-1000, -1000);
    bool have_mouse = false;
    ZoneRef focus;
    if (o.have_focus) {
        FindJob fj;
        fj.start(m, o.focus.empty() ? std::string("e") : o.focus, false, false);
        while (!fj.advance(m, 1000.0)) {
        }
        // Prefer a zone with arguments near the middle of the trace.
        const auto& hits = fj.hits();
        size_t best = hits.size();
        for (size_t k = hits.size() / 2, n = 0; n < hits.size(); ++n, k = (k + 1) % hits.size()) {
            const Zone* z = m.resolve(hits[k].ref);
            if (z && z->payload && !m.payload(m.track(hits[k].ref.track).stream, z->payload).args.empty()) {
                best = k;
                break;
            }
        }
        if (best == hits.size() && !hits.empty()) best = hits.size() / 2;
        if (best < hits.size()) {
            focus = hits[best].ref;
            const FindHit& h = hits[best];
            const int64_t d = std::max<int64_t>(1000, h.end_tl - h.begin_tl);
            tl.zoom_to(h.begin_tl - d * 3 / 2, h.end_tl + d * 3 / 2, false);
            tl.select(focus, false);
            app.show_tab(App::Tab::Selection);
            // Scroll its track into view, then find where it is drawn.
            tl.select(focus, true);
            tl.zoom_to(h.begin_tl - d * 3 / 2, h.end_tl + d * 3 / 2, false);
            if (o.view_a >= 0 && last > first) {  // an explicit view wins (the selection stays)
                const double span = double(last - first);
                tl.zoom_to(first + int64_t(span * o.view_a), first + int64_t(span * o.view_b), false);
            }
        } else {
            std::fprintf(stderr, "screenshot: no zone matches --focus '%s'\n", o.focus.c_str());
        }
    }
    if (focus.valid() && o.related) {
        tl.set_related_mask(o.related);
        tl.update_related(0);  // adopts the selection and starts the highlighted directions
        while (tl.related_busy()) tl.update_related(1000);
        // Fit the view to the focused zone and everything related to it.
        int64_t a = kTimeMax, b = kTimeMin;
        auto extend = [&](const ZoneRef& r, int64_t end) {
            const Stream& st = m.stream(m.track(r.track).stream);
            a = std::min(a, st.to_timeline(r.begin));
            b = std::max(b, end == kTimeMax ? m.timeline_now() : st.to_timeline(end));
        };
        if (const Zone* fz = m.resolve(focus)) extend(focus, fz->end);
        static const char* const kName[] = {"preceding", "following", "connected"};
        for (int k = 0; k < 3; ++k) {
            if (!(o.related & (1u << k))) continue;
            const RelatedSearch& rs = tl.related(RelatedDirection(k)).cur;
            for (const RelatedZone& rz : rs.zones()) extend(rz.ref, rz.end);
            // Cost of the search: total, and the longest single step (what one viewer frame can spend beyond its
            // budget).
            RelatedSearch probe;
            probe.reset(m, focus, RelatedDirection(k));
            const uint64_t t_rel = monotonic_ns();
            uint64_t max_step = 0;
            while (!probe.done()) {
                const uint64_t t0 = monotonic_ns();
                probe.run(m, 1024);
                max_step = std::max(max_step, monotonic_ns() - t0);
            }
            std::printf("screenshot: %zu %s zones%s, %zu flow chains (search %.1f ms, longest step %.2f ms)\n",
                        rs.zones().size(), kName[k], rs.truncated() ? " (truncated)" : "", rs.flows().size(),
                        double(monotonic_ns() - t_rel) / 1e6, double(max_step) / 1e6);
        }
        const int64_t pad = a <= b ? std::max<int64_t>(1000, sat_sub(b, a) / 20) : 1000;
        if (a <= b) tl.zoom_to(sat_sub(a, pad), sat_add(b, pad), false);
    }
    if (focus.valid() && o.arrange) {
        tl.set_arrange_focus(o.arrange_only);
        tl.arrange_related();
        while (tl.related_busy()) tl.update_related(1000);
        std::printf("screenshot: arranged %zu tracks\n", tl.arranged_tracks().size());
    }
    if (o.problem != 0) {
        tl.settings.problems_errors_only = o.errors_only;
        int found = 0;
        for (int k = 0; k < std::abs(o.problem); ++k) found += app.goto_problem(o.problem > 0) ? 1 : 0;
        // Let the view arrive there (the capture loop below stops after a few frames).
        for (int k = 0; k < 2000 && tl.animating(); ++k) render_frame(window, app, nullptr, nullptr, o.width, o.height);
        const SeverityItem cp = tl.current_problem();
        std::printf("screenshot: went to %d of %d problems; now at a %s %s (track %u)\n", found, std::abs(o.problem),
                    cp.valid() ? severity_name(cp.severity) : "-", cp.valid() ? item_kind_name(cp.kind) : "-",
                    cp.valid() ? cp.track : 0u);
    }
    if (!o.tab.empty()) {
        const std::string t = to_lower_ascii(o.tab);
        if (t == "statistics" || t == "stats") app.show_tab(App::Tab::Statistics);
        else if (t == "messages") app.show_tab(App::Tab::Messages);
        else if (t == "find") app.show_tab(App::Tab::Find);
        else if (t == "log") app.show_tab(App::Tab::Log);
        else app.show_tab(App::Tab::Selection);
    }
    if (o.message_window) app.show_message_window(true);
    if (o.scroll_px >= 0) tl.scroll_tracks_to(o.scroll_px);
    // (Shows the Find tab; the loop below waits for the search.)
    if (!o.find.empty() || o.find_severity > 0) app.find(o.find, static_cast<svkt::proto::Severity>(o.find_severity));
    if (o.label_width > 0) tl.set_label_width(o.label_width);
    gl::Offscreen target;
    if (!target.create(o.width, o.height)) {
        std::fprintf(stderr, "screenshot: cannot create an offscreen framebuffer\n");
        return 1;
    }
    // --mouse: the mouse rests at the given pixel, for longer than the tooltip delay (ImGui measures it in real time).
    // --settle: longer than the selection pulse and the reveal flash (1.6 / 1.5 s) and the throttled rebuilds
    // (overview strip, fiber packing, track classification: at most every 0.25 to 1 s).
    if (o.have_mouse) {
        mouse = ImVec2(o.mouse_x, o.mouse_y);
        have_mouse = true;
    }
    const uint64_t t_rest = monotonic_ns();
    const uint64_t rest_ns = o.settle ? 2000000000ull : o.have_mouse ? 800000000ull : 0;
    auto resting = [&] { return monotonic_ns() - t_rest < rest_ns; };
    for (int i = 0; i < 40 || resting(); ++i) {
        if (!o.have_mouse && focus.valid() && tl.screen_pos_of(focus, mouse)) have_mouse = true;
        render_frame(window, app, have_mouse ? &mouse : nullptr, &target, o.width, o.height);
        // Keep rendering while background jobs (statistics, messages) are still running, up to a bound.
        if (i >= 8 && !resting() && !app.stats_job().running() && !app.find_job().running() &&
            !app.name_stats_job().running() && !app.message_index().building() && !tl.animating() && !tl.related_busy())
            break;
    }
    std::vector<uint8_t> px;
    if (!target.read_rgba(px)) {
        std::fprintf(stderr, "screenshot: glReadPixels failed\n");
        return 1;
    }
    // Drop alpha (the UI is opaque).
    std::vector<uint8_t> rgb(size_t(o.width) * size_t(o.height) * 3);
    for (size_t i = 0, n = size_t(o.width) * size_t(o.height); i < n; ++i) std::memcpy(&rgb[i * 3], &px[i * 4], 3);
    std::string err;
    if (!write_png(o.screenshot, o.width, o.height, 3, rgb.data(), true, &err)) {
        std::fprintf(stderr, "screenshot: %s\n", err.c_str());
        return 1;
    }
    std::printf("screenshot: wrote %s (%dx%d, %zu streams, %llu zones)\n", o.screenshot.c_str(), o.width, o.height,
                m.streams().size(), static_cast<unsigned long long>(m.total_zones()));
    return 0;
}

#ifdef _WIN32
// The viewer is a console program, so that a shell waits for it and shows its output (--help, --selftest,
// --screenshot). Started from Explorer, Windows gives a console program a console window of its own: the
// manifest (svkt_viewer.manifest, console allocation policy "detached") prevents that on Windows 11 24H2 and
// later, and on older versions the interactive viewer closes that window here. A console the viewer shares with
// another process (the terminal's shell) stays.
void release_own_console() {
    DWORD pids[2];
    if (GetConsoleWindow() == nullptr || GetConsoleProcessList(pids, 2) != 1) return;
    // The standard streams go to NUL first: FreeConsole closes their handles, and Windows hands the same values to
    // the next files and sockets opened, so a later write to stderr (a GLFW error) would land in one of those.
    if (!std::freopen("NUL", "r", stdin) || !std::freopen("NUL", "w", stdout) || !std::freopen("NUL", "w", stderr))
        return;
    FreeConsole();
}
#endif

// An error that ends the viewer before its window shows. Started without a console (from Explorer) nothing would
// show it, so an interactive run on Windows also puts it in a message box.
void startup_error(const char* text, bool automated) {
    std::fprintf(stderr, "%s\n", text);
#ifdef _WIN32
    if (!automated && GetConsoleWindow() == nullptr) MessageBoxA(nullptr, text, "SVKT viewer", MB_OK | MB_ICONERROR);
#else
    (void)automated;
#endif
}

}  // namespace

int main(int argc, char** argv) {
    // UTF-8 arguments (Windows: re-read from the wide command line; paths go to open_file_utf8).
    std::vector<std::string> args = svkt::reader::utf8_args(argc, argv);
    std::vector<char*> argp;
    for (std::string& a : args) argp.push_back(a.data());
    argp.push_back(nullptr);
    argv = argp.data();
    Options o;
    if (!parse_args(argc, argv, o)) return 2;
    const bool automated = o.selftest || !o.screenshot.empty();
    if (automated) {
        // Never open sockets bound to all interfaces in automated runs (and keep them deterministic).
        o.discovery = false;
        o.multicast = false;
    }
#ifdef _WIN32
    if (!automated) release_own_console();
#endif
    glfwSetErrorCallback(glfw_error);
    if (!glfwInit()) {
        startup_error("cannot initialise GLFW (no display?)", automated);
        if (o.selftest) std::printf("selftest: FAIL: no display\n");
        return 1;
    }
    const bool visible = !automated || o.show;
    const int win_w = o.screenshot.empty() ? 1600 : o.width;
    const int win_h = o.screenshot.empty() ? (automated ? 900 : 950) : o.height;
    const char* glsl = "#version 330 core";
    glfwWindowHint(GLFW_VISIBLE, visible ? GLFW_TRUE : GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
#endif
    if (!automated) glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_TRUE);
    GLFWwindow* window = glfwCreateWindow(win_w, win_h, "SVKT viewer", nullptr, nullptr);
    if (!window) {
        // Fall back to whatever context the driver offers.
        glfwDefaultWindowHints();
        glfwWindowHint(GLFW_VISIBLE, visible ? GLFW_TRUE : GLFW_FALSE);
        glsl = "#version 130";
        window = glfwCreateWindow(win_w, win_h, "SVKT viewer", nullptr, nullptr);
    }
    if (!window) {
        startup_error("cannot create an OpenGL 3 window: the viewer needs OpenGL 3.0 or later (graphics driver)",
                      automated);
        if (o.selftest) std::printf("selftest: FAIL: no OpenGL context\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(automated ? 0 : 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // no imgui.ini in the working directory
    float scale = o.scale;
    if (!(scale > 0)) {
        float sx = 1, sy = 1;
        glfwGetWindowContentScale(window, &sx, &sy);
        scale = automated ? 1.0f : std::max(sx, sy);
    }
    setup_fonts_and_style(scale);
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init(glsl);
    if (!gl::load_extra() && !o.screenshot.empty()) std::fprintf(stderr, "warning: framebuffer objects unavailable\n");

    int rc = 0;
    {
        AppOptions ao;
        ao.discovery = o.discovery;
        ao.multicast = o.multicast;
        ao.ingest_budget_ms = o.ingest_budget_ms;
        ao.memory_budget_bytes = o.memory_budget_bytes;
        ao.command_line_auth = o.auth;
        ao.auth_prompt = !automated || o.auth_prompt;
        App app(ao);
        g_app = &app;
        TimelineSettings& ts = app.timeline().settings;
        // Saved settings (interactive runs only: screenshots and the self test start from the defaults), then the
        // command line's for this run.
        std::unique_ptr<PrefsFile> prefs;
        if (!automated && o.settings_file) {
            prefs = std::make_unique<PrefsFile>(default_prefs_path());
            if (prefs->path().empty()) {
                app.log("settings: no configuration directory (APPDATA / HOME unset); not saved");
                prefs.reset();
            } else if (!prefs->load(ts)) {
                app.log("settings: cannot read " + FileDialog::to_utf8(prefs->path()) +
                        " (or longer than 1 MiB); using the defaults, changes are not saved");
            } else {
                app.log("settings: " + FileDialog::to_utf8(prefs->path()));
            }
        }
        if (o.have_max_depth) ts.max_depth_shown = o.max_depth;
        if (o.have_time_axis) ts.time_axis = o.time_axis;
        // (The App applied these already, the memory budget to the byte; the settings get the same values back.)
        if (o.have_ingest_budget) ts.ingest_budget_ms = float(o.ingest_budget_ms);
        if (o.have_memory_budget) ts.memory_budget_mib = float(double(o.memory_budget_bytes) / 1048576.0);
        if (prefs) prefs->start(ts);
        glfwSetDropCallback(window, drop_callback);
        glfwSetWindowContentScaleCallback(window, scale_callback);
        for (const auto& f : o.open) app.open_file(f);
        for (const auto& h : o.remote_hosts) app.add_remote_host(h);
        for (const auto& c : o.connect) app.connect(c, /*command_line=*/true);
        if (o.synth) {
            SynthOptions so;
            so.zones = o.synth;
            so.streams = o.streams;
            so.threads = o.threads;
            so.fibers = o.fibers;
            so.pool_names = true;  // (a thread group in the demo trace)
            app.add_synthetic(so);
        }
        if (o.demo) {
            SynthOptions so;
            so.realtime = true;
            so.streams = o.streams;
            so.threads = std::min<uint32_t>(o.threads, 4);
            so.fibers = o.fibers;
            so.gap_scale = 250;  // a few 10k zones/s: lively but sustainable for an endless demo
            app.add_synthetic(so);
        }
        if (o.selftest) {
            rc = run_selftest(window, app, o);
        } else if (!o.screenshot.empty()) {
            rc = run_screenshot(window, app, o);
        } else {
            while (!glfwWindowShouldClose(window) && !app.quit_requested()) {
                // Idle: wait for input; an animated highlight in view wakes it ~30 times a second.
                if (!app.needs_redraw()) glfwWaitEventsTimeout(app.timeline().highlight_animating() ? 1.0 / 30 : 0.25);
                if (g_rescale) {
                    g_rescale = false;
                    float sx = 1, sy = 1;
                    glfwGetWindowContentScale(window, &sx, &sy);
                    if (!(o.scale > 0)) {
                        setup_fonts_and_style(std::max(sx, sy));
                        ImGui_ImplOpenGL3_DestroyFontsTexture();
                        ImGui_ImplOpenGL3_CreateFontsTexture();
                    }
                }
                if (glfwGetWindowAttrib(window, GLFW_ICONIFIED)) {
                    // Minimised: no UI, but keep ingesting live data at a modest pace.
                    app.background_tick();
                    glfwWaitEventsTimeout(0.02);
                    continue;
                }
                render_frame(window, app, nullptr, nullptr);
                if (prefs) {
                    prefs->update(ts, monotonic_ns());
                    if (std::string err = prefs->take_error(); !err.empty()) app.log("settings: " + err);
                }
            }
            if (prefs) {
                prefs->flush();
                if (std::string err = prefs->take_error(); !err.empty())
                    std::fprintf(stderr, "settings: %s\n", err.c_str());
            }
        }
        g_app = nullptr;
    }
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();
    return rc;
}
