// Headless UI tests: the complete App (timeline, panels, jobs) runs inside a Dear ImGui context without any
// renderer, driven like the real main loop, with injected mouse input.
#include "svkt_gtest.hpp"

#include "app.hpp"
#include "format.hpp"
#include "prefs.hpp"

#include "../../tests/reader/builder.hpp"        // wire message builder (header-only)
#include "../../tests/reader/key_files.hpp"      // OpenSSH key files, EnvOverride
#include "../../tests/reader/mock_producer.hpp"  // a producer that can require authentication

#include <imgui.h>
#include <imgui_internal.h>  // (the open popup's window)
#include <svkt/reader/export.hpp>
#include <svkt/reader/platform.hpp>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <string>
#include <thread>

using namespace svkt::viewer;
using namespace svkt::reader;

namespace {

struct Headless {
    Headless() {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(1600, 900);
        io.DeltaTime = 1.0f / 60.0f;
        setup_fonts_and_style(1.0f);
        unsigned char* px = nullptr;
        int w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&px, &w, &h);  // builds the atlas (no renderer needed)
    }
    ~Headless() { ImGui::DestroyContext(); }
    Headless(const Headless&) = delete;
    Headless& operator=(const Headless&) = delete;
};

// One frame of the main loop, with the layout left to its own rebuild rate (see frame()).
void frame_throttled(App& app, const ImVec2* mouse = nullptr, int click = -1, bool release = false) {
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    if (mouse) io.AddMousePosEvent(mouse->x, mouse->y);
    if (click >= 0) io.AddMouseButtonEvent(click, !release);
    ImGui::NewFrame();
    app.frame();
    ImGui::Render();
}

// One frame of the main loop that lays out the rows from the current view, settings and data, as every frame on a
// fast machine does. The viewer rebuilds a layout that cost over 1 ms at most every 100 ms (Timeline::build_layout;
// a view change alone does not force it) and takes new data of known fibers into the packed rows at most twice per
// second (pack_fibers), so on a loaded machine, or when an ingest slice ends between a fiber's track record and its
// zones, a test's next few frames could still show older rows than it checks. frame_throttled() keeps those rates,
// for tests of what the Timeline lays out at once by itself.
void frame(App& app, const ImVec2* mouse = nullptr, int click = -1, bool release = false) {
    app.timeline().invalidate_layout();
    frame_throttled(app, mouse, click, release);
}

void load(App& app) {
    for (int i = 0; i < 20000; ++i) {
        frame(app);
        bool done = !app.last_ingest().pending;
        for (const auto& si : app.model().sources())
            if (!si.done) done = false;
        if (done) return;
    }
    SVKT_THROW_ON_FAILURE(ADD_FAILURE() << "loading did not finish");
}

}  // namespace

// headless UI: remote hosts are kept in the settings and shown in the Sources panel
TEST(ViewerUi, HeadlessUIRemoteHostsAreKeptInTheSettingsAndShownInTheSourcesPanel) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    ao.remote_listing = false;  // no ssh is run: the hosts are shown without their producers
    App app(ao);
    std::vector<std::string>& hosts = app.timeline().settings.remote_hosts;
    // The address field: an ssh:// address without a producer port adds the host and connects to nothing.
    EXPECT_TRUE(app.connect_or_add("ssh://op@line3"));
    EXPECT_TRUE(app.connect_or_add(" ssh://op@line3 "));  // the same host again: once in the list
    EXPECT_TRUE(app.add_remote_host("ssh://cell-7"));
    EXPECT_EQ(hosts, (std::vector<std::string>{"ssh://op@line3", "ssh://cell-7"}));
    EXPECT_TRUE(app.model().sources().empty());
    for (int i = 0; i < 3; ++i) frame(app);
    // Nothing that ssh could take for an option.
    EXPECT_FALSE(app.add_remote_host("ssh://-oProxyCommand=x"));
    EXPECT_FALSE(app.add_remote_host("line3"));
    EXPECT_FALSE(app.connect_or_add("ssh://bad host:47474"));
    EXPECT_TRUE(app.add_remote_host("ssh://line9:47474"));  // (a producer's port is dropped: the entry is the machine)
    EXPECT_EQ(hosts.back(), "ssh://line9");
    // A hand-edited settings file may hold anything: an entry with a port becomes its host (once), what does not
    // parse is shown, drawn and never run.
    hosts.push_back("ssh://-oProxyCommand=x");
    hosts.push_back("not a host");
    hosts.push_back("ssh://line9:47475");
    hosts.push_back("ssh://line12:47474");
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_EQ(hosts, (std::vector<std::string>{"ssh://op@line3", "ssh://cell-7", "ssh://line9",
                                               "ssh://-oProxyCommand=x", "not a host", "ssh://line12"}));
    app.remove_remote_host("ssh://op@line3");
    app.remove_remote_host("not a host");
    EXPECT_EQ(hosts,
              (std::vector<std::string>{"ssh://cell-7", "ssh://line9", "ssh://-oProxyCommand=x", "ssh://line12"}));
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_TRUE(app.model().sources().empty());
}

// headless UI: load, sweep, hover, select, panels
TEST(ViewerUi, HeadlessUILoadSweepHoverSelectPanels) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    SynthOptions so;
    so.zones = 200000;
    so.streams = 3;
    so.threads = 5;
    so.fibers = 5;
    app.add_synthetic(so);
    load(app);
    TraceModel& m = app.model();
    ASSERT_EQ(m.streams().size(), 3);
    EXPECT_GT(m.total_zones(), 200000);
    Timeline& tl = app.timeline();
    EXPECT_LT(tl.view_begin(), tl.view_end());
    // Auto-fit shows everything.
    EXPECT_LE(tl.view_begin(), m.timeline_first());
    EXPECT_GE(tl.view_end(), m.timeline_last());
    frame(app);
    EXPECT_GT(tl.stats().rows_drawn, 5);
    EXPECT_GT(tl.stats().items, 50);

    // Sweep zoom levels; hover the middle of the timeline area.
    tl.set_auto_fit(false);
    const int64_t f = m.timeline_first(), l = m.timeline_last();
    uint64_t zone_hovers = 0;
    for (int i = 0; i < 120; ++i) {
        const double w = double(l - f) * std::pow(1e-5, double(i % 40) / 39.0);
        const double c = double(f) + double(l - f) * (0.1 + 0.8 * double(i) / 119.0);
        tl.set_view(int64_t(c - w / 2), w / tl.area_width());
        const ImVec2 mouse(900, 140 + float((i * 13) % 300));
        frame(app, &mouse);
        if (tl.hover().kind == Hover::Kind::Zone) ++zone_hovers;
        EXPECT_LT(tl.stats().ms, 1000.0);
    }
    EXPECT_GT(zone_hovers, 0);

    // Zoom keeps the time under the cursor fixed.
    {
        const float x = 400;
        const int64_t before = tl.view_begin() + int64_t(double(x) * tl.ns_per_px());
        tl.zoom_at(0.5, x);
        const int64_t after = tl.view_begin() + int64_t(double(x) * tl.ns_per_px());
        EXPECT_LE(std::llabs(after - before), int64_t(tl.ns_per_px()) + 1);
    }
    // Wheel zoom animates, keeps the time under the cursor fixed throughout, and compounds notches that arrive
    // during the animation.
    {
        const float x = 300;
        const double npp0 = tl.ns_per_px();
        const int64_t anchor = tl.view_begin() + int64_t(double(x) * npp0);
        tl.wheel_zoom(1.0f, x);
        EXPECT_TRUE(tl.animating());
        frame(app);
        tl.wheel_zoom(1.0f, x);
        int frames = 0;
        for (; tl.animating() && frames < 300; ++frames) {
            frame(app);
            EXPECT_LE(std::llabs(tl.view_begin() + int64_t(double(x) * tl.ns_per_px()) - anchor), int64_t(npp0) + 2);
        }
        EXPECT_FALSE(tl.animating());
        EXPECT_LT(frames, 60);
        EXPECT_NEAR(tl.ns_per_px(), npp0 * 0.85 * 0.85, npp0 * 0.85 * 0.85 * 1e-3);  // (edges are whole ns)
    }

    // Click on a hovered zone selects it (mouse down + up without movement).
    bool selected = false;
    for (int i = 0; i < 200 && !selected; ++i) {
        const double w = double(l - f) * 1e-4;
        const double c = double(f) + double(l - f) * (0.05 + 0.9 * double(i) / 199.0);
        tl.set_view(int64_t(c - w / 2), w / tl.area_width());
        const ImVec2 mouse(800, 150 + float((i * 7) % 250));
        frame(app, &mouse);
        if (tl.hover().kind != Hover::Kind::Zone) continue;
        const ZoneRef want = tl.hover().ref;
        frame(app, &mouse, 0, false);
        frame(app, &mouse, 0, true);
        frame(app, &mouse);
        EXPECT_EQ(tl.selected(), want);
        selected = tl.selected().valid();
    }
    EXPECT_TRUE(selected);
    // Flows of the selection are drawn without crashing; "all flows in view" too.
    tl.settings.all_flows_in_view = true;
    tl.fit_all(false);
    frame(app);
    tl.set_view(f + (l - f) / 2, 2000.0);
    frame(app);
    EXPECT_GT(tl.stats().flows, 0);

    // Panels: statistics over the visible range, find, messages.
    tl.fit_all(false);
    app.show_tab(App::Tab::Statistics);
    for (int i = 0; i < 400 && !app.stats_job().has_results(); ++i) frame(app);
    EXPECT_TRUE(app.stats_job().has_results());
    EXPECT_FALSE(app.stats_job().results().empty());
    app.find("decode");
    for (int i = 0; i < 400 && app.find_job().running(); ++i) frame(app);
    EXPECT_GT(app.find_job().total_matches(), 0);
    // Whole-trace statistics of a name (the Find / Selection name tooltips): computed on request, then served.
    EXPECT_EQ(app.whole_trace_stats("decode"), nullptr);
    for (int i = 0; i < 400 && app.whole_trace_stats("decode") == nullptr; ++i) frame(app);
    {
        const StatsRow* r = app.whole_trace_stats("decode");
        ASSERT_NE(r, nullptr);
        uint64_t expect = 0;
        for (const auto& s : app.model().range_statistics(kTimeMin, kTimeMax))
            if (s.name == "decode") expect = s.count;
        EXPECT_EQ(r->count, expect);
        EXPECT_EQ(r->hist.count(), expect);
        EXPECT_EQ(app.whole_trace_stats("no such name"), nullptr);
        EXPECT_FALSE(app.name_stats_job().running());
        // "Find all with this name" / a Statistics row: as many zones as the row counts.
        app.find_name("decode");
        for (int i = 0; i < 400 && app.find_job().running(); ++i) frame(app);
        EXPECT_TRUE(app.find_job().by_name());
        EXPECT_EQ(app.find_job().total_matches(), expect);
    }
    app.show_tab(App::Tab::Messages);
    for (int i = 0; i < 100; ++i) frame(app);
    EXPECT_GT(app.message_index().rows().size(), 0);
    app.show_tab(App::Tab::Selection);
    frame(app);

    // Range selection by right-drag.
    {
        tl.fit_all(false);
        frame(app);
        const ImVec2 a(700, 300), b(1100, 300);
        frame(app, &a, 1, false);
        for (int i = 1; i <= 5; ++i) {
            const ImVec2 p(a.x + (b.x - a.x) * float(i) / 5.0f, a.y);
            frame(app, &p);
        }
        frame(app, &b, 1, true);
        frame(app, &b);
        EXPECT_TRUE(tl.has_range());
        EXPECT_GT(tl.range_end(), tl.range_begin());
    }

    // Per-process offset is applied at render time only.
    const int64_t before = m.stream(0).to_timeline(m.stream(0).first_ns());
    m.set_user_offset(0, 5000000);
    frame(app);
    EXPECT_EQ(m.stream(0).to_timeline(m.stream(0).first_ns()), before + 5000000);
    m.set_user_offset(0, 0);

    // Collapse a process group and hide one: layout still renders.
    tl.set_stream_visible(1, false);
    frame(app);
    tl.set_stream_visible(1, true);
    tl.move_stream(2, -2);
    EXPECT_EQ(tl.stream_order().front(), 2);
    frame(app);
}

// headless UI: open a saved session file and a realtime demo source
TEST(ViewerUi, HeadlessUIOpenASavedSessionFileAndARealtimeDemoSource) {
    Headless h;
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("svkt_viewer_test_" + std::to_string(current_pid()));
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "session.svkt").string();
    {
        // Build a session with the generator, save it with the reader's save_svkt.
        TraceModel m;
        const SourceId src = m.add_manual_source("x");
        SynthOptions so;
        so.zones = 30000;
        SynthGenerator gen(so, [&](uint32_t sid, std::vector<uint8_t>&& b) { m.feed(src, sid, b.data(), b.size()); });
        while (gen.step(10000)) {
        }
        gen.finish();
        m.end_manual_source(src);
        m.ingest_all();
        std::string err;
        ASSERT_TRUE(save_svkt(m, path, &err));
    }
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    EXPECT_TRUE(app.open_file(path));
    EXPECT_FALSE(app.open_file((dir / "does_not_exist.svkt").string()));
    load(app);
    EXPECT_EQ(app.model().streams().size(), 3);
    EXPECT_GT(app.model().total_zones(), 30000);
    frame(app);
    EXPECT_GT(app.timeline().stats().items, 0);

    // Realtime demo source with follow-live.
    SynthOptions rt;
    rt.realtime = true;
    rt.streams = 1;
    rt.threads = 2;
    rt.gap_scale = 4;
    app.add_synthetic(rt);
    EXPECT_TRUE(app.timeline().follow_live);
    for (int i = 0; i < 30; ++i) frame(app);
    EXPECT_EQ(app.model().streams().size(), 4);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

namespace {

std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

// headless UI: no save over a file that is still loading
TEST(ViewerUi, HeadlessUINoSaveOverAFileThatIsStillLoading) {
    Headless h;
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("svkt_viewer_save_" + std::to_string(current_pid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const std::string path = (dir / "session.svkt").string();
    {
        TraceModel m;
        const SourceId src = m.add_manual_source("x");
        SynthOptions so;
        so.zones = 30000;
        SynthGenerator gen(so, [&](uint32_t sid, std::vector<uint8_t>&& b) { m.feed(src, sid, b.data(), b.size()); });
        while (gen.step(10000)) {
        }
        gen.finish();
        m.end_manual_source(src);
        m.ingest_all();
        std::string err;
        ASSERT_TRUE(save_svkt(m, path, &err));
    }
    const std::string original = read_file(path);
    ASSERT_FALSE(original.empty());
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.set_ingest_paused(true);  // (the file stays open, not read to its end)
    ASSERT_TRUE(app.open_file(path));
    frame(app);
    ASSERT_FALSE(app.model().sources()[0].done);
    // Refused, also under another spelling of the same file, and as a Chrome JSON export.
    std::string why;
    EXPECT_FALSE(app.request_save(path, false, &why));
    EXPECT_NE(why.find("still being loaded"), std::string::npos);
    EXPECT_FALSE(app.request_save((dir / "." / "session.svkt").string(), false));
    EXPECT_FALSE(app.request_save(path, true));
    for (int i = 0; i < 4; ++i) frame(app);
    EXPECT_EQ(read_file(path), original);
    // Saved to another file while this one is still loading: the rest is read first, nothing is cut off.
    ASSERT_FALSE(app.model().sources()[0].done);
    const std::string early = (dir / "early.svkt").string();
    EXPECT_TRUE(app.request_save(early, false));
    for (int i = 0; i < 4; ++i) frame(app);
    EXPECT_TRUE(app.model().sources()[0].done);
    {
        TraceModel full, saved;
        ASSERT_TRUE(full.load_file(path));
        ASSERT_TRUE(saved.load_file(early));
        EXPECT_GT(full.total_zones(), 30000);
        EXPECT_EQ(saved.total_zones(), full.total_zones());
    }
    // Loaded completely: nothing lost.
    app.set_ingest_paused(false);
    load(app);
    EXPECT_TRUE(app.model().sources()[0].error.empty());
    EXPECT_GT(app.model().total_zones(), 30000);
    // Another file, or the same one once loaded: saved.
    const std::string other = (dir / "other.svkt").string();
    EXPECT_TRUE(app.request_save(other, false));
    for (int i = 0; i < 4; ++i) frame(app);
    EXPECT_GT(fs::file_size(other, ec), 0);
    EXPECT_TRUE(app.request_save(path, false));
    for (int i = 0; i < 4; ++i) frame(app);
    fs::remove_all(dir, ec);
}

// headless UI: the save dialog asks before it replaces a file
TEST(ViewerUi, HeadlessUITheSaveDialogAsksBeforeItReplacesAFile) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("svkt_viewer_dialog_" + std::to_string(current_pid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::ofstream(dir / "existing.svkt", std::ios::binary) << "x";
    FileDialog d;
    // An existing file (as a click on it fills in): the first press asks, the second replaces.
    d.open(FileDialog::Mode::Save, "Save session", ".svkt", FileDialog::to_utf8(dir / "existing.svkt"));
    EXPECT_FALSE(d.submit());
    EXPECT_TRUE(d.replace_asked());
    EXPECT_TRUE(d.paths().empty());
    EXPECT_TRUE(d.submit());
    ASSERT_EQ(d.paths().size(), 1);
    EXPECT_TRUE(fs::equivalent(FileDialog::from_utf8(d.paths()[0]), dir / "existing.svkt"));
    EXPECT_FALSE(d.replace_asked());
    // A new name (the extension added): at once.
    d.open(FileDialog::Mode::Save, "Save session", ".svkt", FileDialog::to_utf8(dir / "new"));
    EXPECT_TRUE(d.submit());
    ASSERT_EQ(d.paths().size(), 1);
    EXPECT_EQ(FileDialog::from_utf8(d.paths()[0]).filename(), "new.svkt");
    // Asked again after reopening; a rejected result shows the dialog again.
    d.open(FileDialog::Mode::Save, "Save session", ".svkt", FileDialog::to_utf8(dir / "existing.svkt"));
    EXPECT_FALSE(d.submit());
    d.reject("busy");
    EXPECT_TRUE(d.is_open());
    EXPECT_FALSE(d.replace_asked());
    EXPECT_FALSE(d.submit());  // (asks again)
    fs::remove_all(dir, ec);
}

// file dialog: names that are not valid UTF-16 and names cut in the name field do not throw
TEST(ViewerUi, FileDialogNamesThatAreNotValidUTF16AndNamesCutInTheNameFieldDoNotThrow) {
    // A selected name longer than the field is cut at a code point (NTFS allows 255 UTF-16 units: 3 bytes each).
    std::string cjk;
    for (int i = 0; i < 200; ++i) cjk += "\xE4\xB8\xAD";
    char buf[512];
    FileDialog::copy_utf8(buf, sizeof(buf), cjk);
    EXPECT_EQ(std::string(buf), cjk.substr(0, 510));
    char tiny[3];
    FileDialog::copy_utf8(tiny, sizeof(tiny), cjk);
    EXPECT_EQ(tiny[0], 0);
    FileDialog::copy_utf8(buf, sizeof(buf), "a.svkt");
    EXPECT_EQ(std::string(buf), "a.svkt");
    EXPECT_NO_THROW((void)FileDialog::from_utf8("ab\xE4\xB8"));  // half a character (MSVC threw std::system_error)
#ifdef _WIN32
    namespace fs = std::filesystem;
    // An unpaired surrogate in a file or directory name (Win32 accepts it): the listing shows U+FFFD in its place.
    const fs::path dir = fs::temp_directory_path() / ("svkt_viewer_badname_" + std::to_string(current_pid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::wstring file = L"x";
    file += wchar_t(0xDC00);
    file += L".svkt";
    std::ofstream(dir / fs::path(file), std::ios::binary) << "x";
    ASSERT_TRUE(fs::exists(dir / fs::path(file), ec));
    std::string shown;
    EXPECT_NO_THROW(shown = FileDialog::to_utf8(fs::path(file)));
    EXPECT_EQ(shown, "x\xEF\xBF\xBD.svkt");
    FileDialog d;
    d.set_directory(dir);
    EXPECT_NO_THROW(d.open(FileDialog::Mode::Open, "Open", ".svkt"));
    ASSERT_EQ(d.entry_count(), 1);
    EXPECT_EQ(d.entry_name(0), shown);
    std::wstring sub = L"d";
    sub += wchar_t(0xD800);
    fs::create_directory(dir / fs::path(sub), ec);
    ASSERT_TRUE(fs::is_directory(dir / fs::path(sub), ec));
    d.set_directory(dir / fs::path(sub));
    EXPECT_NO_THROW(d.open(FileDialog::Mode::Save, "Save", ".svkt", cjk));
    EXPECT_EQ(d.entry_count(), 0);
    EXPECT_NO_THROW((void)d.submit());
    fs::remove_all(dir, ec);
#endif
}

namespace {
void key(App& app, ImGuiKey k, bool ctrl = false) {
    ImGuiIO& io = ImGui::GetIO();
    if (ctrl) io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(k, true);
    frame(app);
    io.AddKeyEvent(k, false);
    if (ctrl) io.AddKeyEvent(ImGuiMod_Ctrl, false);
    frame(app);
}
}  // namespace

// headless UI: shortcuts, dialogs, menus and context menus
TEST(ViewerUi, HeadlessUIShortcutsDialogsMenusAndContextMenus) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    SynthOptions so;
    so.zones = 40000;
    app.add_synthetic(so);
    load(app);
    Timeline& tl = app.timeline();
    TraceModel& m = app.model();

    // Keyboard: zoom in with W (held), fit with F, follow live with L, all flows with G.
    const double npp0 = tl.ns_per_px();
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_W, true);
    for (int i = 0; i < 10; ++i) frame(app);
    io.AddKeyEvent(ImGuiKey_W, false);
    frame(app);
    EXPECT_LT(tl.ns_per_px(), npp0);
    // With the mouse over the tracks, W zooms around it (as chrome://tracing does), not around the center.
    {
        const ImVec2 mouse(1450, 300);
        frame(app, &mouse);
        const float ax = tl.zoom_anchor_x();
        EXPECT_GT(ax, tl.area_width() * 0.6f);
        const double npp1 = tl.ns_per_px();
        const int64_t before = tl.view_begin() + int64_t(double(ax) * npp1);
        io.AddKeyEvent(ImGuiKey_W, true);
        for (int i = 0; i < 10; ++i) frame(app);
        io.AddKeyEvent(ImGuiKey_W, false);
        frame(app);
        EXPECT_LT(tl.ns_per_px(), npp1);
        const int64_t after = tl.view_begin() + int64_t(double(ax) * tl.ns_per_px());
        EXPECT_LE(std::llabs(after - before), int64_t(npp1) + 2);
        io.AddMousePosEvent(-std::numeric_limits<float>::max(), -std::numeric_limits<float>::max());
        frame(app);
    }
    key(app, ImGuiKey_F);
    for (int i = 0; i < 120 && tl.animating(); ++i) frame(app);
    EXPECT_LE(tl.view_begin(), m.timeline_first());
    const bool follow = tl.follow_live;
    key(app, ImGuiKey_L);
    EXPECT_NE(tl.follow_live, follow);
    key(app, ImGuiKey_L);
    const bool flows = tl.settings.all_flows_in_view;
    key(app, ImGuiKey_G);
    EXPECT_NE(tl.settings.all_flows_in_view, flows);

    // Ctrl+O opens the file dialog (listing the working directory); Escape closes it.
    key(app, ImGuiKey_O, true);
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_TRUE(app.dialog_open());
    key(app, ImGuiKey_Escape);
    frame(app);
    EXPECT_FALSE(app.dialog_open());
    // Ctrl+S opens the save dialog.
    key(app, ImGuiKey_S, true);
    frame(app);
    EXPECT_TRUE(app.dialog_open());
    key(app, ImGuiKey_Escape);
    frame(app);
    EXPECT_FALSE(app.dialog_open());

    // Settings / help windows render.
    app.show_settings(true);
    app.show_help(true);
    for (int i = 0; i < 3; ++i) frame(app);
    app.show_settings(false);
    app.show_help(false);
    frame(app);

    // Right-click on a zone opens its context menu; right-click on a process label opens the process menu.
    tl.set_auto_fit(false);
    bool opened = false;
    const int64_t f = m.timeline_first(), l = m.timeline_last();
    for (int i = 0; i < 100 && !opened; ++i) {
        const double w = double(l - f) * 1e-3;
        const double c = double(f) + double(l - f) * (0.1 + 0.8 * double(i) / 99.0);
        tl.set_view(int64_t(c - w / 2), w / tl.area_width());
        const ImVec2 mouse(900, 160 + float((i * 11) % 200));
        frame(app, &mouse);
        if (tl.hover().kind != Hover::Kind::Zone) continue;
        frame(app, &mouse, 1, false);
        frame(app, &mouse, 1, true);
        frame(app, &mouse);
        opened = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        key(app, ImGuiKey_Escape);
    }
    EXPECT_TRUE(opened);
    // Process label: left part of the first process header row.
    const ImVec2 label(500, 105);
    frame(app, &label);
    frame(app, &label, 1, false);
    frame(app, &label, 1, true);
    for (int i = 0; i < 3; ++i) frame(app, &label);
    EXPECT_TRUE(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    key(app, ImGuiKey_Escape);
    EXPECT_FALSE(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
    // Clicking the process label collapses the group; clicking again expands it.
    const uint32_t rows_before = tl.stats().rows_drawn;
    frame(app, &label, 0, false);
    frame(app, &label, 0, true);
    frame(app, &label);
    frame(app, &label);
    EXPECT_NE(tl.stats().rows_drawn, rows_before);
    frame(app, &label, 0, false);
    frame(app, &label, 0, true);
    frame(app, &label);
}

// ---------------------------------------------------------------------------------------------------------------
// Round 3 regressions
// ---------------------------------------------------------------------------------------------------------------
namespace {

namespace P = svkt::proto;
using svkt::test::Builder;
using svkt::test::Flows;

Builder r3_stream(uint64_t instance = 5) {
    Builder b;
    b.hello(instance, 1.0, "r3-ui-domain");
    b.clock(1000, 1000, 1700000000000001000ull);
    b.clock(1000000000000ull, 1000000000000ull, 1700000000000000000ull + 1000000000000ull);
    b.str(1, "work");
    b.loc(1, 1, 0, 0, 10, 0, 1);
    b.track(1, P::TrackKind::Thread, "main", 1);
    return b;
}

// first_slice > 0: the first that many bytes are ingested and drawn on their own first, as when an ingest slice
// (IngestBudget, time-limited) ends there.
void r3_feed(App& app, const Builder& b, size_t first_slice = 0) {
    TraceModel& m = app.model();
    const SourceId s = m.add_manual_source("r3");
    if (first_slice > 0 && first_slice < b.out.size()) {
        m.feed(s, 0, b.out.data(), first_slice);
        for (int i = 0; i < 3; ++i) frame_throttled(app);
    } else {
        first_slice = 0;
    }
    m.feed(s, 0, b.out.data() + first_slice, b.out.size() - first_slice);
    m.end_manual_source(s);
    load(app);
}

bool draw_data_finite() {
    const ImDrawData* dd = ImGui::GetDrawData();
    if (!dd) return true;
    for (int i = 0; i < dd->CmdListsCount; ++i)
        for (const ImDrawVert& v : dd->CmdLists[i]->VtxBuffer)
            if (!std::isfinite(v.pos.x) || !std::isfinite(v.pos.y)) return false;
    return true;
}

}  // namespace

// headless UI: the zone menu's Find all with this name lists the unnamed zones for an unnamed zone
TEST(ViewerUi, HeadlessUITheZoneMenusFindAllWithThisNameListsTheUnnamedZonesForAnUnnamedZone) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    Builder b = r3_stream();
    b.loc(2, 0, 0, 0, 20, 0, 1);  // a location without a name
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 2000, 3000);
    b.zone(1, 0, 2, 0, 4000, 5000);  // unnamed
    b.zone(1, 0, 1, 0, 6000, 7000);
    b.zone(1, 0, 2, 0, 8000, 9000);  // unnamed
    b.end_events();
    r3_feed(app, b);
    const Track* t = app.model().find_track(0, 1);
    ASSERT_NE(t, nullptr);
    const ZoneRef unnamed{t->index, 0, 4000};
    ASSERT_NE(app.model().resolve(unnamed), nullptr);
    ASSERT_TRUE(app.model().zone_name(*app.model().resolve(unnamed)).empty());
    app.timeline().open_zone_menu(unnamed);
    for (int i = 0; i < 2; ++i) frame(app);
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    ASSERT_EQ(g.OpenPopupStack.Size, 1);
    const ImGuiWindow* popup = g.OpenPopupStack[0].Window;
    ASSERT_NE(popup, nullptr);
    // Find the item by moving the mouse down the menu until it is hovered, then click it.
    const ImGuiID item = ImHashStr("Find all with this name", 0, popup->ID);
    ImVec2 mouse(popup->Pos.x + popup->Size.x * 0.5f, popup->Pos.y + 1);
    bool found = false;
    for (; mouse.y < popup->Pos.y + popup->Size.y && !found; mouse.y += 2) {
        frame(app, &mouse);
        found = g.HoveredId == item;
    }
    ASSERT_TRUE(found);
    mouse.y -= 2;
    frame(app, &mouse, 0, false);
    frame(app, &mouse, 0, true);
    for (int i = 0; i < 3; ++i) frame(app, &mouse);  // (the App takes the request at the next frame's start)
    EXPECT_EQ(g.OpenPopupStack.Size, 0);
    for (int i = 0; i < 400 && app.find_job().running(); ++i) frame(app, &mouse);
    EXPECT_TRUE(app.find_job().by_name());
    EXPECT_TRUE(app.find_job().query().empty());
    EXPECT_EQ(app.find_job().total_matches(), 2);
}

// headless UI: zoom animations end exactly on small targets at any time magnitude
TEST(ViewerUi, HeadlessUIZoomAnimationsEndExactlyOnSmallTargetsAtAnyTimeMagnitude) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    frame(app);
    Timeline& tl = app.timeline();
    for (int64_t base : {int64_t(1000000000), int64_t(-94692031513165950ll), int64_t(-794692031513166727ll),
                         int64_t(9000000000000000000ll)}) {
        for (int64_t span : {int64_t(20), int64_t(50), int64_t(5000), int64_t(100000), int64_t(10000000)}) {
            tl.set_view(base - 7000000000ll, 1e7);
            const int64_t t0 = base + 12345;
            tl.zoom_to(t0, t0 + span, true);
            int frames = 0;
            while (tl.animating() && frames < 2000) {
                frame(app);
                ++frames;
            }
            SCOPED_TRACE(::testing::Message() << "base = " << base);
            SCOPED_TRACE(::testing::Message() << "span = " << span);
            EXPECT_FALSE(tl.animating());  // the viewer can go idle again
            EXPECT_LT(frames, 300);        // converged on its own, not by the frame-count safety net
            EXPECT_EQ(tl.view_begin(), t0);
            EXPECT_LE(std::llabs(tl.view_end() - (t0 + span)), 1);
        }
    }
}

// headless UI: fit all shows a timeline that spans the whole int64 range
TEST(ViewerUi, HeadlessUIFitAllShowsATimelineThatSpansTheWholeInt64Range) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    Builder b = r3_stream();
    b.begin_events(1);
    for (uint64_t i = 0; i < 1000; ++i) b.zone(1, 0, 1, 0, 5000000000ull + i * 1000, 5000000000ull + i * 1000 + 500);
    b.zone(1, 0, 1, 0, 0, 10);               // corrupt outliers: tick 0 ...
    b.zone(1, 0, 1, 0, ~0ull - 100, ~0ull);  // ... and tick ~0
    b.end_events();
    r3_feed(app, b);
    frame(app);
    const TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    ASSERT_LE(m.timeline_first(), m.timeline_last());
    EXPECT_LE(tl.view_begin(), m.timeline_first());
    EXPECT_GE(tl.view_end(), m.timeline_last());
    EXPECT_GT(tl.stats().items, 0);
    tl.fit_all(true);
    for (int i = 0; i < 700 && tl.animating(); ++i) frame(app);
    EXPECT_FALSE(tl.animating());
    EXPECT_LE(tl.view_begin(), m.timeline_first());
    EXPECT_GE(tl.view_end(), m.timeline_last());
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: an open zone at depth 65535 does not add 65536 rows
TEST(ViewerUi, HeadlessUIAnOpenZoneAtDepth65535DoesNotAdd65536Rows) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    Builder b = r3_stream();
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 1000, 2000);
    b.open_zone(1, 0, 1, 0, 3000);
    b.open_zone(1, 65535, 1, 0, 4000);
    b.end_events();
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    Timeline& tl = app.timeline();
    const float lane_h = std::round(ImGui::GetFontSize() + 6);
    EXPECT_GT(tl.content_height(), lane_h);
    EXPECT_LE(tl.content_height(), lane_h * float(app.model().options().max_depth + 8));
    EXPECT_LT(tl.stats().rows_drawn, 100);
    EXPECT_GT(tl.stats().items, 0);
}

// headless UI: counters with non-finite or extreme samples still plot
TEST(ViewerUi, HeadlessUICountersWithNonFiniteOrExtremeSamplesStillPlot) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    Builder b = r3_stream();
    b.str(2, "neg_inf");
    b.str(3, "nan_first");
    b.str(4, "huge");
    b.begin_events(1);
    b.counter(3, 900, std::numeric_limits<double>::quiet_NaN());
    for (uint64_t i = 0; i < 100; ++i) {
        const uint64_t t = 1000 + i * 1000;
        b.counter(2, t, i == 50 ? -std::numeric_limits<double>::infinity() : double(i));
        b.counter(3, t, double(i));
        b.counter(4, t, (i % 2 ? 1.0 : -1.0) * 1.7e308);
    }
    b.end_events();
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    const TraceModel& m = app.model();
    ASSERT_EQ(m.stream(0).counters().size(), 3);
    for (const auto& c : m.stream(0).counters())
        if (m.str(c.name) == "nan_first") {
            EXPECT_EQ(c.min_value(), 0.0);
            EXPECT_EQ(c.max_value(), 99.0);
        }
    EXPECT_GT(app.timeline().stats().items, 0);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: pinned counters sit in a band at the top, hidden ones are left out
TEST(ViewerUi, HeadlessUIPinnedCountersSitInABandAtTheTopHiddenOnesAreLeftOut) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    Builder b = r3_stream();
    b.str(2, "pinned_one");
    b.str(3, "hidden_one");
    b.str(4, "plain");
    b.begin_events(1);
    for (uint64_t i = 0; i < 100; ++i)
        for (uint32_t c = 2; c <= 4; ++c) b.counter(c, 1000 + i * 1000, double(i * c));
    b.end_events();
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    Timeline& tl = app.timeline();
    ASSERT_EQ(app.model().stream(0).counters().size(), 3);
    const float h0 = tl.content_height();
    const float counter_h = std::round(ImGui::GetFontSize() * 3.2f);
    EXPECT_EQ(tl.pinned_height(), 0);
    tl.set_counter_pinned("pinned_one", true);
    tl.set_counter_hidden("hidden_one", true);
    for (int i = 0; i < 2; ++i) frame(app);
    // Both leave the process's counters; the pinned one is drawn in the band.
    EXPECT_GT(tl.pinned_height(), 0);
    EXPECT_LE(tl.pinned_height(), counter_h + Timeline::kBandEdge);
    EXPECT_NEAR(tl.content_height(), h0 - 2 * counter_h, 0.05);
    EXPECT_GT(tl.stats().items, 0);
    // Pinning a hidden name shows it, hiding a pinned one unpins it.
    tl.set_counter_pinned("hidden_one", true);
    EXPECT_TRUE(tl.counter_pinned("hidden_one"));
    EXPECT_FALSE(tl.counter_hidden("hidden_one"));
    tl.set_counter_hidden("pinned_one", true);
    EXPECT_FALSE(tl.counter_pinned("pinned_one"));
    EXPECT_EQ(tl.settings.pinned, std::vector<std::string>{"counter:hidden_one"});
    for (int i = 0; i < 2; ++i) frame(app);
    EXPECT_GT(tl.pinned_height(), 0);
    EXPECT_NEAR(tl.content_height(), h0 - 2 * counter_h, 0.05);
    // Nothing pinned in a shown process: no band.
    tl.set_counter_pinned("hidden_one", false);
    tl.set_counter_hidden("pinned_one", false);
    for (int i = 0; i < 2; ++i) frame(app);
    EXPECT_EQ(tl.pinned_height(), 0);
    EXPECT_NEAR(tl.content_height(), h0, 0.05);
    EXPECT_TRUE(draw_data_finite());

    // Right-click on one plot's label opens that plot's menu only (each row's menu has an ID of its own: they once
    // shared one per process, and a right-click opened all of them stacked in one popup).
    for (const char* n : {"pinned_one", "hidden_one", "plain"}) tl.set_counter_pinned(n, true);
    for (int i = 0; i < 2; ++i) frame(app);
    ASSERT_GT(tl.pinned_height(), 0);
    const ImVec2 mouse(tl.area_left() - 40, tl.tracks_view_top() - tl.pinned_height() + 8);  // first band row
    frame(app, &mouse);
    frame(app, &mouse, 1, false);
    frame(app, &mouse, 1, true);
    for (int i = 0; i < 2; ++i) frame(app, &mouse);
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    ASSERT_EQ(g.OpenPopupStack.Size, 1);
    const ImGuiWindow* popup = g.OpenPopupStack[0].Window;
    ASSERT_NE(popup, nullptr);
    // Title, Pin / Unpin, the four move entries and a note, Hide: well under 16 lines (three plots' items stacked
    // were ~3x that).
    EXPECT_LT(popup->ContentSize.y, ImGui::GetFontSize() * 16);
    key(app, ImGuiKey_Escape);
    frame(app);
    EXPECT_FALSE(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
}

// headless UI: a counter pinned in one process or in all of them
TEST(ViewerUi, HeadlessUIACounterPinnedInOneProcessOrInAllOfThem) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    for (uint64_t inst : {5, 6, 7}) {
        Builder b = r3_stream(inst);
        b.str(2, "load");
        b.str(3, "queue");
        b.begin_events(1);
        for (uint64_t i = 0; i < 50; ++i)
            for (uint32_t c = 2; c <= 3; ++c) b.counter(c, 1000 + i * 1000, double(i * c));
        b.end_events();
        r3_feed(app, b);
    }
    for (int i = 0; i < 3; ++i) frame(app);
    Timeline& tl = app.timeline();
    ASSERT_EQ(app.model().streams().size(), 3);
    const float h0 = tl.content_height();
    const float counter_h = std::round(ImGui::GetFontSize() * 3.2f);
    auto settle = [&] {
        for (int i = 0; i < 2; ++i) frame(app);
    };
    auto pinned_in = [&](std::initializer_list<bool> want) {
        uint32_t si = 0;
        for (bool w : want) {
            if (tl.counter_pinned_in(si, "load") != w) return false;
            ++si;
        }
        return true;
    };

    // In one process: only its plot moves to the band; nothing is kept for the next start.
    tl.set_counter_pinned_in(0, "load", true);
    settle();
    EXPECT_TRUE(pinned_in({true, false, false}));
    EXPECT_TRUE(tl.settings.pinned.empty());
    EXPECT_GT(tl.pinned_height(), 0);
    EXPECT_NEAR(tl.content_height(), h0 - counter_h, 0.05);
    const float band1 = tl.pinned_height();

    // In all processes: replaces the one-process pin, and is kept.
    tl.set_counter_pinned("load", true);
    settle();
    EXPECT_TRUE(pinned_in({true, true, true}));
    EXPECT_EQ(tl.settings.pinned, std::vector<std::string>{"counter:load"});
    EXPECT_GT(tl.pinned_height(), band1);
    EXPECT_NEAR(tl.content_height(), h0 - 3 * counter_h, 0.05);

    // Unpinned in one process: the others stay pinned, each on its own.
    tl.set_counter_pinned_in(1, "load", false);
    settle();
    EXPECT_TRUE(pinned_in({true, false, true}));
    EXPECT_TRUE(tl.settings.pinned.empty());
    EXPECT_NEAR(tl.content_height(), h0 - 2 * counter_h, 0.05);

    // Kept pinned in one process only.
    tl.set_counter_pinned("load", true);
    tl.set_counter_pinned_in(2, "load", true);
    settle();
    EXPECT_TRUE(pinned_in({false, false, true}));
    EXPECT_TRUE(tl.settings.pinned.empty());
    EXPECT_NEAR(tl.content_height(), h0 - counter_h, 0.05);
    EXPECT_NEAR(tl.pinned_height(), band1, 0.05);

    // A hidden name has no pins left, and pinning it in one process shows it again.
    tl.set_counter_pinned_in(0, "queue", true);
    tl.set_counter_hidden("load", true);
    settle();
    EXPECT_TRUE(pinned_in({false, false, false}));
    EXPECT_TRUE(tl.counter_pinned_in(0, "queue"));
    EXPECT_NEAR(tl.content_height(), h0 - 4 * counter_h, 0.05);
    tl.set_counter_pinned_in(1, "load", true);
    settle();
    EXPECT_FALSE(tl.counter_hidden("load"));
    EXPECT_TRUE(pinned_in({false, true, false}));
    EXPECT_NEAR(tl.content_height(), h0 - 2 * counter_h, 0.05);

    // Unpinned in all processes: also its one-process pins.
    tl.set_counter_pinned("load", false);
    tl.set_counter_pinned("queue", false);
    settle();
    EXPECT_TRUE(pinned_in({false, false, false}));
    EXPECT_FALSE(tl.counter_pinned_in(0, "queue"));
    EXPECT_EQ(tl.pinned_height(), 0);
    EXPECT_NEAR(tl.content_height(), h0, 0.05);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: threads and fiber groups pinned to the band, in the order the user sorts them
TEST(ViewerUi, HeadlessUIThreadsAndFiberGroupsPinnedToTheBandInTheOrderTheUserSortsThem) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // main, three threads named "worker", one "io"; three "upload" fibers; a counter "load". A flow goes from io to
    // the first worker.
    const uint64_t F = P::make_flow_id(1, 61);
    Builder b = r3_stream();
    for (uint64_t t = 2; t <= 4; ++t) b.track(t, P::TrackKind::Thread, "worker", t);
    b.track(5, P::TrackKind::Thread, "io", 5);
    for (uint64_t i = 0; i < 3; ++i) b.track(0x200 + i, P::TrackKind::Fiber, "upload", 0, 1, 1000 + i * 1000);
    b.str(2, "load");
    auto events = [&](uint64_t track, uint64_t tb, uint64_t te, const svkt::test::Flows& fl = {}) {
        b.begin_events(track);
        b.zone(1, 0, 1, 0, tb, te, fl);
        b.end_events();
    };
    events(1, 50, 20000);
    events(5, 100, 500, {{1, F}});
    events(2, 1000, 2000, {{3, F}});
    events(3, 1100, 2100);
    events(4, 1200, 2200);
    for (uint64_t i = 0; i < 3; ++i) events(0x200 + i, 1000 + i * 1000, 1500 + i * 1000);
    b.begin_events(1);
    for (uint64_t i = 0; i < 20; ++i) b.counter(2, 100 + i * 1000, double(i));
    b.end_events();
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.settings.fiber_group_auto_open = 100;  // every fiber group expanded
    auto settle = [&] {
        for (int i = 0; i < 3; ++i) frame(app);
    };
    settle();
    auto ref_on = [&](uint64_t id, int64_t t) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    const ZoneRef zio = ref_on(5, 200), zw2 = ref_on(2, 1500), zw3 = ref_on(3, 1500), zw4 = ref_on(4, 1500),
                  zup = ref_on(0x200, 1200);
    // Where a zone is drawn: -1 not at all, 1 in the scrolled rows, 2 in the band (its screen y with it).
    auto where = [&](const ZoneRef& r, float* y = nullptr) {
        ImVec2 p;
        if (!tl.screen_pos_of(r, p)) return -1;
        if (y) *y = p.y;
        if (p.y >= tl.tracks_view_top()) return 1;
        return p.y >= tl.tracks_view_top() - tl.pinned_height() ? 2 : 0;
    };
    const float h0 = tl.content_height();
    for (const ZoneRef& r : {zio, zw2, zw3, zup}) EXPECT_EQ(where(r), 1);
    EXPECT_EQ(tl.pinned_height(), 0);

    // A thread by its name and a fiber group, in all processes: both leave their process for the band, in pin
    // order, and are kept for the next start.
    tl.set_thread_name_pinned("io", true);
    tl.set_fibers_pinned("upload", true);
    settle();
    float y_io = 0, y_up = 0;
    EXPECT_EQ(where(zio, &y_io), 2);
    EXPECT_EQ(where(zup, &y_up), 2);
    EXPECT_LT(y_io, y_up);
    EXPECT_EQ(where(zw2), 1);
    EXPECT_LT(tl.content_height(), h0);
    EXPECT_EQ(tl.settings.pinned, (std::vector<std::string>{"thread:io", "fibers:upload"}));
    EXPECT_TRUE(tl.track_in_band(zio.track));
    EXPECT_TRUE(tl.track_in_band(zup.track));
    EXPECT_FALSE(tl.track_in_band(zw2.track));
    // The flow from the band (io) to the scrolled rows (worker): both ends drawn where their zones are.
    tl.select(zio, false);
    settle();
    const auto anchors = tl.flow_anchors(F);
    ASSERT_EQ(anchors.size(), 2);
    EXPECT_NEAR(anchors[0].pos.y, y_io, 0.05);
    EXPECT_GE(anchors[1].pos.y, tl.tracks_view_top());
    tl.clear_selection();
    // A zone in the band takes the mouse there.
    {
        ImVec2 p;
        ASSERT_TRUE(tl.screen_pos_of(zio, p));
        frame(app, &p);
        frame(app, &p);
        EXPECT_EQ(tl.hover().kind, Hover::Kind::Zone);
        EXPECT_EQ(tl.hover().ref, zio);
    }

    // Sorted: the fiber group to the top (with all it stands for); the order is kept.
    tl.move_pin(1, 0);
    settle();
    EXPECT_EQ(where(zio, &y_io), 2);
    EXPECT_EQ(where(zup, &y_up), 2);
    EXPECT_LT(y_up, y_io);
    EXPECT_EQ(tl.settings.pinned, (std::vector<std::string>{"fibers:upload", "thread:io"}));

    // Dragging a label in the band onto another moves its pin there: io's header (now second) onto the group's
    // header (first).
    {
        const float band_top = tl.tracks_view_top() - tl.pinned_height();
        const float x = tl.area_left() - 40;
        const ImVec2 from(x, y_io - ImGui::GetFontSize() * 0.5f - 8);  // io's header row, above its lane
        const ImVec2 to(x, band_top + 6);                              // the group's header row
        frame(app, &from);
        frame(app, &from, 0, false);
        for (int k = 1; k <= 6; ++k) {
            const ImVec2 p(x, from.y + (to.y - from.y) * float(k) / 6.0f);
            frame(app, &p);
        }
        frame(app, &to, 0, true);
        settle();
        EXPECT_EQ(tl.settings.pinned, (std::vector<std::string>{"thread:io", "fibers:upload"}));
    }

    // One thread, then its name: the name's pin replaces the thread's, in its place; keeping one thread of the
    // name, and unpinning one, go back to pins of single threads (not kept).
    tl.set_thread_pinned(zw2.track, true);
    settle();
    EXPECT_EQ(where(zw2), 2);
    EXPECT_EQ(where(zw3), 1);
    EXPECT_EQ(tl.pins().size(), 3);
    EXPECT_EQ(tl.settings.pinned, (std::vector<std::string>{"thread:io", "fibers:upload"}));
    tl.move_pin(2, 0);
    tl.set_thread_name_pinned("worker", true);
    settle();
    EXPECT_EQ(where(zw2), 2);
    EXPECT_EQ(where(zw3), 2);
    EXPECT_EQ(tl.settings.pinned, (std::vector<std::string>{"thread:worker", "thread:io", "fibers:upload"}));
    tl.set_thread_pinned(zw3.track, false);
    settle();
    EXPECT_EQ(where(zw2), 2);
    EXPECT_EQ(where(zw3), 1);
    EXPECT_TRUE(tl.thread_pinned(zw2.track));
    EXPECT_FALSE(tl.thread_pinned(zw3.track));
    EXPECT_EQ(tl.settings.pinned, (std::vector<std::string>{"thread:io", "fibers:upload"}));
    ASSERT_EQ(tl.pins().size(), 4);  // worker 2, worker 4, io, upload
    EXPECT_EQ(tl.pins()[0].track, zw2.track);
    EXPECT_EQ(tl.pins()[1].track, zw4.track);
    EXPECT_EQ(where(zw4), 2);
    tl.set_thread_pinned(zw4.track, false);
    settle();
    EXPECT_EQ(where(zw4), 1);
    ASSERT_EQ(tl.pins().size(), 3);
    EXPECT_EQ(tl.pins()[0].track, zw2.track);
    // Keeping one thread of a pinned name: only it stays, in the name's place.
    tl.set_thread_name_pinned("worker", true);
    tl.set_thread_pinned(zw4.track, true);
    settle();
    EXPECT_EQ(where(zw2), 1);
    EXPECT_EQ(where(zw4), 2);
    ASSERT_EQ(tl.pins().size(), 3);
    EXPECT_EQ(tl.pins()[0].track, zw4.track);
    tl.set_thread_pinned(zw4.track, false);
    tl.set_thread_pinned(zw2.track, true);
    tl.move_pin(2, 0);
    settle();
    ASSERT_EQ(tl.pins().size(), 3);
    EXPECT_EQ(tl.pins()[0].track, zw2.track);

    // Counter plots share the band and its order.
    tl.set_counter_pinned("load", true);
    tl.move_pin(3, 0);
    settle();
    EXPECT_EQ(tl.settings.pinned, (std::vector<std::string>{"counter:load", "thread:io", "fibers:upload"}));
    float y_w2 = 0;
    EXPECT_EQ(where(zw2, &y_w2), 2);
    EXPECT_EQ(where(zio, &y_io), 2);
    EXPECT_LT(y_w2, y_io);

    // A hidden name stays hidden (pinned or not); pinning it again shows it.
    tl.set_name_hidden(false, "io", true);
    settle();
    EXPECT_EQ(where(zio), -1);
    tl.set_thread_name_pinned("io", true);
    EXPECT_FALSE(tl.name_hidden(false, "io"));
    settle();
    EXPECT_EQ(where(zio), 2);

    // Right-click on a thread's label in the band: its menu only (with the move entries).
    {
        float y = 0;
        ASSERT_EQ(where(zw2, &y), 2);
        const ImVec2 mouse(tl.area_left() - 40, y - ImGui::GetFontSize() * 0.5f - 8);
        frame(app, &mouse);
        frame(app, &mouse, 1, false);
        frame(app, &mouse, 1, true);
        for (int i = 0; i < 2; ++i) frame(app, &mouse);
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        ASSERT_EQ(g.OpenPopupStack.Size, 1);
        const ImGuiWindow* popup = g.OpenPopupStack[0].Window;
        ASSERT_NE(popup, nullptr);
        EXPECT_LT(popup->ContentSize.y, ImGui::GetFontSize() * 20);
        key(app, ImGuiKey_Escape);
        frame(app);
    }

    // Too many for the band (a lower window): the items that have no room cannot be reached in the band, so its
    // "+N pinned" badge opens the list of all pins (a row each: unpin, drag to move).
    {
        ImGuiIO& io = ImGui::GetIO();
        const ImVec2 full = io.DisplaySize;
        for (float hgt = full.y; hgt >= 300 && (tl.pinned_left_out() == 0 || tl.pinned_height() == 0); hgt -= 20) {
            io.DisplaySize = ImVec2(full.x, hgt);
            settle();
        }
        ASSERT_GT(tl.pinned_height(), 0);
        ASSERT_GT(tl.pinned_left_out(), 0);
        ASSERT_GT(tl.pinned_content_height(), tl.pinned_height());
        // The band scrolls on its own: the wheel over its labels.
        EXPECT_EQ(tl.pinned_scroll(), 0);
        {
            const ImVec2 over(tl.area_left() - 60, tl.tracks_view_top() - tl.pinned_height() + 10);
            frame(app, &over);
            io.AddMouseWheelEvent(0, -1);
            frame(app, &over);
            settle();
            EXPECT_GT(tl.pinned_scroll(), 0);
            io.AddMouseWheelEvent(0, 5);
            frame(app, &over);
            settle();
            EXPECT_EQ(tl.pinned_scroll(), 0);
        }
        // Or with its scrollbar, beside the band in the scrollbar column right of the tracks (the rows' scrollbar
        // starts below the band): the wheel over it, and dragging it.
        {
            const float bar_x = tl.area_left() + tl.area_width() + ImGui::GetStyle().ScrollbarSize * 0.5f;
            const float band_top = tl.tracks_view_top() - tl.pinned_height();
            const ImVec2 over(bar_x, band_top + 10);
            frame(app, &over);
            io.AddMouseWheelEvent(0, -1);
            frame(app, &over);
            settle();
            EXPECT_GT(tl.pinned_scroll(), 0);
            io.AddMouseWheelEvent(0, 5);
            frame(app, &over);
            settle();
            EXPECT_EQ(tl.pinned_scroll(), 0);
            // Pressed near its top (on the thumb) and dragged to the band's bottom: the band is scrolled to its end.
            const ImVec2 grab(bar_x, band_top + 5);
            frame(app, &grab);
            frame(app, &grab, 0, false);
            const ImVec2 end(bar_x, tl.tracks_view_top() + 20);
            for (int k = 1; k <= 4; ++k) {
                const ImVec2 p(bar_x, grab.y + (end.y - grab.y) * float(k) / 4);
                frame(app, &p);
            }
            frame(app, &end, 0, true);
            settle();
            const float range = tl.pinned_content_height() - (tl.pinned_height() - Timeline::kBandEdge);
            EXPECT_GT(tl.pinned_scroll(), range - 1);  // (the scrollbar keeps whole pixels)
            EXPECT_LE(tl.pinned_scroll(), range);
            frame(app, &over);
            io.AddMouseWheelEvent(0, 100);
            frame(app, &over);
            settle();
            EXPECT_EQ(tl.pinned_scroll(), 0);
        }
        // Its bottom edge is a splitter: dragged down, the band gets higher (kept as a share of the height);
        // double-clicked, back to the default.
        {
            const float h1 = tl.pinned_height();
            const ImVec2 edge(tl.area_left() + 200, tl.tracks_view_top() - Timeline::kBandEdge * 0.5f);
            frame(app, &edge);
            frame(app, &edge, 0, false);
            for (int k = 1; k <= 4; ++k) {
                const ImVec2 p(edge.x, edge.y + 10.0f * float(k));
                frame(app, &p);
            }
            const ImVec2 end(edge.x, edge.y + 40);
            frame(app, &end, 0, true);
            settle();
            EXPECT_GT(tl.pinned_height(), h1 + 30);
            EXPECT_GT(tl.settings.pinned_band_share, Timeline::kDefaultBandShare);
            const ImVec2 edge2(edge.x, tl.tracks_view_top() - Timeline::kBandEdge * 0.5f);
            frame(app, &edge2);
            for (int k = 0; k < 2; ++k) {
                frame(app, &edge2, 0, false);
                frame(app, &edge2, 0, true);
            }
            settle();
            EXPECT_EQ(tl.settings.pinned_band_share, Timeline::kDefaultBandShare);
            EXPECT_NEAR(tl.pinned_height(), h1, 0.05);
        }
        const ImVec2 badge(tl.area_left() - 10, tl.tracks_view_top() - Timeline::kBandEdge - 4);
        frame(app, &badge);
        frame(app, &badge, 0, false);
        frame(app, &badge, 0, true);
        for (int i = 0; i < 2; ++i) frame(app, &badge);
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        ASSERT_EQ(g.OpenPopupStack.Size, 1);
        const ImGuiWindow* list = g.OpenPopupStack[0].Window;
        ASSERT_NE(list, nullptr);
        EXPECT_GT(list->ContentSize.y, ImGui::GetFontSize() * float(tl.pins().size() + 2));  // a row per pin
        key(app, ImGuiKey_Escape);
        frame(app);
        io.DisplaySize = full;
        settle();
        EXPECT_EQ(tl.pinned_left_out(), 0);
    }

    // Preferences loaded from outside: the pins in all processes follow settings.pinned; pins in one process
    // keep their places.
    tl.settings.pinned = {"fibers:upload", "thread:main"};
    settle();
    const ZoneRef zmain = ref_on(1, 1000);
    EXPECT_EQ(where(zmain), 2);
    EXPECT_EQ(where(zio), 1);
    EXPECT_EQ(where(zup), 2);
    // (Before: load, worker 2, io, upload; the first and third were in all processes.)
    ASSERT_EQ(tl.pins().size(), 3);
    EXPECT_EQ(tl.pins()[0].name, "upload");
    EXPECT_EQ(tl.pins()[1].track, zw2.track);
    EXPECT_EQ(tl.pins()[2].name, "main");

    // Unpinned: everything back in its process, no band.
    tl.set_fibers_pinned("upload", false);
    tl.set_thread_name_pinned("main", false);
    tl.set_thread_pinned(zw2.track, false);
    tl.set_counter_pinned("load", false);
    settle();
    EXPECT_TRUE(tl.pins().empty());
    EXPECT_EQ(tl.pinned_height(), 0);
    EXPECT_NEAR(tl.content_height(), h0, 0.05);
    for (const ZoneRef& r : {zio, zw2, zw3, zup, zmain}) EXPECT_EQ(where(r), 1);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: a band row cut off at the band's bottom does not take the mouse from the rows below it
TEST(ViewerUi, HeadlessUIABandRowCutOffAtTheBandsBottomDoesNotTakeTheMouseFromTheRowsBelowIt) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // A fiber 25 zones deep, pinned: its packed row is higher than the band, which cuts it off at its bottom edge.
    // main's zone is drawn in the scrolled rows under the hidden part of that row, at the same time.
    Builder b = r3_stream();
    b.track(0x200, P::TrackKind::Fiber, "deep", 0, 1, 1000);
    b.begin_events(0x200);
    for (uint16_t d = 0; d < 25; ++d) b.zone(1, d, 1, 0, 1000 + d, 9000 - d);
    b.end_events();
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 2000, 8000);
    b.end_events();
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.settings.fiber_group_auto_open = 100;
    tl.set_fibers_pinned("deep", true);
    tl.fit_all(false);
    for (int i = 0; i < 3; ++i) frame(app);
    const ZoneRef zmain = m.zone_at(m.find_track(0, 1)->index, 5000, 0);
    const ZoneRef zdeep = m.zone_at(m.find_track(0, 0x200)->index, 5000, 0);
    ASSERT_TRUE(zmain.valid());
    ASSERT_TRUE(zdeep.valid());
    ASSERT_GT(tl.pinned_height(), 0);
    ASSERT_GT(tl.pinned_content_height(), tl.pinned_height() + 100);  // the band is cut off
    ImVec2 pm, pd;
    ASSERT_TRUE(tl.screen_pos_of(zmain, pm));
    ASSERT_GT(pm.y, tl.tracks_view_top() + 8);  // in the scrolled rows, below the band's edge
    const float band_top = tl.tracks_view_top() - tl.pinned_height();
    ASSERT_LT(pm.y, band_top + tl.pinned_content_height() - 100);  // under the deep row's hidden lanes
    frame(app, &pm);
    frame(app, &pm);
    EXPECT_EQ(tl.hover().kind, Hover::Kind::Zone);
    EXPECT_EQ(tl.hover().ref, zmain);
    frame(app, &pm, 0, false);
    frame(app, &pm, 0, true);
    frame(app, &pm);
    EXPECT_EQ(tl.selected(), zmain);
    // Over the band, its zones still take the mouse.
    ASSERT_TRUE(tl.screen_pos_of(zdeep, pd));
    ASSERT_LT(pd.y, tl.tracks_view_top() - Timeline::kBandEdge);
    frame(app, &pd);
    frame(app, &pd);
    EXPECT_EQ(tl.hover().kind, Hover::Kind::Zone);
    EXPECT_EQ(tl.hover().ref, zdeep);
}

// headless UI: a thread renamed after it was pinned keeps its pin, under its new name
TEST(ViewerUi, HeadlessUIAThreadRenamedAfterItWasPinnedKeepsItsPinUnderItsNewName) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    const SourceId src = m.add_manual_source("live");
    auto feed = [&](const Builder& x) {
        m.feed(src, 0, x.out.data(), x.out.size());
        for (int i = 0; i < 200 && (i < 5 || app.last_ingest().pending); ++i) frame(app);
    };
    Builder b = r3_stream();
    b.track(2, P::TrackKind::Thread, "worker", 2);
    b.begin_events(2);
    b.zone(1, 0, 1, 0, 1000, 2000);
    b.end_events();
    feed(b);
    const Track* tw = m.find_track(0, 2);
    ASSERT_TRUE(tw);
    const uint32_t w = tw->index;
    tl.set_thread_pinned(w, true);
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_TRUE(tl.track_in_band(w));
    // set_thread_name: the producer sends the track again under its new name.
    Builder c;
    c.track(2, P::TrackKind::Thread, "renamed", 2);
    feed(c);
    ASSERT_EQ(m.track(w).name, "renamed");
    EXPECT_TRUE(tl.track_in_band(w));
    EXPECT_TRUE(tl.thread_pinned(w));
    ASSERT_EQ(tl.pins().size(), 1);
    EXPECT_EQ(tl.pins()[0].name, "renamed");
    // Unpinned from its label menu (set_thread_pinned): the pin goes.
    tl.set_thread_pinned(w, false);
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_TRUE(tl.pins().empty());
    EXPECT_FALSE(tl.thread_pinned(w));
    EXPECT_FALSE(tl.track_in_band(w));
    // Pinned again, then renamed to a name pinned in all processes: the name's pin stands for it (shown once).
    tl.set_thread_pinned(w, true);
    tl.set_thread_name_pinned("other", true);
    for (int i = 0; i < 3; ++i) frame(app);
    ASSERT_EQ(tl.pins().size(), 2);
    Builder d;
    d.track(2, P::TrackKind::Thread, "other", 2);
    feed(d);
    ASSERT_EQ(tl.pins().size(), 1);
    EXPECT_EQ(tl.pins()[0].stream, kNone);
    EXPECT_TRUE(tl.thread_pinned(w));
    EXPECT_TRUE(tl.track_in_band(w));
}

// headless UI: an arranged fiber whose slot is reused for another fiber leaves the arrangement
TEST(ViewerUi, HeadlessUIAnArrangedFiberWhoseSlotIsReusedForAnotherFiberLeavesTheArrangement) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    const SourceId src = m.add_manual_source("live");
    auto settle = [&] {
        for (int i = 0; i < 5; ++i) frame(app);
    };
    auto feed = [&](const Builder& x) {
        m.feed(src, 0, x.out.data(), x.out.size());
        for (int i = 0; i < 200 && (i < 5 || app.last_ingest().pending); ++i) frame(app);
    };
    // A flow from w2 to a fiber that ends.
    const uint64_t F = P::make_flow_id(1, 71);
    Builder b = r3_stream();
    b.track(2, P::TrackKind::Thread, "w2", 2);
    b.track(0x100, P::TrackKind::Fiber, "coro", 0, 1, 3000);
    b.begin_events(2);
    b.zone(1, 0, 1, 0, 1000, 2000, {{1, F}});
    b.end_events();
    b.begin_events(0x100);
    b.zone(1, 0, 1, 0, 3000, 3500, {{3, F}});
    b.end_events();
    b.track_end(0x100, 3500);
    feed(b);
    const ZoneRef z2 = m.zone_at(m.find_track(0, 2)->index, 1500, 0);
    ASSERT_TRUE(z2.valid());
    ASSERT_TRUE(m.find_track(0, 0x100));
    const uint32_t slot = m.find_track(0, 0x100)->index;
    tl.select(z2, false);
    tl.arrange_related();
    settle();
    ASSERT_EQ(tl.arranged_tracks(), (std::vector<uint32_t>{z2.track, slot}));
    // The fiber's data is evicted, it retires, and a new unrelated fiber gets its slot.
    m.evict_to(0);
    settle();
    ASSERT_TRUE(m.track(slot).retired());
    Builder c;
    c.track(0x200, P::TrackKind::Fiber, "other", 0, 1, 5000);
    c.begin_events(0x200);
    c.zone(1, 0, 1, 0, 5000, 6000);
    c.end_events();
    feed(c);
    ASSERT_TRUE(m.find_track(0, 0x200));
    ASSERT_EQ(m.find_track(0, 0x200)->index, slot);
    settle();
    EXPECT_EQ(tl.arranged_tracks(), std::vector<uint32_t>{z2.track});
    const ZoneRef zo = m.zone_at(slot, 5500, 0);
    ASSERT_TRUE(zo.valid());
    ImVec2 p;
    // Only the arranged tracks: the new fiber is not among them; otherwise in its own group.
    tl.set_arrange_focus(true);
    settle();
    EXPECT_FALSE(tl.screen_pos_of(zo, p));
    tl.set_arrange_focus(false);
    tl.fit_all(false);
    settle();
    EXPECT_TRUE(tl.screen_pos_of(zo, p));
}

// headless UI: going to a problem on a fiber that is not laid out does not re-pack the fibers per frame
TEST(ViewerUi, HeadlessUIGoingToAProblemOnAFiberThatIsNotLaidOutDoesNotRePackTheFibersPerFrame) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // Fibers with zones, and one that has only an error message (no zones: packing leaves it out).
    Builder b = r3_stream();
    for (uint64_t i = 0; i < 3; ++i) {
        b.track(0x200 + i, P::TrackKind::Fiber, "upload", 0, 1, 1000 + i * 1000);
        b.begin_events(0x200 + i);
        b.zone(1, 0, 1, 0, 1000 + i * 1000, 1500 + i * 1000);
        b.end_events();
    }
    b.track(0x300, P::TrackKind::Fiber, "quiet", 0, 1, 1000);
    b.begin_events(0x300);
    b.message(1000000000ull, "boom", 0, 1, P::severity_to_flags(P::Severity::Error));
    b.end_events();
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 50, 1000000100ull);
    b.end_events();
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    for (int i = 0; i < 3; ++i) frame(app);
    // The view far before the message: going there animates.
    tl.set_view(m.stream(0).to_timeline(0), 1.0);
    frame(app);
    ASSERT_TRUE(tl.goto_problem(true));
    ASSERT_EQ(tl.current_problem().kind, ItemKind::Message);
    // (frame_throttled: frame() asks for a re-pack every frame.)
    const uint64_t packs0 = tl.fiber_packs();
    int frames = 0;
    for (; frames < 600 && tl.animating(); ++frames) frame_throttled(app);
    SCOPED_TRACE(::testing::Message() << "frames = " << frames);
    EXPECT_FALSE(tl.animating());
    EXPECT_GE(frames, 3);
    EXPECT_LE(tl.fiber_packs() - packs0, 2);
}

// headless UI: ruler readouts wider than a narrow timeline area
TEST(ViewerUi, HeadlessUIRulerReadoutsWiderThanANarrowTimelineArea) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    Builder b = r3_stream();
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 1000, 900000000000ull);
    b.end_events();
    r3_feed(app, b);
    Timeline& tl = app.timeline();
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 full = io.DisplaySize;
    io.DisplaySize = ImVec2(300, 600);
    for (int i = 0; i < 3; ++i) frame(app);
    // At the deepest zoom the cursor readout and a long range's duration are wider than the area: placed from its
    // left edge (std::clamp with crossed bounds asserts in debug STLs).
    const int64_t t = app.model().stream(0).to_timeline(123456789012ll);
    tl.set_view(t, 0.002);
    tl.set_range(t - 123456789000ll, t + 98765432100ll);
    frame(app);
    ASSERT_LT(tl.area_width(), 200);
    const ImVec2 mp(tl.area_left() + tl.area_width() * 0.5f, tl.tracks_view_top() + 5);
    for (int i = 0; i < 3; ++i) frame(app, &mp);
    EXPECT_TRUE(draw_data_finite());
    io.DisplaySize = full;
    frame(app);
}

// headless UI: very long names render with bounded work
TEST(ViewerUi, HeadlessUIVeryLongNamesRenderWithBoundedWork) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    Builder b;
    b.hello(6, 1.0, "r3-names", 1, std::string(65535, 'P'));
    b.clock(1000, 1000, 1700000000000001000ull);
    b.clock(1000000000000ull, 1000000000000ull, 1700000000000000000ull + 1000000000000ull);
    const std::string names[] = {std::string(65535, 'x'), std::string(65534, '\xd7'),
                                 "\xe6\xb8\xac\xe8\xa9\xa6 \xd0\x9a\xd0\xb0\xd0\xbc"};
    for (uint32_t i = 0; i < 3; ++i) {
        b.str(i + 1, names[i]);
        b.track(i + 1, P::TrackKind::Thread, names[i], i + 1);
        b.begin_events(i + 1);
        for (uint64_t k = 0; k < 200; ++k) {
            b.zone(1, 0, 0, i + 1, 2000 + k * 100000, 2000 + k * 100000 + 90000);
            b.instant(1, 0, i + 1, 2000 + k * 100000 + 50);
            b.counter(i + 1, 2000 + k * 100000, double(k));
        }
        b.end_events();
    }
    r3_feed(app, b);
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    frame(app);
    tl.set_view(app.model().timeline_first(), 250000.0 / double(tl.area_width()));  // ~3 zones: room for labels
    for (int i = 0; i < 5; ++i) frame(app);
    EXPECT_GT(tl.stats().labels, 0);
    EXPECT_LE(app.timeline().track_label(app.model().find_track(0, 1)->index).size(), Timeline::kMaxLabelBytes + 3);
    EXPECT_TRUE(draw_data_finite());
}

// ---------------------------------------------------------------------------------------------------------------
// Round 4 regressions
// ---------------------------------------------------------------------------------------------------------------
// headless UI: drawn flow chains pick up zones that arrive later; overflow-row zones anchor in their row
TEST(ViewerUi, HeadlessUIDrawnFlowChainsPickUpZonesThatArriveLaterOverflowRowZonesAnchorInTheirRow) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    TraceModel& m = app.model();
    const uint64_t F = P::make_flow_id(1, 21), H = P::make_flow_id(1, 22);
    Builder b = r3_stream();
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 100, 500, {{1, F}});
    b.flow(2, F, 2000, 0);  // standalone step at depth 0: the zone it binds to arrives later
    b.zone(1, 0, 1, 0, 6000, 7000, {{1, H}}, {}, P::flags::CrossContext);  // -> overflow row
    b.zone(1, 0, 1, 0, 8000, 9000, {{2, H}});
    b.end_events();
    const SourceId src = m.add_manual_source("late zones");
    m.feed(src, 0, b.out.data(), b.out.size());
    Timeline& tl = app.timeline();
    tl.settings.all_flows_in_view = true;
    for (int i = 0; i < 3; ++i) frame(app);
    std::vector<Timeline::FlowAnchor> a = tl.flow_anchors(F);
    ASSERT_EQ(a.size(), 2);
    EXPECT_TRUE(a[0].bound);
    EXPECT_FALSE(a[1].bound);  // cached while unbound

    // The zone arrives (like the outer zone of a thread, recorded at its end: a later frame of a file load). After
    // that nothing changes that the cache keyed on before: no new flow points, same offsets, no live stream.
    Builder c;
    c.begin_events(1);
    c.zone(1, 0, 1, 0, 1000, 5000);
    c.end_events();
    m.feed(src, 0, c.out.data(), c.out.size());
    m.end_manual_source(src);
    load(app);
    ASSERT_EQ(m.flow_chain(F).size(), 2);
    EXPECT_TRUE(m.flow_chain(F)[1].bound);
    const uint64_t t0 = monotonic_ns();
    bool bound = false;
    while (!bound && monotonic_ns() - t0 < 5000000000ull) {
        frame(app);
        a = tl.flow_anchors(F);
        bound = a.size() == 2 && a[1].bound;
        if (!bound) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(bound);

    // A flow bound to a zone in an overflow row is anchored in that row, not in the depth lane of its depth.
    const std::vector<ResolvedFlowPoint> ch = m.flow_chain(H);
    ASSERT_EQ(ch.size(), 2);
    ASSERT_TRUE(ch[0].bound);
    EXPECT_EQ(ch[0].zone.lane, -1);
    EXPECT_EQ(ch[1].zone.lane, 0);
    const std::vector<Timeline::FlowAnchor> ah = tl.flow_anchors(H);
    ASSERT_EQ(ah.size(), 2);
    ImVec2 over, lane0;
    ASSERT_TRUE(tl.screen_pos_of(ch[0].zone, over));
    ASSERT_TRUE(tl.screen_pos_of(ch[1].zone, lane0));
    EXPECT_GT(over.y, lane0.y);
    EXPECT_NEAR(ah[0].pos.y, over.y, 0.05);
    EXPECT_NEAR(ah[1].pos.y, lane0.y, 0.05);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: related-zone highlights stay on across selections, several directions at once
TEST(ViewerUi, HeadlessUIRelatedZoneHighlightsStayOnAcrossSelectionsSeveralDirectionsAtOnce) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    TraceModel& m = app.model();
    const uint64_t F = P::make_flow_id(1, 31), G = P::make_flow_id(1, 32);
    Builder b = r3_stream();
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 100, 500, {{1, F}});    // A -> B
    b.zone(1, 0, 1, 0, 1000, 2000, {{3, F}});  // B
    b.zone(1, 0, 1, 0, 3000, 4000, {{1, G}});  // C -> D
    b.zone(1, 0, 1, 0, 5000, 6000, {{3, G}});  // D
    b.end_events();
    const SourceId src = m.add_manual_source("related");
    m.feed(src, 0, b.out.data(), b.out.size());
    m.end_manual_source(src);
    load(app);
    ASSERT_EQ(m.tracks().size(), 1);
    Timeline& tl = app.timeline();
    auto settle = [&] {
        for (int i = 0; i < 5; ++i) frame(app);
    };
    const ZoneRef A{0, 0, 100}, B{0, 0, 1000}, C{0, 0, 3000}, D{0, 0, 5000};
    ASSERT_TRUE(m.resolve(A));
    tl.set_related_mask(1u << int(RelatedDirection::Preceding) | 1u << int(RelatedDirection::Following));
    tl.select(B, false);
    settle();
    const auto& prec = tl.related(RelatedDirection::Preceding);
    const auto& fol = tl.related(RelatedDirection::Following);
    ASSERT_TRUE(prec.active);
    ASSERT_TRUE(fol.active);
    EXPECT_EQ(prec.cur.zones().size(), 1);  // A
    EXPECT_EQ(prec.cur.zones()[0].ref, A);
    EXPECT_TRUE(fol.cur.zones().empty());

    // A new selection keeps the highlighted directions and re-runs them for it (also with the panel hidden).
    app.show_bottom_panel(false);
    tl.select(C, false);
    settle();
    EXPECT_EQ(tl.related_mask(), 3u);
    ASSERT_TRUE(fol.active);
    EXPECT_EQ(fol.cur.start(), C);
    ASSERT_EQ(fol.cur.zones().size(), 1);
    EXPECT_EQ(fol.cur.zones()[0].ref, D);
    EXPECT_FALSE(tl.related(RelatedDirection::Connected).active);  // not highlighted: not searched

    // Turning a direction off stops it from starting for the next selection.
    tl.set_related_mask(1u << int(RelatedDirection::Following));
    tl.select(A, false);
    settle();
    EXPECT_FALSE(prec.active);
    ASSERT_TRUE(fol.active);
    EXPECT_EQ(fol.cur.zones().size(), 1);  // B
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: related counts are capped until a direction is highlighted
TEST(ViewerUi, HeadlessUIRelatedCountsAreCappedUntilADirectionIsHighlighted) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    TraceModel& m = app.model();
    const uint64_t F = P::make_flow_id(1, 41), G = P::make_flow_id(1, 42), H = P::make_flow_id(1, 43);
    Builder b = r3_stream();
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 100, 500, {{1, F}});            // A -> B
    b.zone(1, 0, 1, 0, 1000, 2000, {{3, F}, {1, G}});  // B -> C
    b.zone(1, 0, 1, 0, 3000, 4000, {{3, G}, {1, H}});  // C -> D
    b.zone(1, 0, 1, 0, 5000, 6000, {{3, H}});          // D
    b.end_events();
    const SourceId src = m.add_manual_source("related-cap");
    m.feed(src, 0, b.out.data(), b.out.size());
    m.end_manual_source(src);
    load(app);
    ASSERT_EQ(m.tracks().size(), 1);
    Timeline& tl = app.timeline();
    auto settle = [&] {
        for (int i = 0; i < 5; ++i) frame(app);
    };
    const ZoneRef A{0, 0, 100}, B{0, 0, 1000};
    ASSERT_TRUE(m.resolve(A));
    const auto& prec = tl.related(RelatedDirection::Preceding);
    const auto& fol = tl.related(RelatedDirection::Following);
    const auto& conn = tl.related(RelatedDirection::Connected);

    // The Selection panel counts all three directions, with the small limit while none is highlighted.
    tl.set_related_mask(0);
    tl.select(B, false);
    settle();
    for (const Timeline::RelatedState* s : {&prec, &fol, &conn}) {
        ASSERT_TRUE(s->active);
        EXPECT_EQ(s->max_zones, Timeline::kRelatedCountLimit);
        EXPECT_TRUE(s->cur.done());
        EXPECT_FALSE(s->at_limit());
    }
    EXPECT_EQ(conn.cur.zones().size(), 3);  // A, C, D

    // A search that stops at its limit says so; highlighting the direction restarts it with the full limit.
    app.show_bottom_panel(false);
    tl.select(A, false);
    tl.request_related(RelatedDirection::Following, 2);
    settle();
    EXPECT_EQ(fol.max_zones, 2);
    EXPECT_EQ(fol.cur.zones().size(), 2);
    EXPECT_TRUE(fol.at_limit());
    tl.request_related(RelatedDirection::Following, 1);  // a smaller limit keeps the search
    EXPECT_EQ(fol.max_zones, 2);
    tl.set_related_mask(1u << int(RelatedDirection::Following));
    settle();
    EXPECT_EQ(fol.max_zones, RelatedSearch::kDefaultMaxZones);
    EXPECT_EQ(fol.cur.zones().size(), 3);  // B, C, D
    EXPECT_FALSE(fol.at_limit());
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: arranging related tracks puts them on top in flow order
TEST(ViewerUi, HeadlessUIArrangingRelatedTracksPutsThemOnTopInFlowOrder) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // w5 -> w2 (selected) -> w6 -> w3 -> fiber, with unrelated work on main and w4 in between (track order: main, w2,
    // w3, w4, w5, w6, fiber).
    const uint64_t F = P::make_flow_id(1, 41), G = P::make_flow_id(1, 42), H = P::make_flow_id(1, 43),
                   K = P::make_flow_id(1, 44);
    Builder b = r3_stream();
    for (uint64_t t = 2; t <= 6; ++t) b.track(t, P::TrackKind::Thread, "w" + std::to_string(t), t);
    b.track(0x100, P::TrackKind::Fiber, "coro", 0, 1, 7000);
    auto events = [&](uint64_t track, uint64_t tb, uint64_t te, const svkt::test::Flows& fl) {
        b.begin_events(track);
        b.zone(1, 0, 1, 0, tb, te, fl);
        b.end_events();
    };
    events(1, 50, 9000, {});
    events(4, 60, 9000, {});
    events(5, 100, 500, {{1, F}});
    events(2, 1000, 2000, {{3, F}, {1, G}});
    events(6, 3000, 4000, {{3, G}, {1, H}});
    events(3, 5000, 6000, {{3, H}, {1, K}});
    events(0x100, 7000, 8000, {{3, K}});
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    auto ref_on = [&](uint64_t id, int64_t t) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    const ZoneRef zmain = ref_on(1, 60), z4 = ref_on(4, 70), z5 = ref_on(5, 200), z2 = ref_on(2, 1500),
                  z6 = ref_on(6, 3500), z3 = ref_on(3, 5500), zf = ref_on(0x100, 7500);
    auto y_of = [&](const ZoneRef& r) {
        ImVec2 p;
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tl.screen_pos_of(r, p)));
        return p.y;
    };
    auto settle = [&] {
        for (int i = 0; i < 5; ++i) frame(app);
    };
    tl.fit_all(false);
    settle();
    EXPECT_LT(y_of(zmain), y_of(z2));
    EXPECT_LT(y_of(z2), y_of(z5));

    // No highlight on: arranging turns on preceding + following and waits for both searches.
    tl.select(z2, false);
    tl.arrange_related();
    EXPECT_TRUE(tl.arrange_pending());
    EXPECT_TRUE(tl.related_busy());
    settle();
    EXPECT_FALSE(tl.arrange_pending());
    EXPECT_EQ(tl.related_mask(), 3u);
    const std::vector<uint32_t> want = {z5.track, z2.track, z6.track, z3.track, zf.track};
    EXPECT_EQ(tl.arranged_tracks(), want);
    EXPECT_EQ(tl.arranged_from(), z2);
    const float y5 = y_of(z5), y2 = y_of(z2), y6 = y_of(z6), y3 = y_of(z3), yf = y_of(zf);
    EXPECT_LT(y5, y2);
    EXPECT_LT(y2, y6);
    EXPECT_LT(y6, y3);
    EXPECT_LT(y3, yf);
    EXPECT_LT(yf, y_of(zmain));  // unrelated tracks follow, in their process
    EXPECT_LT(y_of(zmain), y_of(z4));
    // Flow arrows anchor at the arranged rows.
    const auto anchors = tl.flow_anchors(G);
    ASSERT_EQ(anchors.size(), 2);
    EXPECT_NEAR(anchors[0].pos.y, y2, 0.05);
    EXPECT_NEAR(anchors[1].pos.y, y6, 0.05);

    // A snapshot: another selection keeps it.
    tl.select(zmain, false);
    settle();
    EXPECT_EQ(tl.arranged_tracks(), want);
    // A selection change before the searches finish cancels the request.
    tl.select(z6, false);
    tl.arrange_related();
    tl.select(z4, false);
    settle();
    EXPECT_FALSE(tl.arrange_pending());
    EXPECT_EQ(tl.arranged_tracks(), want);
    // Arranging again replaces it.
    tl.select(z6, false);
    tl.arrange_related();
    settle();
    const std::vector<uint32_t> want6 = {z5.track, z2.track, z6.track, z3.track, zf.track};
    EXPECT_EQ(tl.arranged_tracks(), want6);  // the same chain, now anchored at w6
    EXPECT_EQ(tl.arranged_from(), z6);
    tl.set_related_mask(1u << int(RelatedDirection::Following));
    tl.arrange_related();
    settle();
    const std::vector<uint32_t> fol6 = {z6.track, z3.track, zf.track};
    EXPECT_EQ(tl.arranged_tracks(), fol6);
    EXPECT_LT(y_of(z6), y_of(zmain));
    EXPECT_LT(y_of(zmain), y_of(z2));  // back in its process

    tl.clear_arrangement();
    settle();
    EXPECT_TRUE(tl.arranged_tracks().empty());
    EXPECT_LT(y_of(zmain), y_of(z2));
    EXPECT_LT(y_of(z2), y_of(z3));
    EXPECT_LT(y_of(z3), y_of(z6));
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: concurrent fibers are grouped by function and never share a row
TEST(ViewerUi, HeadlessUIConcurrentFibersAreGroupedByFunctionAndNeverShareARow) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // Two coroutine functions with 150 fibers each, all alive at the same time. The fiber names are cut off at 47
    // bytes (as the producer stores them); the lifetime zones carry the full signatures.
    const std::string fa = "async::Task<bool> Ui::PreviewTile::load(const std::string&)";
    const std::string fb = "async::Task<bool> Media::PreviewRenderer::renderTile(int)";
    constexpr uint64_t kPerGroup = 150;
    Builder b = r3_stream();
    b.str(2, fa);
    b.str(3, fb);
    b.loc(2, 2, 0, 0, 20, 0, 1);
    b.loc(3, 3, 0, 0, 30, 0, 1);
    for (uint64_t i = 0; i < 2 * kPerGroup; ++i) {
        const bool a = i < kPerGroup;
        b.track(0x1000 + i, P::TrackKind::Fiber, (a ? fa : fb).substr(0, 47), 0, 1, 10000 + i * 10);
    }
    size_t split = 0;
    for (uint64_t i = 0; i < 2 * kPerGroup; ++i) {
        if (i == kPerGroup) split = b.out.size();
        b.begin_events(0x1000 + i);
        b.zone(1, 0, i < kPerGroup ? 2 : 3, 0, 10000 + i * 10, 900000 + i * 10);
        b.end_events();
    }
    // The second group's zones in a later ingest slice (as on a loaded machine): its fibers were empty when they
    // were first packed, and the viewer takes their data in at its re-pack rate (frame() lays out at once).
    r3_feed(app, b, split);
    for (int i = 0; i < 3; ++i) frame(app);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    std::vector<ZoneRef> refs;
    for (uint64_t i = 0; i < 2 * kPerGroup; ++i) {
        const Track* t = m.find_track(0, 0x1000 + i);
        ASSERT_TRUE(t);
        ASSERT_FALSE(t->lanes().empty());
        const Zone& z = t->lanes()[0].at(ZoneLane::Pos{0, 0});
        refs.push_back(m.zone_at(t->index, z.begin + 1, 0));
        ASSERT_TRUE(refs.back().valid());
    }
    // Labels use the full name, not the cut-off track name.
    EXPECT_EQ(tl.track_label(refs.front().track), fa);
    EXPECT_EQ(tl.track_label(refs.back().track), fb);

    // 150 alive at once: both groups start collapsed (one header row each), so nothing of them is laid out.
    const float lane_h = std::round(ImGui::GetFontSize() + 6);
    EXPECT_LT(tl.content_height(), lane_h * 20);
    ImVec2 p;
    EXPECT_FALSE(tl.screen_pos_of(refs.front(), p));

    // Revealing a zone of a fiber expands its group: a row per fiber, no two concurrent fibers in the same row.
    tl.select(refs.front(), true);
    for (int i = 0; i < 3; ++i) frame(app);
    std::set<float> ys;
    for (uint64_t i = 0; i < kPerGroup; ++i) {
        ASSERT_TRUE(tl.screen_pos_of(refs[i], p));
        ys.insert(p.y);
    }
    EXPECT_EQ(ys.size(), kPerGroup);
    EXPECT_FALSE(tl.screen_pos_of(refs.back(), p));  // the other group stays collapsed
    EXPECT_GT(tl.content_height(), lane_h * float(kPerGroup));

    // Expanding every group (auto-open threshold above the peak): all 300 fibers in rows of their own.
    tl.settings.fiber_group_auto_open = 1000;
    for (int i = 0; i < 3; ++i) frame(app);
    ys.clear();
    for (const ZoneRef& r : refs) {
        ASSERT_TRUE(tl.screen_pos_of(r, p));
        ys.insert(p.y);
    }
    EXPECT_EQ(ys.size(), 2 * kPerGroup);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: a fiber slice and its fiber's zones mark each other
TEST(ViewerUi, HeadlessUIAFiberSliceAndItsFibersZonesMarkEachOther) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // Thread "main" runs fiber "conn" twice (slices at depth 1 inside "work"); on the fiber, "work" stays open across
    // the suspension (it overlaps both slices) and an inner zone runs in the first slice only.
    Builder b = r3_stream();
    b.track(0x1000, P::TrackKind::Fiber, "conn", 0, 1, 5000);
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 1000, 100000);
    b.fiber_slice(0x1000, 1, 10000, 20000);
    b.fiber_slice(0x1000, 1, 50000, 60000);
    b.end_events();
    b.begin_events(0x1000);
    b.zone(1, 1, 1, 0, 12000, 15000);
    b.zone(1, 0, 1, 0, 10000, 60000);
    b.end_events();
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    tl.settings.hide_idle_tracks = false;
    const Stream& s = m.stream(0);
    tl.zoom_to(s.to_timeline(0), s.to_timeline(110000), false);
    const Track* th = m.find_track(0, 1);
    const Track* fb = m.find_track(0, 0x1000);
    ASSERT_TRUE(th);
    ASSERT_TRUE(fb);
    const ZoneRef work = m.zone_at(th->index, 30000, 0), slice1 = m.zone_at(th->index, 15000, 1);
    const ZoneRef slice2 = m.zone_at(th->index, 55000, 1);
    const ZoneRef outer = m.zone_at(fb->index, 30000, 0), inner = m.zone_at(fb->index, 13000, 1);
    ASSERT_TRUE(work.valid());
    ASSERT_TRUE(slice1.valid());
    ASSERT_TRUE(slice2.valid());
    ASSERT_TRUE(outer.valid());
    ASSERT_TRUE(inner.valid());
    ASSERT_NE((m.resolve(slice1)->flags & zflags::FiberSlice), 0);
    const ImVec2 away(5, 5);
    auto marks_for = [&](const ZoneRef& sel) {
        tl.select(sel, false);
        frame(app, &away);
        frame(app, &away);
        return std::pair<uint32_t, uint32_t>(tl.stats().fiber_marks, tl.stats().fiber_links);
    };
    // A slice: one band on the fiber's rows, joined to the slice.
    EXPECT_EQ(marks_for(slice1), (std::pair<uint32_t, uint32_t>(1, 1)));
    // The fiber zone open across the suspension: both slices; the inner zone: only the slice it ran in.
    EXPECT_EQ(marks_for(outer), (std::pair<uint32_t, uint32_t>(2, 2)));
    EXPECT_EQ(marks_for(inner), (std::pair<uint32_t, uint32_t>(1, 1)));
    // A thread zone that is no slice: nothing.
    EXPECT_EQ(marks_for(work), (std::pair<uint32_t, uint32_t>(0, 0)));
    // Hovering a slice marks its fiber as well (the selection stays on "work").
    ImVec2 p;
    ASSERT_TRUE(tl.screen_pos_of(slice2, p));
    frame(app, &p);
    frame(app, &p);
    EXPECT_EQ(tl.stats().fiber_marks, 1);
    EXPECT_TRUE(tl.highlight_animating());
    // ... and its fiber's row label (from the next frame on: labels are drawn before the hover is known).
    EXPECT_EQ(tl.linked_fiber(), fb->index);
    // Nothing hovered: the selection decides; a thread zone links no fiber, a selected slice its fiber.
    frame(app, &away);
    frame(app, &away);
    EXPECT_EQ(tl.linked_fiber(), kNone);
    marks_for(slice1);
    EXPECT_EQ(tl.linked_fiber(), fb->index);
    // Go to fiber / Go to thread slice (the zone menu, the Selection panel): from a slice to the fiber's outermost
    // zone in it, from a fiber zone to the slice it began in (the inner zone in the first one, the outer zone,
    // open across the suspension, also in the first).
    EXPECT_TRUE(tl.select_fiber_of_slice(slice2));
    EXPECT_EQ(tl.selected(), outer);
    EXPECT_FALSE(tl.select_fiber_of_slice(work));
    EXPECT_EQ(m.fiber_slice_at(fb->index, m.resolve(inner)->begin), slice1);
    EXPECT_EQ(m.fiber_slice_at(fb->index, m.resolve(outer)->begin), slice1);
    // The Selection panel of a fiber zone names the thread that ran it ("ran on").
    tl.select(inner, false);
    frame(app, &away);
    frame(app, &away);
    EXPECT_TRUE(draw_data_finite());
    // Slices hidden on the threads: a fiber zone has nothing drawn to mark.
    tl.settings.show_fiber_slices = false;
    EXPECT_EQ(marks_for(outer), (std::pair<uint32_t, uint32_t>(0, 0)));
    tl.settings.show_fiber_slices = true;
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: hiding thread names and fiber groups
TEST(ViewerUi, HeadlessUIHidingThreadNamesAndFiberGroups) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // Process 1: main, three threads named "worker", one "io"; fibers "conn 1".."conn 6" (group "conn #") and three
    // "upload" fibers. A flow goes from io to the first worker.
    const uint64_t F = P::make_flow_id(1, 51);
    Builder b = r3_stream();
    for (uint64_t t = 2; t <= 4; ++t) b.track(t, P::TrackKind::Thread, "worker", t);
    b.track(5, P::TrackKind::Thread, "io", 5);
    for (uint64_t i = 0; i < 6; ++i)
        b.track(0x100 + i, P::TrackKind::Fiber, "conn " + std::to_string(i + 1), 0, 1, 1000 + i * 1000);
    for (uint64_t i = 0; i < 3; ++i) b.track(0x200 + i, P::TrackKind::Fiber, "upload", 0, 1, 1000 + i * 1000);
    auto events = [&](uint64_t track, uint64_t tb, uint64_t te, const svkt::test::Flows& fl = {}) {
        b.begin_events(track);
        b.zone(1, 0, 1, 0, tb, te, fl);
        b.end_events();
    };
    events(1, 50, 20000);
    events(5, 100, 500, {{1, F}});
    events(2, 1000, 2000, {{3, F}});
    events(3, 1100, 2100);
    events(4, 1200, 2200);
    for (uint64_t i = 0; i < 6; ++i) events(0x100 + i, 1000 + i * 1000, 1500 + i * 1000);
    for (uint64_t i = 0; i < 3; ++i) events(0x200 + i, 1000 + i * 1000, 1500 + i * 1000);
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.settings.fiber_group_auto_open = 100;  // every fiber group expanded
    for (int i = 0; i < 3; ++i) frame(app);
    auto ref_on = [&](uint32_t stream, uint64_t id, int64_t t) {
        const Track* tr = m.find_track(stream, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    const ZoneRef zio = ref_on(0, 5, 200), zw2 = ref_on(0, 2, 1500), zw3 = ref_on(0, 3, 1500),
                  zconn = ref_on(0, 0x100, 1200), zup = ref_on(0, 0x200, 1200);
    auto shown = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p);
    };
    auto entry = [&](bool fiber, const std::string& name) -> const Timeline::FilterEntry* {
        for (const Timeline::FilterEntry& e : tl.filter_entries())
            if (e.fiber == fiber && e.name == name) return &e;
        return nullptr;
    };
    for (const ZoneRef& r : {zio, zw2, zw3, zconn, zup}) EXPECT_TRUE(shown(r));
    const float full_h = tl.content_height();

    // Known names: thread names (one entry per name) before fiber groups, each sorted by name.
    {
        const auto& es = tl.filter_entries();
        ASSERT_EQ(es.size(), 5);
        EXPECT_TRUE((!es[0].fiber && es[0].name == "io"));
        EXPECT_TRUE((!es[1].fiber && es[1].name == "main"));
        EXPECT_TRUE((!es[2].fiber && es[2].name == "worker" && es[2].tracks == 3 && es[2].processes == 1));
        EXPECT_TRUE((es[3].fiber && es[3].name == "conn #" && es[3].tracks == 6));
        EXPECT_TRUE((es[4].fiber && es[4].name == "upload" && es[4].tracks == 3));
        for (const auto& e : es) EXPECT_FALSE(e.hidden);
    }

    // Hiding a thread name hides every thread of that name (and the flow end on it); the rest stays.
    tl.set_name_hidden(false, "worker", true);
    for (int i = 0; i < 2; ++i) frame(app);
    EXPECT_FALSE(shown(zw2));
    EXPECT_FALSE(shown(zw3));
    EXPECT_TRUE(shown(zio));
    EXPECT_TRUE(shown(zconn));
    EXPECT_TRUE(tl.track_filtered(zw2.track));
    EXPECT_LT(tl.content_height(), full_h);
    ASSERT_TRUE(entry(false, "worker"));
    EXPECT_TRUE(entry(false, "worker")->hidden);
    EXPECT_EQ(tl.hidden_name_count(), 1);

    // Hiding a fiber group: its fibers are gone, the other group stays; all groups hidden: no fibers section.
    tl.set_name_hidden(true, "conn #", true);
    for (int i = 0; i < 2; ++i) frame(app);
    EXPECT_FALSE(shown(zconn));
    EXPECT_TRUE(shown(zup));
    tl.set_name_hidden(true, "upload", true);
    for (int i = 0; i < 2; ++i) frame(app);
    EXPECT_FALSE(shown(zup));
    EXPECT_EQ(tl.hidden_name_count(), 3);
    const float hidden_h = tl.content_height();

    // A second process with another "worker" thread: hidden as it arrives; the entry counts both processes.
    {
        Builder b2 = r3_stream(6);
        b2.track(2, P::TrackKind::Thread, "worker", 2);
        b2.begin_events(2);
        b2.zone(1, 0, 1, 0, 3000, 4000);
        b2.end_events();
        r3_feed(app, b2);
    }
    for (int i = 0; i < 3; ++i) frame(app);
    ASSERT_EQ(m.streams().size(), 2);
    const ZoneRef zw_other = ref_on(1, 2, 3500);
    EXPECT_FALSE(shown(zw_other));
    ASSERT_TRUE(entry(false, "worker"));
    EXPECT_EQ(entry(false, "worker")->tracks, 4);
    EXPECT_EQ(entry(false, "worker")->processes, 2);

    // Arranging related tracks leaves hidden ones out: io -> worker 2, worker hidden.
    tl.select(zio, false);
    tl.arrange_related();
    for (int i = 0; i < 100 && tl.related_busy(); ++i) frame(app);
    for (int i = 0; i < 2; ++i) frame(app);
    EXPECT_EQ(tl.arranged_tracks().size(), 2);  // (both are arranged; the hidden one is not laid out)
    EXPECT_TRUE(shown(zio));
    EXPECT_FALSE(shown(zw2));
    tl.clear_arrangement();

    // Revealing a zone on a hidden track (Find, related list) shows its name again.
    tl.select(zw2, true);
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_TRUE(shown(zw2));
    EXPECT_TRUE(shown(zw_other));
    EXPECT_FALSE(tl.name_hidden(false, "worker"));
    EXPECT_EQ(tl.hidden_name_count(), 2);

    // Show all: everything is back.
    tl.show_all_names();
    for (int i = 0; i < 2; ++i) frame(app);
    for (const ZoneRef& r : {zio, zw2, zw3, zconn, zup, zw_other}) EXPECT_TRUE(shown(r));
    EXPECT_GT(tl.content_height(), hidden_h);
    EXPECT_EQ(tl.hidden_name_count(), 0);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: hide idle tracks lays out only what is in view, keeping the scroll anchored
TEST(ViewerUi, HeadlessUIHideIdleTracksLaysOutOnlyWhatIsInViewKeepingTheScrollAnchored) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // Thread i (track 2 + i, 60 of them): a zone at [i * 1000, i * 1000 + 500]; threads 30 and up also one at
    // [100000, 100500]. Track 100: three nested zones at [1000, 1500], one depth-0 zone at [5000, 6000]. Fibers: group
    // "conn #" (conn 1 at [1000, 1500] and conn 3 at [1200, 1400] need two packed rows, conn 2 at [8000, 8500] goes
    // into one of them), group "late" ([8000, 9000]).
    Builder b = r3_stream();
    constexpr uint64_t kThreads = 60;
    for (uint64_t i = 0; i < kThreads; ++i) b.track(2 + i, P::TrackKind::Thread, "w" + std::to_string(i), 2 + i);
    b.track(100, P::TrackKind::Thread, "deep", 100);
    b.track(0x200, P::TrackKind::Fiber, "conn 1", 0, 1, 1000);
    b.track(0x201, P::TrackKind::Fiber, "conn 2", 0, 1, 8000);
    b.track(0x202, P::TrackKind::Fiber, "conn 3", 0, 1, 1200);
    b.track(0x300, P::TrackKind::Fiber, "late", 0, 1, 8000);
    for (uint64_t i = 0; i < kThreads; ++i) {
        b.begin_events(2 + i);
        b.zone(1, 0, 1, 0, i * 1000, i * 1000 + 500);
        if (i >= 30) b.zone(1, 0, 1, 0, 100000, 100500);
        b.end_events();
    }
    b.begin_events(100);
    b.zone(1, 0, 1, 0, 1000, 1500);
    b.zone(1, 1, 1, 0, 1100, 1400);
    b.zone(1, 2, 1, 0, 1200, 1300);
    b.zone(1, 0, 1, 0, 5000, 6000);
    b.zone(1, 0, 1, 0, 3000, 3100, {}, {}, P::flags::CrossContext);  // -> an overflow row
    b.end_events();
    auto fiber_zone = [&](uint64_t id, uint64_t tb, uint64_t te) {
        b.begin_events(id);
        b.zone(1, 0, 1, 0, tb, te);
        b.end_events();
    };
    fiber_zone(0x200, 1000, 1500);
    fiber_zone(0x201, 8000, 8500);
    fiber_zone(0x202, 1200, 1400);
    fiber_zone(0x300, 8000, 9000);
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    tl.settings.fiber_group_auto_open = 100;
    ASSERT_TRUE(tl.settings.hide_idle_tracks);  // the default
    auto ref_on = [&](uint64_t id, int64_t t, int depth = 0) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, static_cast<uint16_t>(depth));
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto shown = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p);
    };
    auto view = [&](int64_t a, int64_t e) {
        const Stream& s = m.stream(0);
        tl.zoom_to(s.to_timeline(a), s.to_timeline(e), false);
        for (int i = 0; i < 3; ++i) frame(app);
    };
    const ZoneRef w1 = ref_on(3, 1200), w5 = ref_on(7, 5200), deep0 = ref_on(100, 1200, 0),
                  deep2 = ref_on(100, 1250, 2), deep_late = ref_on(100, 5500, 0), conn1 = ref_on(0x200, 1200),
                  conn2 = ref_on(0x201, 8200), conn3 = ref_on(0x202, 1300), late = ref_on(0x300, 8200);

    // [900, 1600]: w1, the deep track with all three rows, both conn rows; w5 and the "late" group are idle.
    view(900, 1600);
    EXPECT_TRUE(shown(w1));
    EXPECT_FALSE(shown(w5));
    EXPECT_TRUE(shown(deep0));
    EXPECT_TRUE(shown(deep2));
    EXPECT_TRUE(shown(conn1));
    EXPECT_TRUE(shown(conn3));
    EXPECT_TRUE(shown(conn2));  // (its row is laid out for conn 1 or conn 3)
    EXPECT_FALSE(shown(late));
    const float h_early = tl.content_height();

    // [4900, 6100]: w5 and the deep track with one row (its nested zones are out of view).
    view(4900, 6100);
    EXPECT_FALSE(shown(w1));
    EXPECT_TRUE(shown(w5));
    EXPECT_TRUE(shown(deep_late));
    EXPECT_FALSE(shown(deep2));
    EXPECT_FALSE(shown(conn1));
    // The selection's track stays when idle, with the selected zone's row.
    tl.select(w1, false);
    for (int i = 0; i < 2; ++i) frame(app);
    EXPECT_TRUE(shown(w1));
    tl.clear_selection();
    for (int i = 0; i < 2; ++i) frame(app);
    EXPECT_FALSE(shown(w1));
    // The selection's track is compacted to the view like the others (no block of empty depth rows under it), but
    // keeps the row of the selected zone (and the rows above it): a depth row, or the overflow rows.
    {
        const float lane_h = std::round(ImGui::GetFontSize() + 6);
        const float h_none = tl.content_height();
        const Track* deep = m.find_track(0, 100);
        ASSERT_TRUE(deep);
        const ZoneRef deep_over{deep->index, -1, 3000};
        ASSERT_TRUE(m.resolve(deep_over));
        EXPECT_FALSE(shown(deep_over));
        tl.select(deep_late, false);
        for (int i = 0; i < 2; ++i) frame(app);
        EXPECT_TRUE(shown(deep_late));
        EXPECT_FALSE(shown(deep2));
        EXPECT_FALSE(shown(deep_over));
        EXPECT_EQ(tl.content_height(), h_none);
        tl.select(deep2, false);  // out of view, at depth 2
        for (int i = 0; i < 2; ++i) frame(app);
        EXPECT_TRUE(shown(deep2));
        EXPECT_TRUE(shown(deep_late));
        EXPECT_EQ(tl.content_height(), h_none + 2 * lane_h);
        tl.select(deep_over, false);  // out of view, in an overflow row
        for (int i = 0; i < 2; ++i) frame(app);
        EXPECT_TRUE(shown(deep_over));
        EXPECT_FALSE(shown(deep2));
        EXPECT_EQ(tl.content_height(), h_none + lane_h);
        tl.clear_selection();
        for (int i = 0; i < 2; ++i) frame(app);
        EXPECT_EQ(tl.content_height(), h_none);
    }

    // [7900, 9100]: conn 2's row and the "late" group; the other conn row is gone.
    view(7900, 9100);
    EXPECT_TRUE(shown(conn2));
    EXPECT_TRUE(shown(late));
    EXPECT_NE(shown(conn1), shown(conn3));

    // Off: everything is laid out again.
    tl.settings.hide_idle_tracks = false;
    for (int i = 0; i < 3; ++i) frame(app);
    for (const ZoneRef& r : {w1, w5, deep0, deep2, conn1, conn2, conn3, late}) EXPECT_TRUE(shown(r));
    EXPECT_GT(tl.content_height(), h_early);
    tl.settings.hide_idle_tracks = true;

    // Scroll anchoring: with all 60 threads in view, scroll w40 into view, then narrow the view so that the 30
    // threads above it disappear: the tracks on screen keep their screen position.
    const ZoneRef b40 = ref_on(42, 100200);
    view(0, 101000);
    tl.select(b40, true);  // (reveal: scrolls its track into view)
    for (int i = 0; i < 3; ++i) frame(app);
    tl.clear_selection();
    for (int i = 0; i < 2; ++i) frame(app);
    ImVec2 before, after;
    ASSERT_TRUE(tl.screen_pos_of(b40, before));
    const float h_all = tl.content_height();
    view(99000, 101000);
    EXPECT_LT(tl.content_height(), h_all);
    ASSERT_TRUE(tl.screen_pos_of(b40, after));
    EXPECT_LT(std::fabs(after.y - before.y), 0.5f);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: hide idle tracks keeps the rows on screen still when the anchor track goes idle
TEST(ViewerUi, HeadlessUIHideIdleTracksKeepsTheRowsOnScreenStillWhenTheAnchorTrackGoesIdle) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // 120 threads, all with a zone at [100000, 100500] (view A); in view B ([150000, 300000]) only those with a zone
    // at [200000, 200500]: kept[i].
    constexpr uint64_t kThreads = 120;
    auto kept = [](uint64_t i) { return (i >= 20 && i < 35) || (i >= 45 && i < 110); };
    Builder b = r3_stream();
    for (uint64_t i = 0; i < kThreads; ++i) b.track(2 + i, P::TrackKind::Thread, "w" + std::to_string(i), 2 + i);
    for (uint64_t i = 0; i < kThreads; ++i) {
        b.begin_events(2 + i);
        b.zone(1, 0, 1, 0, 100000, 100500);
        if (kept(i)) b.zone(1, 0, 1, 0, 200000, 200500);
        b.end_events();
    }
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    ASSERT_TRUE(tl.settings.hide_idle_tracks);
    auto ref_on = [&](uint64_t i, int64_t t) {
        const Track* tr = m.find_track(0, 2 + i);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto view = [&](int64_t a, int64_t e) {
        const Stream& s = m.stream(0);
        tl.zoom_to(s.to_timeline(a), s.to_timeline(e), false);
        for (int i = 0; i < 3; ++i) frame(app);
    };
    auto screen_y = [&](const ZoneRef& r) {
        ImVec2 p(0, -1e9f);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tl.screen_pos_of(r, p)));
        return p.y;
    };

    // A: the first track header on screen (and its neighbours) go idle together with tracks above the view: the
    // tracks that stay keep their screen position.
    view(0, 300000);
    tl.scroll_tracks_to(0);
    for (int i = 0; i < 2; ++i) frame(app);
    tl.scroll_tracks_to(screen_y(ref_on(40, 100000)) - screen_y(ref_on(0, 100000)));
    for (int i = 0; i < 2; ++i) frame(app);
    const ZoneRef w50a = ref_on(50, 100000), w50b = ref_on(50, 200000);
    const float y_a = screen_y(w50a);
    view(150000, 300000);
    const float y_b = screen_y(w50b);
    EXPECT_LT(std::fabs(y_b - y_a), 0.5f);

    // B: scrolled to the bottom, tracks below the ones in view go idle: the rows in view stay where they are
    // (instead of the scroll being clamped to the shorter content, which moves everything down).
    view(0, 300000);
    tl.scroll_tracks_to(1e9f);
    for (int i = 0; i < 3; ++i) frame(app);
    const float y_c = screen_y(ref_on(105, 100000));
    view(150000, 300000);
    const float y_d = screen_y(ref_on(105, 200000));
    EXPECT_LT(std::fabs(y_d - y_c), 0.5f);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: hide idle tracks: the rows under the mouse stay under it while dragging the view
TEST(ViewerUi, HeadlessUIHideIdleTracksTheRowsUnderTheMouseStayUnderItWhileDraggingTheView) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // As above, with a track between the top of the view and the mouse going idle too (w43).
    constexpr uint64_t kThreads = 120;
    auto kept = [](uint64_t i) { return (i >= 20 && i < 35) || i == 42 || (i >= 44 && i < 110); };
    Builder b = r3_stream();
    for (uint64_t i = 0; i < kThreads; ++i) b.track(2 + i, P::TrackKind::Thread, "w" + std::to_string(i), 2 + i);
    for (uint64_t i = 0; i < kThreads; ++i) {
        b.begin_events(2 + i);
        b.zone(1, 0, 1, 0, 100000, 100500);
        if (kept(i)) b.zone(1, 0, 1, 0, 200000, 200500);
        b.end_events();
    }
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    auto ref_on = [&](uint64_t i, int64_t t) {
        const Track* tr = m.find_track(0, 2 + i);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto pos = [&](const ZoneRef& r) {
        ImVec2 p(0, -1e9f);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tl.screen_pos_of(r, p)));
        return p;
    };
    const Stream& s = m.stream(0);
    tl.settings.idle_linger_s = 0;  // (rows go idle during the drag at once)
    tl.zoom_to(s.to_timeline(0), s.to_timeline(300000), false);
    for (int i = 0; i < 3; ++i) frame(app);
    tl.scroll_tracks_to(pos(ref_on(40, 100000)).y - pos(ref_on(0, 100000)).y);
    for (int i = 0; i < 2; ++i) frame(app);
    // Grab w45's later zone and drag the view left until the zones at 100000 are out of it: w0 .. w19, w35 .. w41
    // (the top of the view) and w43 (between it and the mouse) go idle. Before, the drag set the scroll from where
    // it started and undid the scroll anchoring on every layout change.
    const ZoneRef w45 = ref_on(45, 200000);
    const ImVec2 p0 = pos(w45);
    ImVec2 p = p0;
    frame(app, &p);
    ASSERT_EQ(tl.hover().kind, Hover::Kind::Zone);  // (on screen)
    frame(app, &p, 0);
    const float dx = pos(ref_on(45, 100000)).x - p0.x - 200;  // (the zone at 100000 ends 200 px left of the view)
    // (Each frame lays out the rows anew, as it does on a fast machine: with the rebuild throttled while the view
    // pans, w43 could still be laid out at the end.)
    for (int i = 1; i <= 10; ++i) {
        p = ImVec2(p0.x + dx * float(i) / 10, p0.y);
        frame(app, &p);
    }
    frame(app, &p, 0, true);
    for (int i = 0; i < 2; ++i) frame(app, &p);
    EXPECT_FALSE(tl.screen_pos_of(ref_on(43, 100000), p));  // (gone)
    const ImVec2 p1 = pos(w45);
    EXPECT_LT(std::fabs(p1.x - (p0.x + dx)), 2.0f);
    EXPECT_LT(std::fabs(p1.y - p0.y), 0.5f);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: hide idle tracks: rows going idle while panning linger; a jump lays out the view at once
TEST(ViewerUi, HeadlessUIHideIdleTracksRowsGoingIdleWhilePanningLingerAJumpLaysOutTheViewAtOnce) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // View A [50000, 150000], view B [150000, 250000]. w0: a zone in A; w1: in A and B; w2: in B. "deep": depth 0
    // and 1 in A, depth 0 in B. Fibers (group "conn #"): conn 1 and conn 2 overlap in A (two packed rows), conn 3 in
    // B (in conn 1's row).
    Builder b = r3_stream();
    for (uint64_t i = 0; i < 3; ++i) b.track(2 + i, P::TrackKind::Thread, "w" + std::to_string(i), 2 + i);
    b.track(10, P::TrackKind::Thread, "deep", 10);
    b.track(0x200, P::TrackKind::Fiber, "conn 1", 0, 1, 100000);
    b.track(0x201, P::TrackKind::Fiber, "conn 2", 0, 1, 100100);
    b.track(0x202, P::TrackKind::Fiber, "conn 3", 0, 1, 200000);
    auto zones = [&](uint64_t id, std::initializer_list<std::pair<int64_t, int>> zs) {
        b.begin_events(id);
        for (const auto& [t, depth] : zs)
            b.zone(1, uint16_t(depth), 1, 0, uint64_t(t + 100 * depth), uint64_t(t + 500 - 100 * depth));
        b.end_events();
    };
    zones(2, {{100000, 0}});
    zones(3, {{100000, 0}, {200000, 0}});
    zones(4, {{200000, 0}});
    zones(10, {{100000, 0}, {100000, 1}, {200000, 0}});
    zones(0x200, {{100000, 0}});
    zones(0x201, {{100000, 0}});
    zones(0x202, {{200000, 0}});
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    tl.settings.fiber_group_auto_open = 100;
    tl.settings.idle_linger_s = 1.0f;
    const Stream& s = m.stream(0);
    auto ref_on = [&](uint64_t id, int64_t t, int depth = 0) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t + 250, static_cast<uint16_t>(depth));
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto shown = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p);
    };
    auto settle = [&] {
        // (Both frames lay out the rows: the linger state, started over by the first after a jump, would otherwise
        // miss what the second saw in view.)
        for (int i = 0; i < 2; ++i) frame(app);
    };
    // Panning moves the view continuously (as dragging, the wheel and the keys do): no jump.
    auto pan_to = [&](int64_t t0) {
        tl.pan_px(double(tl.view_begin() - s.to_timeline(t0)) / tl.ns_per_px());
        settle();
    };
    const ZoneRef w0 = ref_on(2, 100000), w1 = ref_on(3, 200000), w2 = ref_on(4, 200000), deep1 = ref_on(10, 100000, 1),
                  conn2 = ref_on(0x201, 100000), conn3 = ref_on(0x202, 200000);

    tl.zoom_to(s.to_timeline(50000), s.to_timeline(150000), false);
    settle();
    EXPECT_TRUE(shown(w0));
    EXPECT_TRUE(shown(deep1));
    EXPECT_TRUE(shown(conn2));
    EXPECT_FALSE(shown(w2));
    EXPECT_EQ(shown(conn3), shown(ref_on(0x200, 100000)));  // (one row for both)

    // Panned to B: w2 is laid out at once; w0, the deep track's second row and conn 2's row stay for now.
    pan_to(150000);
    EXPECT_EQ(tl.view_begin(), s.to_timeline(150000));
    EXPECT_TRUE(shown(w1));
    EXPECT_TRUE(shown(w2));
    EXPECT_TRUE(shown(conn3));
    EXPECT_TRUE(shown(w0));
    EXPECT_TRUE(shown(deep1));
    EXPECT_TRUE(shown(conn2));
    // Back and forth: nothing flickers out (w0's time starts over while A is in view).
    pan_to(50000);
    EXPECT_TRUE(shown(w0));
    EXPECT_TRUE(shown(w2));
    pan_to(150000);
    EXPECT_TRUE(shown(w0));
    EXPECT_TRUE(shown(deep1));
    // Once the linger time has passed (the view standing still), only what is in view is laid out.
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    settle();
    EXPECT_FALSE(shown(w0));
    EXPECT_FALSE(shown(deep1));
    EXPECT_FALSE(shown(conn2));
    EXPECT_TRUE(shown(w1));
    EXPECT_TRUE(shown(w2));
    EXPECT_TRUE(shown(conn3));

    // A jump (zoom_to: fit, zoom to range or zone) lays out the new view at once.
    pan_to(50000);
    EXPECT_TRUE(shown(w0));
    EXPECT_TRUE(shown(w2));  // (lingering)
    tl.zoom_to(s.to_timeline(50000), s.to_timeline(150000), false);
    settle();
    EXPECT_FALSE(shown(w2));
    // 0: idle rows go at once while panning too.
    tl.settings.idle_linger_s = 0;
    pan_to(150000);
    EXPECT_FALSE(shown(w0));
    EXPECT_FALSE(shown(deep1));
    EXPECT_TRUE(shown(w2));
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: zoom to zone scrolls the zone's row into view
TEST(ViewerUi, HeadlessUIZoomToZoneScrollsTheZonesRowIntoView) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // Track "deep" first: 60 nested zones at [1000, 2000] (taller than the window). Then 40 threads, thread i with a
    // zone at [i * 100, i * 100 + 50].
    Builder b = r3_stream();
    constexpr uint64_t kThreads = 40, kDepth = 60;
    b.track(1, P::TrackKind::Thread, "deep", 1);
    for (uint64_t i = 0; i < kThreads; ++i) b.track(2 + i, P::TrackKind::Thread, "w" + std::to_string(i), 2 + i);
    b.begin_events(1);
    for (uint64_t d = 0; d < kDepth; ++d) b.zone(1, static_cast<uint16_t>(d), 1, 0, 1000 + d * 5, 2000 - d * 5);
    b.end_events();
    for (uint64_t i = 0; i < kThreads; ++i) {
        b.begin_events(2 + i);
        b.zone(1, 0, 1, 0, i * 100, i * 100 + 50);
        b.end_events();
    }
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    tl.settings.hide_idle_tracks = false;  // (a fixed layout: every row of every track)
    auto ref_on = [&](uint64_t id, int64_t t, int depth = 0) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, static_cast<uint16_t>(depth));
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto on_screen = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p) && p.y >= tl.tracks_view_top() && p.y <= tl.tracks_view_bottom();
    };
    auto settle = [&] {
        for (int i = 0; i < 3 || (tl.animating() && i < 400); ++i) frame(app);
        EXPECT_FALSE(tl.animating());
    };
    const Stream& s = m.stream(0);
    tl.zoom_to(s.to_timeline(0), s.to_timeline(4100), false);
    settle();
    const ZoneRef top = ref_on(1, 1500, 0), bottom = ref_on(1, 1500, int(kDepth) - 1), last = ref_on(2 + 39, 3925);
    ASSERT_GT(tl.content_height(), 2 * (tl.tracks_view_bottom() - tl.tracks_view_top()));
    EXPECT_TRUE(on_screen(top));
    EXPECT_FALSE(on_screen(bottom));  // the track header is on screen, its deepest row is not
    EXPECT_FALSE(on_screen(last));

    // The rows' scrollbar, in the column right of the tracks: dragged to its bottom it shows the last track, the
    // wheel over it scrolls the rows.
    {
        const float bar_x = tl.area_left() + tl.area_width() + ImGui::GetStyle().ScrollbarSize * 0.5f;
        const ImVec2 grab(bar_x, tl.tracks_view_top() + 5), end(bar_x, tl.tracks_view_bottom() + 40);
        frame(app, &grab);
        frame(app, &grab, 0, false);
        for (int k = 1; k <= 4; ++k) {
            const ImVec2 p(bar_x, grab.y + (end.y - grab.y) * float(k) / 4);
            frame(app, &p);
        }
        frame(app, &end, 0, true);
        settle();
        EXPECT_TRUE(on_screen(last));
        EXPECT_FALSE(on_screen(top));
        frame(app, &grab);
        ImGui::GetIO().AddMouseWheelEvent(0, 1000);
        frame(app, &grab);
        settle();
        EXPECT_TRUE(on_screen(top));
        EXPECT_FALSE(on_screen(last));
    }

    // Deepest row of a track whose header is on screen.
    tl.zoom_to_zone(bottom, true);
    settle();
    EXPECT_TRUE(on_screen(bottom));
    // A zone on the last track, far below.
    tl.zoom_to_zone(last, true);
    settle();
    EXPECT_TRUE(on_screen(last));
    EXPECT_FALSE(on_screen(top));
    // And back up, without animation.
    tl.zoom_to_zone(top, false);
    settle();
    EXPECT_TRUE(on_screen(top));
    // A zone already on screen does not scroll.
    ImVec2 before, after;
    ASSERT_TRUE(tl.screen_pos_of(top, before));
    tl.zoom_to_zone(ref_on(1, 1500, 3), true);
    settle();
    ASSERT_TRUE(tl.screen_pos_of(top, after));
    EXPECT_EQ(after.y, before.y);

    // Rows at the edges of the view: the first / last fully visible row does not scroll; its neighbour across the
    // edge, when the edge cuts it, moves by less than a row and is then fully visible.
    auto row_y = [&](int d) {
        ImVec2 p;
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tl.screen_pos_of(ref_on(1, 1500, d), p)));
        return p.y;
    };
    const float lane_h = row_y(1) - row_y(0), half = lane_h * 0.5f;
    // (Rows under the sticky process header at the top count as hidden.)
    auto view_top = [&] { return tl.tracks_view_top() + tl.sticky_header_height(); };
    auto fully_visible = [&](int d) {
        const float y = row_y(d);
        return y - half >= view_top() - 1 && y + half <= tl.tracks_view_bottom() + 1;
    };
    int cut_rows = 0;
    auto check_edge = [&](int inside, int outside) {
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(fully_visible(inside)));
        float y0 = row_y(inside);
        tl.zoom_to_zone(ref_on(1, 1500, inside), true);
        settle();
        EXPECT_EQ(row_y(inside), y0);
        y0 = row_y(outside);
        const bool cut = y0 + half > view_top() + 2 && y0 - half < tl.tracks_view_bottom() - 2;
        SVKT_THROW_ON_FAILURE(EXPECT_FALSE(fully_visible(outside)));
        tl.zoom_to_zone(ref_on(1, 1500, outside), true);
        settle();
        EXPECT_TRUE(fully_visible(outside));
        if (cut) {
            EXPECT_LT(std::fabs(row_y(outside) - y0), lane_h);
            ++cut_rows;
        }
    };
    // Bottom edge: the view is at the top, the rows of "deep" run out of it at the bottom.
    int last_full = 0;
    while (last_full + 1 < int(kDepth) && fully_visible(last_full + 1)) ++last_full;
    ASSERT_LT(last_full + 1, int(kDepth));
    check_edge(last_full, last_full + 1);
    // Top edge: with the deepest row in view the header of "deep" is above the view.
    tl.zoom_to_zone(bottom, true);
    settle();
    int first_full = int(kDepth) - 1;
    while (first_full > 0 && fully_visible(first_full - 1)) --first_full;
    ASSERT_GT(first_full, 0);
    check_edge(first_full, first_full - 1);
    EXPECT_GT(cut_rows, 0);  // (at least one of the two edges cuts a row in this window size)
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: zoom to zone reveals a track that the layout did not show yet
TEST(ViewerUi, HeadlessUIZoomToZoneRevealsATrackThatTheLayoutDidNotShowYet) {
    // With hide_idle_tracks the rows depend on the view, and a layout costing more than 1 ms is rebuilt at a limited
    // rate (Timeline::build_layout): the reveal must not be spent on the rows of the view before the zoom. (On a
    // machine where this layout takes less than 1 ms the test passes without exercising that.) The frames after the
    // zoom keep the viewer's rebuild rate (frame_throttled): what is tested is that the reveal lays out by itself.
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // Track "far" has a zone at [900000, 900100]; 30000 threads have one at [1000, 1100].
    Builder b = r3_stream();
    constexpr uint64_t kThreads = 30000;
    b.track(1, P::TrackKind::Thread, "far", 1);
    for (uint64_t i = 0; i < kThreads; ++i) b.track(2 + i, P::TrackKind::Thread, "w" + std::to_string(i), 2 + i);
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 900000, 900100);
    b.end_events();
    for (uint64_t i = 0; i < kThreads; ++i) {
        b.begin_events(2 + i);
        b.zone(1, 0, 1, 0, 1000, 1100);
        b.end_events();
    }
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    ASSERT_TRUE(tl.settings.hide_idle_tracks);  // the default
    const Stream& s = m.stream(0);
    tl.zoom_to(s.to_timeline(899000), s.to_timeline(901000), false);
    for (int i = 0; i < 3; ++i) frame(app);
    const Track* tr = m.find_track(0, 2 + kThreads - 1);
    ASSERT_TRUE(tr);
    const ZoneRef last = m.zone_at(tr->index, 1050, 0);
    ASSERT_TRUE(last.valid());
    ImVec2 p;
    EXPECT_FALSE(tl.screen_pos_of(last, p));  // idle in this view: not laid out
    tl.zoom_to_zone(last, false);
    for (int i = 0; i < 2; ++i) frame_throttled(app);
    ASSERT_TRUE(tl.screen_pos_of(last, p));
    EXPECT_GE(p.y, tl.tracks_view_top());
    EXPECT_LE(p.y, tl.tracks_view_bottom());
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: focus on the arranged tracks hides everything else
TEST(ViewerUi, HeadlessUIFocusOnTheArrangedTracksHidesEverythingElse) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // w5 -> w2 -> w6 -> w3 -> fiber; main and w4 unrelated.
    const uint64_t F = P::make_flow_id(1, 61), G = P::make_flow_id(1, 62), H = P::make_flow_id(1, 63),
                   K = P::make_flow_id(1, 64);
    Builder b = r3_stream();
    for (uint64_t t = 2; t <= 6; ++t) b.track(t, P::TrackKind::Thread, "w" + std::to_string(t), t);
    b.track(0x100, P::TrackKind::Fiber, "coro", 0, 1, 7000);
    auto events = [&](uint64_t track, uint64_t tb, uint64_t te, const svkt::test::Flows& fl) {
        b.begin_events(track);
        b.zone(1, 0, 1, 0, tb, te, fl);
        b.end_events();
    };
    events(1, 50, 9000, {});
    events(4, 60, 9000, {});
    events(5, 100, 500, {{1, F}});
    events(2, 1000, 2000, {{3, F}, {1, G}});
    events(6, 3000, 4000, {{3, G}, {1, H}});
    events(3, 5000, 6000, {{3, H}, {1, K}});
    events(0x100, 7000, 8000, {{3, K}});
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    auto ref_on = [&](uint64_t id, int64_t t) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto shown = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p);
    };
    const ZoneRef zmain = ref_on(1, 60), z4 = ref_on(4, 70), z5 = ref_on(5, 200), z2 = ref_on(2, 1500),
                  z6 = ref_on(6, 3500), z3 = ref_on(3, 5500), zf = ref_on(0x100, 7500);
    const std::vector<ZoneRef> chain = {z5, z2, z6, z3, zf};
    auto settle = [&] {
        for (int i = 0; i < 100 && tl.related_busy(); ++i) frame(app);
        for (int i = 0; i < 3; ++i) frame(app);
    };

    // Focus without an arrangement changes nothing.
    tl.set_arrange_focus(true);
    settle();
    EXPECT_FALSE(tl.focus_active());
    EXPECT_TRUE(shown(zmain));
    const float h_all = tl.content_height();

    // Arranging with focus on: only the chain's five tracks are laid out, the flow arrows between them still drawn.
    tl.select(z2, false);
    tl.arrange_related();
    settle();
    ASSERT_EQ(tl.arranged_tracks().size(), chain.size());
    EXPECT_TRUE(tl.focus_active());
    for (const ZoneRef& r : chain) EXPECT_TRUE(shown(r));
    EXPECT_FALSE(shown(zmain));
    EXPECT_FALSE(shown(z4));
    EXPECT_LT(tl.content_height(), h_all);
    EXPECT_EQ(tl.flow_anchors(F).size(), 2);

    // Off and on again.
    tl.set_arrange_focus(false);
    settle();
    EXPECT_TRUE(shown(zmain));
    EXPECT_TRUE(shown(z2));
    tl.set_arrange_focus(true);
    settle();
    EXPECT_FALSE(shown(zmain));

    // Revealing a zone outside the arrangement (Find, related list) leaves the focus.
    tl.select(z4, true);
    settle();
    EXPECT_FALSE(tl.arrange_focus());
    EXPECT_TRUE(shown(z4));
    EXPECT_TRUE(shown(zmain));

    // Sticky: clearing keeps the choice, the next arrangement is focused at once.
    tl.set_arrange_focus(true);
    tl.clear_arrangement();
    settle();
    EXPECT_TRUE(tl.arrange_focus());
    EXPECT_FALSE(tl.focus_active());
    EXPECT_TRUE(shown(zmain));
    tl.select(z6, false);
    tl.arrange_related();
    settle();
    EXPECT_TRUE(tl.focus_active());
    EXPECT_FALSE(shown(zmain));
    EXPECT_TRUE(shown(z6));
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: arranging keeps the tracks a flow passes outside any zone
TEST(ViewerUi, HeadlessUIArrangingKeepsTheTracksAFlowPassesOutsideAnyZone) {
    // A coroutine started from an event loop: the flow begins on a thread that has no zone open at that moment, and
    // a later hop passes another thread the same way. Those tracks hold no related zone, but the arrows end there.
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // w5 (F begins at 900, outside any zone) -> w2 [1000, 2000] -> main (G step at 1500, outside any zone) -> w2.
    // main and w5 have zones elsewhere, w4 is unrelated.
    const uint64_t F = P::make_flow_id(1, 81), G = P::make_flow_id(1, 82);
    Builder b = r3_stream();
    for (uint64_t t : {2, 4, 5}) b.track(t, P::TrackKind::Thread, "w" + std::to_string(t), t);
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 50, 300);
    b.flow(2, G, 1500);
    b.end_events();
    b.begin_events(5);
    b.flow(1, F, 900);
    b.zone(1, 0, 1, 0, 5000, 6000);
    b.end_events();
    b.begin_events(2);
    b.zone(1, 0, 1, 0, 1000, 2000, {{3, F}, {1, G}, {3, G}});
    b.end_events();
    b.begin_events(4);
    b.zone(1, 0, 1, 0, 60, 9000);
    b.end_events();
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    auto track = [&](uint64_t id) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        return tr->index;
    };
    const uint32_t tmain = track(1), t2 = track(2), t5 = track(5);
    const ZoneRef z2 = m.zone_at(t2, 1500, 0);
    ASSERT_TRUE(z2.valid());
    auto settle = [&] {
        for (int i = 0; i < 100 && tl.related_busy(); ++i) frame(app);
        for (int i = 0; i < 5; ++i) frame(app);
    };
    auto arranged = [&](unsigned mask) {
        tl.set_related_mask(mask);
        tl.arrange_related();
        settle();
        return tl.arranged_tracks();
    };
    tl.fit_all(false);
    tl.select(z2, false);
    tl.set_arrange_focus(true);
    // In flow order: the point on w5 before the selection, the one on main after its begin.
    EXPECT_EQ(arranged(0), (std::vector<uint32_t>{t5, t2, tmain}));
    ASSERT_TRUE(tl.focus_active());
    // Only these: both arrows are still drawn, each with both ends laid out.
    EXPECT_EQ(tl.flow_anchors(F).size(), 2);
    EXPECT_EQ(tl.flow_anchors(G).size(), 3);
    // One direction: only the points on that side of the selection.
    EXPECT_EQ(arranged(1u << int(RelatedDirection::Preceding)), (std::vector<uint32_t>{t5, t2, tmain}));
    EXPECT_EQ(arranged(1u << int(RelatedDirection::Following)), (std::vector<uint32_t>{t2, tmain}));
    EXPECT_EQ(tl.flow_anchors(F).size(), 1);  // (w5 is not laid out now)
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: flow point names next to the points (N) and in the Flows list
TEST(ViewerUi, HeadlessUIFlowPointNamesNextToThePointsNAndInTheFlowsList) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // main [1000, 2000] begins F in its flows block (no name); w2 records a "wake" step outside any zone; the flow
    // ends as "resume" in w3 [3000, 4000]. G has two named points that the selection does not touch.
    const uint64_t F = P::make_flow_id(1, 91), G = P::make_flow_id(1, 92);
    Builder b = r3_stream();
    b.str(10, "wake");
    b.str(11, "resume");
    for (uint64_t t : {2, 3}) b.track(t, P::TrackKind::Thread, "w" + std::to_string(t), t);
    b.begin_events(1);
    b.zone(1, 0, 1, 0, 1000, 2000, {{1, F}});
    b.end_events();
    b.begin_events(2);
    b.flow(2, F, 2500, P::kFlowDepthInnermost, 10);
    b.zone(1, 0, 1, 0, 6000, 7000);
    b.flow(1, G, 6100, P::kFlowDepthInnermost, 10);
    b.flow(3, G, 6900, P::kFlowDepthInnermost, 11);
    b.end_events();
    b.begin_events(3);
    b.zone(1, 0, 1, 0, 3000, 4000);
    b.flow(3, F, 3500, P::kFlowDepthInnermost, 11);
    b.end_events();
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    const std::vector<ResolvedFlowPoint> chain = m.flow_chain(F);
    ASSERT_EQ(chain.size(), 3);
    EXPECT_EQ(chain[0].name, 0);
    EXPECT_EQ(m.str(chain[1].name), "wake");
    EXPECT_FALSE(chain[1].bound);
    EXPECT_EQ(m.str(chain[2].name), "resume");
    const Track* tm = m.find_track(0, 1);
    ASSERT_TRUE(tm);
    const ZoneRef zmain = m.zone_at(tm->index, 1500, 0);
    ASSERT_TRUE(zmain.valid());
    tl.fit_all(false);
    tl.select(zmain, false);
    app.show_tab(App::Tab::Selection);  // the Flows list draws the names too
    for (int i = 0; i < 5; ++i) frame(app);
    ASSERT_EQ(tl.stats().flows, 2);  // the selection's flow
    EXPECT_EQ(tl.stats().flow_labels, 0);
    // Off, but a flow hovered (here in a panel): its names are drawn, the selection's flow still has none.
    tl.hover_flow(G);
    frame(app);
    EXPECT_EQ(tl.stats().flow_labels, 2);
    frame(app);
    EXPECT_EQ(tl.stats().flow_labels, 0);
    // On: the two named points of the selection's flow; with all flows in view, G's two as well.
    key(app, ImGuiKey_N);
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_TRUE(tl.settings.flow_labels);
    EXPECT_EQ(tl.stats().flow_labels, 2);
    tl.settings.all_flows_in_view = true;
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_EQ(tl.stats().flow_labels, 4);
    key(app, ImGuiKey_N);
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_EQ(tl.stats().flow_labels, 0);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: the names that change the timeline when toggled (filter_relevance)
TEST(ViewerUi, HeadlessUITheNamesThatChangeTheTimelineWhenToggledFilterRelevance) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);  // (the sources panel with the names list is drawn every frame)
    // Process 1: main [50, 9000]; threads "a" [1000, 1500] -flow-> "c" [1200, 1400], "b" [5000, 5500]; fibers
    // "early" [1000, 1500] and "late" [8000, 9000]. Process 2: thread "d" [1000, 1500].
    const uint64_t F = P::make_flow_id(1, 71);
    Builder b = r3_stream();
    b.track(2, P::TrackKind::Thread, "a", 2);
    b.track(3, P::TrackKind::Thread, "b", 3);
    b.track(4, P::TrackKind::Thread, "c", 4);
    b.track(0x100, P::TrackKind::Fiber, "early", 0, 1, 1000);
    b.track(0x200, P::TrackKind::Fiber, "late", 0, 1, 8000);
    auto events = [](Builder& bb, uint64_t track, uint64_t tb, uint64_t te, const svkt::test::Flows& fl = {}) {
        bb.begin_events(track);
        bb.zone(1, 0, 1, 0, tb, te, fl);
        bb.end_events();
    };
    events(b, 1, 50, 9000);
    events(b, 2, 1000, 1500, {{1, F}});
    events(b, 3, 5000, 5500);
    events(b, 4, 1200, 1400, {{3, F}});
    events(b, 0x100, 1000, 1500);
    events(b, 0x200, 8000, 9000);
    r3_feed(app, b);
    Builder b2 = r3_stream(6);
    b2.track(2, P::TrackKind::Thread, "d", 2);
    events(b2, 2, 1000, 1500);
    r3_feed(app, b2);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    ASSERT_EQ(m.streams().size(), 2);
    ASSERT_TRUE(tl.settings.hide_idle_tracks);  // the default
    auto settle = [&] {
        for (int i = 0; i < 100 && tl.related_busy(); ++i) frame(app);
        for (int i = 0; i < 3; ++i) frame(app);
    };
    auto view = [&](int64_t a, int64_t e) {
        const Stream& s = m.stream(0);
        tl.zoom_to(s.to_timeline(a), s.to_timeline(e), false);
        settle();
    };
    // The relevant names, as "fiber:name" / "name", sorted like the entries.
    auto relevant = [&] {
        const std::vector<uint8_t> rel = tl.filter_relevance();
        const auto& es = tl.filter_entries();
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(rel.size(), es.size()));
        std::string out;
        for (size_t i = 0; i < es.size(); ++i)
            if (rel[i]) out += (out.empty() ? "" : " ") + std::string(es[i].fiber ? "fiber:" : "") + es[i].name;
        return out;
    };
    settle();
    ASSERT_EQ(tl.filter_entries().size(), 7);

    // Hide idle tracks: the names with something in the view.
    view(900, 1600);
    EXPECT_EQ(relevant(), "a c d main fiber:early");
    // Hidden names count by their tracks' use of the view (showing them would add a row).
    tl.set_name_hidden(false, "a", true);
    tl.set_name_hidden(false, "b", true);
    tl.set_name_hidden(true, "early", true);
    settle();
    EXPECT_EQ(relevant(), "a c d main fiber:early");
    tl.show_all_names();
    const uint64_t v = tl.filter_relevance_version();
    view(4900, 5600);
    EXPECT_EQ(relevant(), "b main");
    EXPECT_NE(tl.filter_relevance_version(), v);
    view(7900, 9100);
    EXPECT_EQ(relevant(), "main fiber:late");

    // A hidden process: its names change nothing.
    view(900, 1600);
    tl.set_stream_visible(1, false);
    settle();
    EXPECT_EQ(relevant(), "a c main fiber:early");
    tl.set_stream_visible(1, true);
    settle();

    // Without hide idle tracks every name counts.
    tl.settings.hide_idle_tracks = false;
    settle();
    EXPECT_EQ(relevant(), "a b c d main fiber:early fiber:late");

    // Only these: the arranged tracks (a, c), also when idle in the view.
    const Track* ta = m.find_track(0, 2);
    ASSERT_TRUE(ta);
    const ZoneRef za = m.zone_at(ta->index, 1200, 0);
    ASSERT_TRUE(za.valid());
    tl.select(za, false);
    tl.arrange_related();
    tl.set_arrange_focus(true);
    settle();
    ASSERT_TRUE(tl.focus_active());
    EXPECT_EQ(relevant(), "a c");
    tl.settings.hide_idle_tracks = true;
    view(4900, 5600);
    EXPECT_EQ(relevant(), "a c");
    tl.set_name_hidden(false, "c", true);  // a hidden arranged name still counts
    settle();
    EXPECT_EQ(relevant(), "a c");
    // Focus off: the arranged tracks stay (also when idle), the rest follows the view.
    tl.set_arrange_focus(false);
    settle();
    EXPECT_EQ(relevant(), "a b c main");
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: zoom to range stays with auto-fit and follow-live on
TEST(ViewerUi, HeadlessUIZoomToRangeStaysWithAutoFitAndFollowLiveOn) {
    // Auto-fit is on in interactive use (the other tests turn it off): a zoom the user asked for must not be undone
    // by it, nor by follow-live, once the animation ends.
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    Builder b = r3_stream();
    b.begin_events(1);
    for (uint64_t i = 0; i < 1000; ++i) b.zone(1, 0, 1, 0, 1000 + i * 1000, 1500 + i * 1000);
    b.end_events();
    r3_feed(app, b);
    for (int i = 0; i < 3; ++i) frame(app);
    const TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    ASSERT_FALSE(tl.user_navigated());
    EXPECT_LE(tl.view_begin(), m.timeline_first());  // auto-fit
    EXPECT_GE(tl.view_end(), m.timeline_last());
    const Stream& s = m.stream(0);
    auto zoom_and_check = [&](int64_t a, int64_t e) {
        const int64_t t0 = s.to_timeline(a), t1 = s.to_timeline(e);
        tl.set_range(t0, t1);
        key(app, ImGuiKey_Z);
        for (int i = 0; i < 400 && tl.animating(); ++i) frame(app);
        for (int i = 0; i < 5; ++i) frame(app);  // frames after the animation ended
        EXPECT_FALSE(tl.animating());
        EXPECT_FALSE(tl.follow_live);
        EXPECT_EQ(tl.view_begin(), t0);
        EXPECT_LE(std::llabs(tl.view_end() - t1), 1);
    };
    zoom_and_check(200000, 300000);
    // Follow live on: the zoom stops following (as zoom to zone does).
    tl.follow_live = true;
    for (int i = 0; i < 3; ++i) frame(app);
    zoom_and_check(400000, 410000);
    // The toolbar and View menu entries call Timeline::zoom_to_range as Z does.
    tl.fit_all(false);
    tl.follow_live = true;
    tl.set_range(s.to_timeline(600000), s.to_timeline(650000));
    tl.zoom_to_range();
    for (int i = 0; i < 400 && tl.animating(); ++i) frame(app);
    for (int i = 0; i < 5; ++i) frame(app);
    EXPECT_EQ(tl.view_begin(), s.to_timeline(600000));
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: revealing a zone shows its hidden process; reveal without selecting
TEST(ViewerUi, HeadlessUIRevealingAZoneShowsItsHiddenProcessRevealWithoutSelecting) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // Process A: 40 threads with a zone each at [1000, 2000]. Process B: thread "only_b" with a zone at [5000, 6000]
    // and ten "job" fibers alive at once (a collapsed group: more than fiber_group_auto_open).
    {
        Builder b = r3_stream(5);
        for (uint64_t i = 0; i < 40; ++i) b.track(2 + i, P::TrackKind::Thread, "a" + std::to_string(i), 2 + i);
        for (uint64_t i = 0; i < 40; ++i) {
            b.begin_events(2 + i);
            b.zone(1, 0, 1, 0, 1000, 2000);
            b.end_events();
        }
        r3_feed(app, b);
    }
    {
        Builder b = r3_stream(6);
        b.track(2, P::TrackKind::Thread, "only_b", 2);
        b.begin_events(2);
        b.zone(1, 0, 1, 0, 5000, 6000);
        b.end_events();
        for (uint64_t i = 0; i < 10; ++i) b.track(0x100 + i, P::TrackKind::Fiber, "job", 0, 1, 3000);
        for (uint64_t i = 0; i < 10; ++i) {
            b.begin_events(0x100 + i);
            b.zone(1, 0, 1, 0, 3000, 9000);
            b.end_events();
        }
        r3_feed(app, b);
    }
    TraceModel& m = app.model();
    ASSERT_EQ(m.streams().size(), 2);
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    tl.settings.fiber_group_auto_open = 4;
    auto ref_on = [&](uint32_t stream, uint64_t id, int64_t t) {
        const Track* tr = m.find_track(stream, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto on_screen = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p) && p.y >= tl.tracks_view_top() && p.y <= tl.tracks_view_bottom();
    };
    auto settle = [&] {
        for (int i = 0; i < 3 || (tl.animating() && i < 400); ++i) frame(app);
    };
    const ZoneRef za = ref_on(0, 2, 1500), zb = ref_on(1, 2, 5500), zfib = ref_on(1, 0x105, 4000);
    const Stream& sa = m.stream(0);
    tl.zoom_to(sa.to_timeline(900), sa.to_timeline(2100), false);
    settle();
    EXPECT_TRUE(on_screen(za));

    // Find / related list "select" on a zone of a hidden process: the process is shown again.
    tl.set_stream_visible(1, false);
    settle();
    EXPECT_FALSE(on_screen(zb));
    tl.select(zb, true);
    settle();
    EXPECT_TRUE(tl.stream_visible(1));
    EXPECT_TRUE(on_screen(zb));

    // Related list name click: reveal without selecting (the selection and its list stay), here in a hidden process
    // and a collapsed fiber group, below the 40 tracks of process A.
    tl.select(za, false);
    tl.set_stream_visible(1, false);
    tl.zoom_to(sa.to_timeline(900), sa.to_timeline(2100), false);
    settle();
    EXPECT_FALSE(on_screen(zfib));
    tl.reveal(zfib);
    settle();
    EXPECT_EQ(tl.selected(), za);
    EXPECT_TRUE(tl.stream_visible(1));
    EXPECT_TRUE(on_screen(zfib));
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: back / forward through the selection history
TEST(ViewerUi, HeadlessUIBackForwardThroughTheSelectionHistory) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // Four threads, one zone each, far apart in time.
    {
        Builder b = r3_stream(5);
        for (uint64_t i = 0; i < 4; ++i) b.track(2 + i, P::TrackKind::Thread, "t" + std::to_string(i), 2 + i);
        for (uint64_t i = 0; i < 4; ++i) {
            b.begin_events(2 + i);
            b.zone(1, 0, 1, 0, int64_t(1000000 * (i + 1)), int64_t(1000000 * (i + 1) + 1000));
            b.end_events();
        }
        r3_feed(app, b);
    }
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    const Stream& s = m.stream(0);
    ZoneRef z[4];
    for (uint32_t i = 0; i < 4; ++i) {
        const Track* tr = m.find_track(0, 2 + i);
        ASSERT_TRUE(tr);
        z[i] = m.zone_at(tr->index, int64_t(1000000 * (i + 1) + 500), 0);
        ASSERT_TRUE(z[i].valid());
    }
    auto settle = [&] {
        for (int i = 0; i < 3 || (tl.animating() && i < 400); ++i) frame(app);
    };
    auto in_view = [&](uint32_t i) {
        const int64_t t = s.to_timeline(int64_t(1000000 * (i + 1) + 500));
        return t >= tl.view_begin() && t <= tl.view_end();
    };
    ImGuiIO& io = ImGui::GetIO();
    auto alt_arrow = [&](bool forward) {
        io.AddKeyEvent(ImGuiMod_Alt, true);
        key(app, forward ? ImGuiKey_RightArrow : ImGuiKey_LeftArrow);
        io.AddKeyEvent(ImGuiMod_Alt, false);
        settle();
    };
    auto mouse_button = [&](int button) {
        frame(app, nullptr, button);
        frame(app, nullptr, button, true);
        settle();
    };
    tl.zoom_to(s.to_timeline(900000), s.to_timeline(4100000), false);
    settle();
    EXPECT_FALSE(tl.can_go_back());
    EXPECT_FALSE(tl.can_go_forward());
    tl.select(z[0], false);
    tl.select(z[0], false);  // the same zone again: no new entry
    tl.select(z[1], false);
    tl.select(z[2], false);
    EXPECT_EQ(tl.history_size(), 3);
    EXPECT_TRUE(tl.can_go_back());
    EXPECT_FALSE(tl.can_go_forward());

    // Back (the mouse's back button, then Alt+Left) selects the previous zones again and brings them into view.
    tl.zoom_to(s.to_timeline(3900000), s.to_timeline(4100000), false);
    settle();
    EXPECT_FALSE(in_view(1));
    mouse_button(3);
    EXPECT_EQ(tl.selected(), z[1]);
    EXPECT_TRUE(in_view(1));
    alt_arrow(false);
    EXPECT_EQ(tl.selected(), z[0]);
    EXPECT_TRUE(in_view(0));
    EXPECT_FALSE(tl.can_go_back());
    EXPECT_TRUE(tl.can_go_forward());
    // Forward (Alt+Right, the mouse's forward button) again.
    alt_arrow(true);
    EXPECT_EQ(tl.selected(), z[1]);
    mouse_button(4);
    EXPECT_EQ(tl.selected(), z[2]);
    EXPECT_TRUE(in_view(2));
    EXPECT_FALSE(tl.can_go_forward());
    EXPECT_EQ(tl.history_size(), 3);  // going back and forward records nothing

    // Clearing the selection is not a step: back returns to the zone that was selected.
    key(app, ImGuiKey_Escape);
    EXPECT_FALSE(tl.selected().valid());
    alt_arrow(false);
    EXPECT_EQ(tl.selected(), z[2]);
    alt_arrow(false);
    EXPECT_EQ(tl.selected(), z[1]);

    // A new selection after going back drops the entries ahead.
    tl.select(z[3], false);
    EXPECT_FALSE(tl.can_go_forward());
    EXPECT_EQ(tl.history_size(), 3);
    alt_arrow(false);
    EXPECT_EQ(tl.selected(), z[1]);

    // The arrow keys alone pan and do not navigate; without anything to go back to, back does nothing.
    key(app, ImGuiKey_LeftArrow);
    EXPECT_EQ(tl.selected(), z[1]);
    alt_arrow(false);
    EXPECT_EQ(tl.selected(), z[0]);
    EXPECT_FALSE(app.go_back_forward(false));
    EXPECT_EQ(tl.selected(), z[0]);

    // A bounded history.
    for (size_t k = 0; k < Timeline::kHistoryMax + 10; ++k) tl.select(z[k % 2 ? 3 : 2], false);
    EXPECT_EQ(tl.history_size(), Timeline::kHistoryMax);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: going to a thread name or fiber group scrolls to each of its places in turn
TEST(ViewerUi, HeadlessUIGoingToAThreadNameOrFiberGroupScrollsToEachOfItsPlacesInTurn) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // Process A: 40 threads "a0".."a39", then a thread "target". Process B: a thread "target" and ten "job" fibers.
    // Every zone at [1000, 2000].
    auto one_zone = [](Builder& b, uint64_t track) {
        b.begin_events(track);
        b.zone(1, 0, 1, 0, 1000, 2000);
        b.end_events();
    };
    {
        Builder b = r3_stream(5);
        for (uint64_t i = 0; i < 40; ++i) b.track(2 + i, P::TrackKind::Thread, "a" + std::to_string(i), 2 + i);
        b.track(50, P::TrackKind::Thread, "target", 50);
        for (uint64_t i = 0; i < 40; ++i) one_zone(b, 2 + i);
        one_zone(b, 50);
        r3_feed(app, b);
    }
    {
        Builder b = r3_stream(6);
        b.track(2, P::TrackKind::Thread, "target", 2);
        one_zone(b, 2);
        for (uint64_t i = 0; i < 10; ++i) b.track(0x100 + i, P::TrackKind::Fiber, "job", 0, 1, 1000);
        for (uint64_t i = 0; i < 10; ++i) one_zone(b, 0x100 + i);
        r3_feed(app, b);
    }
    TraceModel& m = app.model();
    ASSERT_EQ(m.streams().size(), 2);
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    tl.settings.hide_idle_tracks = false;
    tl.settings.fiber_group_auto_open = 100;  // (fiber rows laid out)
    auto ref_on = [&](uint32_t stream, uint64_t id) {
        const Track* tr = m.find_track(stream, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, 1500, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto on_screen = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p) && p.y >= tl.tracks_view_top() + tl.sticky_header_height() &&
               p.y <= tl.tracks_view_bottom();
    };
    auto settle = [&] {
        for (int i = 0; i < 3 || (tl.animating() && i < 400); ++i) frame(app);
    };
    const ZoneRef ta = ref_on(0, 50), tb = ref_on(1, 2), a0 = ref_on(0, 2), job = ref_on(1, 0x109);
    const Stream& sa = m.stream(0);
    tl.zoom_to(sa.to_timeline(900), sa.to_timeline(2100), false);
    settle();
    ASSERT_TRUE(on_screen(a0));
    ASSERT_FALSE(on_screen(ta));
    ASSERT_FALSE(on_screen(tb));
    const int64_t v0 = tl.view_begin(), v1 = tl.view_end();

    // The first "target" from the top (process A), then the next one (process B), then the first again.
    tl.go_to_name(false, "target");
    settle();
    EXPECT_TRUE(on_screen(ta));
    EXPECT_FALSE(on_screen(a0));
    EXPECT_EQ(tl.view_begin(), v0);  // (the time range stays)
    EXPECT_EQ(tl.view_end(), v1);
    EXPECT_TRUE(tl.flashing());  // (its label is marked)
    tl.go_to_name(false, "target");
    settle();
    EXPECT_TRUE(on_screen(tb));
    tl.go_to_name(false, "target");
    settle();
    EXPECT_TRUE(on_screen(ta));
    // Back at the top: a place already well in view does not scroll.
    tl.scroll_tracks_to(0);
    settle();
    ASSERT_TRUE(on_screen(a0));
    ImVec2 before, after;
    ASSERT_TRUE(tl.screen_pos_of(a0, before));
    tl.go_to_name(false, "a1");
    settle();
    ASSERT_TRUE(tl.screen_pos_of(a0, after));
    EXPECT_EQ(after.y, before.y);

    // A fiber group: its header goes to the upper third, its rows below it.
    tl.go_to_name(true, "job");
    settle();
    EXPECT_TRUE(on_screen(job));
    EXPECT_FALSE(on_screen(a0));

    // A hidden name is shown again.
    tl.scroll_tracks_to(0);
    tl.set_name_hidden(false, "target", true);
    settle();
    EXPECT_FALSE(tl.screen_pos_of(ta, before));
    tl.go_to_name(false, "target");
    settle();
    EXPECT_FALSE(tl.name_hidden(false, "target"));
    EXPECT_TRUE(on_screen(ta));

    // A hidden process holding the only one: shown again.
    tl.scroll_tracks_to(0);
    tl.set_stream_visible(1, false);
    settle();
    tl.go_to_name(true, "job");
    settle();
    EXPECT_TRUE(tl.stream_visible(1));
    EXPECT_TRUE(on_screen(job));

    // Idle in the view (hide_idle_tracks): no row to go to; nothing moves.
    tl.settings.hide_idle_tracks = true;
    tl.zoom_to(sa.to_timeline(5000), sa.to_timeline(6000), false);
    settle();
    const int64_t idle_v0 = tl.view_begin();
    tl.go_to_name(false, "target");
    settle();
    EXPECT_FALSE(tl.screen_pos_of(ta, before));
    EXPECT_EQ(tl.view_begin(), idle_v0);
    // Unknown names do nothing either.
    tl.go_to_name(false, "no such thread");
    settle();
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: showing a flow brings both its ends into view without selecting
TEST(ViewerUi, HeadlessUIShowingAFlowBringsBothItsEndsIntoViewWithoutSelecting) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    // 80 threads with a zone each at [1000, 2000]. Flow k (1..50) goes from that zone of thread 20 to a zone of thread
    // 20 + k at [50000, 51000]: the test picks the flow whose ends are a bit less than a view height apart, which
    // only fit together when the scroll takes both rows into account (not just the first).
    constexpr uint64_t kThreads = 80, kFrom = 20, kFlows = 50;
    auto flow_id = [](uint64_t k) { return P::make_flow_id(1, 100 + k); };
    {
        Builder b = r3_stream(5);
        for (uint64_t i = 0; i < kThreads; ++i) {
            char name[8];
            std::snprintf(name, sizeof(name), "a%02u", unsigned(i));
            b.track(2 + i, P::TrackKind::Thread, name, 2 + i);
        }
        Flows begins;
        for (uint64_t k = 1; k <= kFlows; ++k) begins.push_back({1, flow_id(k)});
        for (uint64_t i = 0; i < kThreads; ++i) {
            b.begin_events(2 + i);
            b.zone(1, 0, 1, 0, 1000, 2000, i == kFrom ? begins : Flows{});
            if (i > kFrom && i <= kFrom + kFlows) b.zone(1, 0, 1, 0, 50000, 51000, {{3, flow_id(i - kFrom)}});
            b.end_events();
        }
        r3_feed(app, b);
    }
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.set_auto_fit(false);
    tl.settings.hide_idle_tracks = false;
    auto ref_on = [&](uint64_t id, int64_t t) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    auto on_screen = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p) && p.y >= tl.tracks_view_top() && p.y <= tl.tracks_view_bottom();
    };
    auto settle = [&] {
        for (int i = 0; i < 3 || (tl.animating() && i < 400); ++i) frame(app);
    };
    const ZoneRef z0 = ref_on(2, 1500), zb = ref_on(2 + kFrom, 1500);
    const Stream& s = m.stream(0);
    tl.select(z0, false);
    tl.zoom_to(s.to_timeline(900), s.to_timeline(2100), false);
    settle();
    ASSERT_TRUE(on_screen(z0));
    ASSERT_FALSE(on_screen(zb));  // (the tracks do not fit: the flows' rows are below the view)
    // The selection on screen keeps the highlight animation going (the window redraws at a modest rate), unless it
    // is turned off.
    EXPECT_TRUE(tl.highlight_animating());
    tl.settings.animate_highlights = false;
    frame(app);
    EXPECT_FALSE(tl.highlight_animating());
    tl.settings.animate_highlights = true;
    frame(app);
    // Row pitch and view height (laid-out rows have a position also when scrolled out of view).
    ImVec2 p0, p1;
    ASSERT_TRUE(tl.screen_pos_of(zb, p0));
    ASSERT_TRUE(tl.screen_pos_of(ref_on(3 + kFrom, 1500), p1));
    const float pitch = p1.y - p0.y, view_h = tl.tracks_view_bottom() - tl.tracks_view_top();
    ASSERT_GT(pitch, 0);
    const uint64_t k = uint64_t(0.85f * view_h / pitch);
    SCOPED_TRACE(::testing::Message() << "pitch " << pitch << ", view " << view_h << ", flow " << k);
    ASSERT_GE(k, 2);
    ASSERT_LE(k, kFlows);
    const ZoneRef ze = ref_on(2 + kFrom + k, 50500);
    ASSERT_FALSE(on_screen(ze));

    tl.reveal_flow(flow_id(k));
    settle();
    EXPECT_EQ(tl.selected(), z0);
    EXPECT_LE(tl.view_begin(), s.to_timeline(1000));
    EXPECT_GE(tl.view_end(), s.to_timeline(50000));
    EXPECT_TRUE(on_screen(zb));
    EXPECT_TRUE(on_screen(ze));
    EXPECT_TRUE(tl.flashing());  // the flow is shown emphasized for a moment

    // Ends too far apart for one view: the revealed zone's row goes near the edge away from the other end, so that
    // the view shows more of the flow's direction (down from the begin, up from the end).
    const ZoneRef zfar = ref_on(2 + kFrom + kFlows, 50500);
    auto view_share = [&](const ZoneRef& r) {  // 0 = top of the view, 1 = bottom
        ImVec2 p;
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tl.screen_pos_of(r, p)));
        return (p.y - tl.tracks_view_top()) / (tl.tracks_view_bottom() - tl.tracks_view_top());
    };
    tl.reveal(zb, zfar);
    settle();
    ASSERT_TRUE(on_screen(zb));
    EXPECT_LT(view_share(zb), 0.3f);
    tl.reveal(zfar, zb);
    settle();
    ASSERT_TRUE(on_screen(zfar));
    EXPECT_GT(view_share(zfar), 0.7f);
    tl.reveal_flow(flow_id(kFlows));
    settle();
    ASSERT_TRUE(on_screen(zb));
    EXPECT_LT(view_share(zb), 0.3f);
    EXPECT_EQ(tl.selected(), z0);
    EXPECT_TRUE(draw_data_finite());
}

// headless UI: wall-clock tooltip text of a time (Timeline::wall_clock_tip)
TEST(ViewerUi, HeadlessUIWallClockTooltipTextOfATimeTimelineWallClockTip) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    const Timeline& tl = app.timeline();
    // Nothing loaded: the viewer's own clock, and it says so.
    EXPECT_NE(tl.wall_clock_tip(0, 0, 3).find("(this viewer's clock: no clock samples loaded)"), std::string::npos);

    SynthOptions so;
    so.zones = 2000;
    so.streams = 3;
    so.threads = 2;
    app.add_synthetic(so);
    load(app);
    const TraceModel& m = app.model();
    ASSERT_EQ(m.streams().size(), 3);
    const Stream& s = m.stream(2);  // the synthetic stream on host "edge-box"
    const int64_t local = s.first_ns() + 1234567;
    int64_t wall = 0;
    ASSERT_TRUE(s.wall_clock_ns(local, wall));
    // The stream's own clock: local time (unless the viewer's zone is UTC), then UTC, then whose clock.
    const int32_t tz = local_utc_offset_s(wall);
    std::string want = "wall clock (approx.)\n  ";
    if (tz != 0) want += format_wall_clock(wall, tz, 6) + "\n  ";
    want += format_wall_clock(wall, 0, 6) + "\n(clock of edge-box)";
    EXPECT_EQ(tl.wall_clock_tip(2, s.to_timeline(local), 6), want);
    // Not a stream: the first stream with clock samples, named.
    const std::string other = tl.wall_clock_tip(UINT32_MAX, s.to_timeline(local), 3);
    EXPECT_NE(other.find("(clock of " + m.stream(0).display_name() + ": "), std::string::npos);
    EXPECT_NE(other.find(" UTC\n"), std::string::npos);

    // Times as the time axis shows them (Messages table, message tooltips): seconds from the origin, or the wall
    // clock's time of day in the axis's zone, with the other forms in the tooltip.
    Timeline& tw = app.timeline();
    const int64_t t_tl = s.to_timeline(local);
    EXPECT_EQ(tw.wall_clock_at(2, t_tl), wall);
    ASSERT_EQ(tw.settings.time_axis, TimeAxis::Relative);
    EXPECT_EQ(tw.time_label(2, t_tl), format_timestamp(t_tl - tw.origin()));
    EXPECT_EQ(tw.time_label_tip(2, t_tl), want);
    tw.settings.time_axis = TimeAxis::Utc;
    EXPECT_EQ(tw.time_label(2, t_tl), format_wall_clock(wall, 0, 6, kWallTime));
    EXPECT_EQ(tw.time_label(2, t_tl, 3), format_wall_clock(wall, 0, 3, kWallTime));
    EXPECT_EQ(tw.time_label_tip(2, t_tl), format_timestamp(t_tl - tw.origin()) + " from the origin\n" + want);
    tw.settings.time_axis = TimeAxis::LocalTime;
    EXPECT_EQ(tw.time_label(2, t_tl), format_wall_clock(wall, tz, 6, kWallTime));
}

// headless UI: the warnings / errors behind a chip (Timeline::problem_list)
TEST(ViewerUi, HeadlessUITheWarningsErrorsBehindAChipTimelineProblemList) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    SynthOptions so;
    so.zones = 200000;  // (warnings and errors of every kind, deterministic)
    so.streams = 2;
    app.add_synthetic(so);
    load(app);
    const TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    const auto sorted = [](const std::vector<SeverityItem>& v) {
        for (size_t i = 1; i < v.size(); ++i)
            if (v[i].t_timeline < v[i - 1].t_timeline) return false;
        return true;
    };
    std::set<ItemKind> kinds;
    uint32_t tracks_checked = 0;
    for (uint32_t ti = 0; ti < m.tracks().size(); ++ti) {
        const Track& t = m.track(ti);
        for (const auto& [sev, count] :
             {std::pair(P::Severity::Warning, t.warning_count()), std::pair(P::Severity::Error, t.error_count())}) {
            if (count == 0) {
                EXPECT_TRUE(tl.problem_list(t.stream, ti, sev, 10).empty());
                continue;
            }
            // Warnings step over the errors among them: all of them listed while there are few errors.
            const auto all = tl.problem_list(t.stream, ti, sev, 100000);
            if (sev == P::Severity::Error || t.error_count() <= 256) {
                EXPECT_EQ(all.size(), count);
            }
            EXPECT_TRUE(sorted(all));
            for (const SeverityItem& it : all) {
                EXPECT_EQ(it.severity, sev);
                EXPECT_EQ(it.track, ti);
                kinds.insert(it.kind);
            }
            // The first few: the beginning of the whole list.
            const auto few = tl.problem_list(t.stream, ti, sev, 3);
            ASSERT_EQ(few.size(), std::min<size_t>(3, all.size()));
            for (size_t i = 0; i < few.size(); ++i) EXPECT_EQ(few[i].t_timeline, all[i].t_timeline);
            for (const SeverityItem& it : few) {
                const std::string text = tl.problem_item_text(it);
                EXPECT_FALSE(text.empty());
                EXPECT_NE(text, "(no longer available)");
                EXPECT_EQ(text.find('\n'), std::string::npos);
            }
            ++tracks_checked;
        }
    }
    EXPECT_GT(tracks_checked, 2);
    EXPECT_TRUE(kinds.count(ItemKind::Zone));
    EXPECT_TRUE(kinds.count(ItemKind::Message));
    EXPECT_TRUE(kinds.count(ItemKind::Counter));
    // A process: the earliest of its tracks' items; all processes: the earliest of everything.
    for (uint32_t si = 0; si < m.streams().size(); ++si) {
        const auto proc = tl.problem_list(si, kNone, P::Severity::Warning, 8);
        EXPECT_EQ(proc.size(), std::min<uint64_t>(8, tl.problem_counts(si).warnings));
        EXPECT_TRUE(sorted(proc));
        for (const SeverityItem& it : proc) EXPECT_EQ(it.stream, si);
        for (uint32_t ti : m.stream(si).tracks())
            for (const SeverityItem& it : tl.problem_list(si, ti, P::Severity::Warning, 1))
                if (!proc.empty()) {
                    EXPECT_GE(it.t_timeline, proc.front().t_timeline);
                }
    }
    const auto everything = tl.problem_list(kNone, kNone, P::Severity::Error, 5);
    EXPECT_EQ(everything.size(), std::min<uint64_t>(5, tl.problem_counts().errors));
    EXPECT_TRUE(sorted(everything));
    // Drawn as a tooltip without trouble (the chips' tooltips and the toolbar's).
    for (int i = 0; i < 3; ++i) frame(app);
}

// headless UI: sticky process headers; the messages window (M)
TEST(ViewerUi, HeadlessUIStickyProcessHeadersTheMessagesWindowM) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_sources_panel(false);
    SynthOptions so;
    so.zones = 400000;  // (thread 0 sends a message every 100 trees)
    so.streams = 2;
    so.threads = 30;
    so.fibers = 0;
    app.add_synthetic(so);
    load(app);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    tl.settings.hide_idle_tracks = false;  // (all 30 threads laid out: the first process is much higher than the view)
    ASSERT_TRUE(tl.settings.sticky_process_headers);  // the default
    // A zone on the last thread of the first process: showing it scrolls that process's header out above the view.
    const uint32_t si = tl.stream_order().front();
    ZoneRef ref;
    for (auto it = m.stream(si).tracks().rbegin(); it != m.stream(si).tracks().rend() && !ref.valid(); ++it) {
        const Track& tr = m.track(*it);
        if (!tr.lanes().empty() && !tr.lanes()[0].empty()) ref = m.zone_at(*it, tr.lanes()[0].first_begin(), 0);
    }
    ASSERT_TRUE(ref.valid());
    tl.zoom_to_zone(ref, false);
    for (int i = 0; i < 200 && tl.animating(); ++i) frame(app);
    for (int i = 0; i < 5; ++i) frame(app);
    ImVec2 p;
    ASSERT_TRUE(tl.screen_pos_of(ref, p));
    // The top of the tracks: the process's header (its bar, or a message marker on it), drawn over the rows; without
    // sticky headers a row of the process is there.
    const ImVec2 top(1000, tl.tracks_view_top() + 4);
    auto header_hovered = [&] {
        frame(app, &top);
        frame(app, &top);
        const Hover& hv = tl.hover();
        return hv.stream == si && (hv.kind == Hover::Kind::ProcessHeader || hv.kind == Hover::Kind::Message ||
                                   hv.kind == Hover::Kind::Messages);
    };
    EXPECT_TRUE(header_hovered());
    EXPECT_GT(tl.sticky_header_height(), 0);
    tl.settings.sticky_process_headers = false;
    EXPECT_FALSE(header_hovered());
    EXPECT_EQ(tl.sticky_header_height(), 0);
    tl.settings.sticky_process_headers = true;
    EXPECT_TRUE(header_hovered());
    // The rows below it are still hovered as before.
    const ImVec2 at_zone(p.x, p.y);
    frame(app, &at_zone);
    frame(app, &at_zone);
    if (p.y > tl.tracks_view_top() + 60) {
        EXPECT_EQ(tl.hover().kind, Hover::Kind::Zone);
    }

    // The messages window: M toggles it; it lists the messages of the view (or of the selected range).
    EXPECT_FALSE(app.message_window_shown());
    key(app, ImGuiKey_M);
    EXPECT_TRUE(app.message_window_shown());
    tl.fit_all(false);
    for (int i = 0; i < 30; ++i) frame(app);
    const ImGuiWindow* w = ImGui::FindWindowByName("###msg_window");
    ASSERT_TRUE(w);
    EXPECT_TRUE(w->Active);
    ASSERT_GT(m.stream(si).messages().size(), 0);
    EXPECT_GT(app.message_index().total_messages(), 0);  // (indexed while the window is open, even with the tab hidden)
    EXPECT_GT(app.message_index().rows().size(), 0);
    tl.set_range(tl.view_begin(), tl.view_begin() + (tl.view_end() - tl.view_begin()) / 10);
    for (int i = 0; i < 5; ++i) frame(app);
    tl.settings.time_axis = TimeAxis::Utc;  // (the table under another ID: the time column's width)
    for (int i = 0; i < 5; ++i) frame(app);
    key(app, ImGuiKey_M);
    EXPECT_FALSE(app.message_window_shown());
}

// headless UI: the label column's splitter resizes the track names
TEST(ViewerUi, HeadlessUITheLabelColumnsSplitterResizesTheTrackNames) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    SynthOptions so;
    so.zones = 20000;
    app.add_synthetic(so);
    load(app);
    Timeline& tl = app.timeline();
    for (int i = 0; i < 3; ++i) frame(app);
    tl.set_auto_fit(false);
    const float w0 = tl.label_width();
    EXPECT_EQ(w0, Timeline::kDefaultLabelWidth);
    const float left = tl.area_left() - w0;  // left edge of the label column
    const int64_t view0 = tl.view_begin();
    const double npp0 = tl.ns_per_px();

    // Press on the divider at height y, move by dx in steps, release.
    auto drag = [&](float y, float dx) {
        const ImVec2 a(tl.area_left() - 2, y);
        frame(app, &a);
        frame(app, &a, 0, false);
        for (int i = 1; i <= 5; ++i) {
            const ImVec2 p(a.x + dx * float(i) / 5.0f, y);
            frame(app, &p);
        }
        const ImVec2 b(a.x + dx, y);
        frame(app, &b, 0, true);
        frame(app, &b);
    };
    // In the tracks: the column follows the mouse, although the label buttons of the rows lie under the divider.
    const float y_tracks = tl.tracks_view_top() + 60;
    drag(y_tracks, 100);
    EXPECT_NEAR(tl.label_width(), w0 + 100, 0.05);
    EXPECT_NEAR(tl.area_left(), left + w0 + 100, 0.05);
    // Nothing else reacted: no pan (the drag ended over the timeline area), no selection, no collapsed process.
    EXPECT_EQ(tl.view_begin(), view0);
    EXPECT_EQ(tl.ns_per_px(), npp0);
    EXPECT_FALSE(tl.selected().valid());
    // Over the ruler corner (above the tracks) too.
    drag(tl.tracks_view_top() - 12, -40);
    EXPECT_NEAR(tl.label_width(), w0 + 60, 0.05);
    // Limits: 8 font sizes, half of the timeline. The width follows the mouse back from beyond a limit without
    // an offset.
    const float fs = ImGui::GetFontSize();
    drag(y_tracks, -2000);
    EXPECT_NEAR(tl.label_width(), fs * 8, 0.05);
    {
        const ImVec2 a(tl.area_left() - 2, y_tracks), beyond(a.x + 3000, y_tracks), back(a.x + 50, y_tracks);
        frame(app, &a);
        frame(app, &a, 0, false);
        frame(app, &beyond);
        frame(app, &beyond);
        EXPECT_GT(tl.label_width(), fs * 8 + 200);
        EXPECT_GE(tl.area_width(), 50);
        frame(app, &back);
        frame(app, &back, 0, true);
        frame(app, &back);
        EXPECT_NEAR(tl.label_width(), fs * 8 + 50, 0.05);
    }
    // A double-click on the divider restores the default width, and the button held after it does not drag.
    {
        const ImVec2 a(tl.area_left() - 2, y_tracks), moved(a.x + 30, y_tracks);
        frame(app, &a);
        frame(app, &a, 0, false);
        frame(app, &a, 0, true);
        frame(app, &a, 0, false);
        frame(app, &moved);
        frame(app, &moved, 0, true);
        frame(app, &moved);
        EXPECT_EQ(tl.label_width(), Timeline::kDefaultLabelWidth);
    }
    EXPECT_EQ(tl.view_begin(), view0);
}

// headless UI: next / previous problem (E / Shift+E) selects and centres warnings and errors
TEST(ViewerUi, HeadlessUINextPreviousProblemEShiftESelectsAndCentresWarningsAndErrors) {
    namespace P = svkt::proto;
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    SynthOptions so;
    so.zones = 60000;
    app.add_synthetic(so);
    load(app);
    Timeline& tl = app.timeline();
    TraceModel& m = app.model();
    tl.set_auto_fit(false);
    tl.fit_all(false);
    frame(app);
    ASSERT_GT(tl.problem_counts().total(), 0);
    EXPECT_EQ(tl.problem_counts().warnings, m.total_warnings());
    EXPECT_EQ(tl.problem_counts().errors, m.total_errors());
    ImGuiIO& io = ImGui::GetIO();
    auto press_e = [&](bool shift) {
        if (shift) io.AddKeyEvent(ImGuiMod_Shift, true);
        key(app, ImGuiKey_E);
        if (shift) io.AddKeyEvent(ImGuiMod_Shift, false);
        for (int i = 0; i < 300 && tl.animating(); ++i) frame(app);
        frame(app);
    };
    // Forward through many problems (zones and other kinds): each one is after the last, current, and in the view
    // (centred); the Selection panel draws each kind.
    std::vector<SeverityItem> seen;
    for (int k = 0; k < 40; ++k) {
        press_e(false);
        const SeverityItem cp = tl.current_problem();
        ASSERT_TRUE(cp.valid());
        EXPECT_TRUE(is_problem(cp.severity));
        if (cp.kind == ItemKind::Zone) {
            EXPECT_EQ(tl.selected(), cp.zone);
        } else {
            EXPECT_FALSE(tl.selected().valid());
        }
        EXPECT_GE(cp.t_timeline, tl.view_begin());
        EXPECT_LE(cp.t_timeline, tl.view_end());
        if (!seen.empty()) {
            EXPECT_GE(cp.t_timeline, seen.back().t_timeline);
        }
        seen.push_back(cp);
    }
    std::set<int> kinds;
    for (const SeverityItem& it : seen) kinds.insert(int(it.kind));
    EXPECT_GE(kinds.size(), 2);
    // Each one is a step in the selection history (Back / Forward), the items that are not zones too.
    auto is_at = [&](const SeverityItem& it) {
        if (it.kind == ItemKind::Zone) return tl.selected() == it.zone;
        const SeverityItem cp = tl.current_problem();
        return !tl.selected().valid() && cp.valid() && cp.kind == it.kind && cp.t_timeline == it.t_timeline;
    };
    for (size_t k = 1; k <= 8; ++k) {
        ASSERT_TRUE(app.go_back_forward(false));
        EXPECT_TRUE(is_at(seen[seen.size() - 1 - k]));
    }
    for (size_t k = 8; k-- > 0;) {
        ASSERT_TRUE(app.go_back_forward(true));
        EXPECT_TRUE(is_at(seen[seen.size() - 1 - k]));
    }
    EXPECT_FALSE(tl.can_go_forward());
    for (int i = 0; i < 300 && tl.animating(); ++i) frame(app);
    // Shift+E goes back to the previous one.
    press_e(true);
    EXPECT_EQ(tl.current_problem().t_timeline, seen[seen.size() - 2].t_timeline);
    EXPECT_EQ(tl.current_problem().kind, seen[seen.size() - 2].kind);
    // Errors only (the toolbar checkbox / View menu setting).
    tl.settings.problems_errors_only = true;
    for (int k = 0; k < 5; ++k) {
        press_e(false);
        if (tl.current_problem().valid()) {
            EXPECT_EQ(tl.current_problem().severity, P::Severity::Error);
        }
    }
    // Escape clears the selection and the problem item: the next search starts from the view.
    key(app, ImGuiKey_Escape);
    EXPECT_FALSE(tl.current_problem().valid());
    // Every tab draws with severity filters set.
    app.find("", P::Severity::Error);
    for (int i = 0; i < 400 && app.find_job().running(); ++i) frame(app);
    EXPECT_GT(app.find_job().total_matches(), 0);
    for (const FindHit& hit : app.find_job().hits()) EXPECT_EQ(hit.severity, P::Severity::Error);
    app.show_tab(App::Tab::Messages);
    for (int i = 0; i < 50; ++i) frame(app);
}

// headless UI: a typed memory budget applies when the field is left, not per keystroke
TEST(ViewerUi, HeadlessUIATypedMemoryBudgetAppliesWhenTheFieldIsLeftNotPerKeystroke) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    app.show_settings(true);
    for (int i = 0; i < 3; ++i) frame(app);
    const ImGuiWindow* w = ImGui::FindWindowByName("Settings");
    ASSERT_TRUE(w);
    // InputFloat with step buttons: the text field is InputText("") under PushID(label).
    const ImGuiID field = ImHashStr("", 0, ImHashStr("memory budget (MiB, 0 = none)", 0, w->ID));
    ImGuiIO& io = ImGui::GetIO();
    const auto budget = [&] { return app.model().options().memory_budget_bytes; };
    // Focuses the field and types `text` over its value; the budget stays as it was after every keystroke.
    const auto edit = [&](const char* text) {
        const uint64_t before = budget();
        ImGui::ActivateItemByID(field);
        frame(app);
        frame(app);
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(ImGui::GetActiveID(), field));
        key(app, ImGuiKey_A, true);  // select all: the typed text replaces the value
        for (const char* c = text; *c; ++c) {
            io.AddInputCharacter(static_cast<unsigned>(*c));
            frame(app);
            EXPECT_EQ(budget(), before);
        }
    };
    const uint64_t MiB = 1048576;

    // Typing 2048 over 0 passes 2, 20 and 204: none of them is applied before Enter.
    EXPECT_EQ(budget(), 0);
    edit("2048");
    key(app, ImGuiKey_Enter);
    EXPECT_EQ(ImGui::GetActiveID(), 0);
    EXPECT_EQ(budget(), 2048 * MiB);

    // Escape restores the old value: nothing is applied.
    edit("5");
    EXPECT_EQ(budget(), 2048 * MiB);
    key(app, ImGuiKey_Escape);
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_EQ(budget(), 2048 * MiB);

    // A click elsewhere (focus lost) applies.
    edit("1024");
    EXPECT_EQ(budget(), 2048 * MiB);
    const ImVec2 away(io.DisplaySize.x - 5, io.DisplaySize.y - 5);
    frame(app, &away, 0);
    frame(app, &away, 0, true);
    EXPECT_NE(ImGui::GetActiveID(), field);
    EXPECT_EQ(budget(), 1024 * MiB);

    // Closing the settings window mid-edit applies what was typed.
    edit("512");
    EXPECT_EQ(budget(), 1024 * MiB);
    app.show_settings(false);
    for (int i = 0; i < 3; ++i) frame(app);
    EXPECT_EQ(budget(), 512 * MiB);
    EXPECT_EQ(app.timeline().settings.memory_budget_mib, 512.0f);  // (what the settings file saves)

    // A budget from the settings (the file is read after the App is made) is applied and shown in the field.
    app.timeline().settings.memory_budget_mib = 256.0f;
    frame(app);
    EXPECT_EQ(budget(), 256 * MiB);
    app.show_settings(true);
    for (int i = 0; i < 3; ++i) frame(app);
    edit("");  // (focus the field without typing: Enter keeps the value it shows)
    key(app, ImGuiKey_Enter);
    EXPECT_EQ(budget(), 256 * MiB);
}

// headless UI: threads of one name are grouped under a header that collapses them all
TEST(ViewerUi, HeadlessUIThreadsOfOneNameAreGroupedUnderAHeaderThatCollapsesThemAll) {
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    // main, three threads named "worker" (the third with an error zone), one "io" with a flow to the first worker.
    const uint64_t F = P::make_flow_id(1, 62);
    Builder b = r3_stream();
    for (uint64_t t = 2; t <= 4; ++t) b.track(t, P::TrackKind::Thread, "worker", t);
    b.track(5, P::TrackKind::Thread, "io", 5);
    auto events = [&](uint64_t track, uint64_t tb, uint64_t te, const svkt::test::Flows& fl = {}, uint16_t xf = 0) {
        b.begin_events(track);
        b.zone(1, 0, 1, 0, tb, te, fl, {}, xf);
        b.end_events();
    };
    events(1, 50, 20000);
    events(5, 100, 500, {{1, F}});
    events(2, 1000, 2000, {{3, F}});
    events(3, 1100, 2100);
    events(4, 1200, 2200, {}, P::severity_to_flags(P::Severity::Error));
    r3_feed(app, b);
    TraceModel& m = app.model();
    Timeline& tl = app.timeline();
    auto settle = [&] {
        for (int i = 0; i < 3; ++i) frame(app);
    };
    settle();
    auto ref_on = [&](uint64_t id, int64_t t) {
        const Track* tr = m.find_track(0, id);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(tr));
        const ZoneRef r = m.zone_at(tr->index, t, 0);
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(r.valid()));
        return r;
    };
    const ZoneRef zmain = ref_on(1, 1500), zio = ref_on(5, 200), zw2 = ref_on(2, 1500), zw3 = ref_on(3, 1500),
                  zw4 = ref_on(4, 1500);
    auto group = [&] {
        const auto gs = tl.thread_groups(0);
        SVKT_THROW_ON_FAILURE(EXPECT_EQ(gs.size(), 1));  // ("main" and "io" are one thread each: no group)
        return gs[0];
    };
    auto shown = [&](const ZoneRef& r) {
        ImVec2 p;
        return tl.screen_pos_of(r, p);
    };
    // Expanded at first: the header at the place of the first worker (below main, above io), its threads below it.
    Timeline::ThreadGroupInfo gi = group();
    EXPECT_EQ(gi.name, "worker");
    EXPECT_EQ(gi.threads, 3);
    EXPECT_EQ(gi.shown, 3);
    EXPECT_TRUE(gi.open);
    EXPECT_TRUE(gi.laid_out);
    ImVec2 pm, p2, pio;
    ASSERT_TRUE(tl.screen_pos_of(zmain, pm));
    ASSERT_TRUE(tl.screen_pos_of(zw2, p2));
    ASSERT_TRUE(tl.screen_pos_of(zio, pio));
    const float gy = tl.tracks_view_top() + gi.y;  // (not scrolled)
    EXPECT_LT(pm.y, gy);
    EXPECT_LT(gy, p2.y);
    EXPECT_LT(p2.y, pio.y);
    for (const ZoneRef& r : {zw2, zw3, zw4}) EXPECT_TRUE(shown(r));
    const float h_open = tl.content_height();

    // Its strip: how many workers are busy under the mouse (all three at 1500), the error zone's colour there.
    const ImVec2 strip(p2.x, gy + 4);
    frame(app, &strip);
    frame(app, &strip);
    EXPECT_EQ(tl.hover().kind, Hover::Kind::ThreadGroup);
    EXPECT_EQ(tl.hover().count, 3);
    EXPECT_EQ(tl.hover().severity, P::Severity::Error);

    // A click on its label collapses it: one row for all three; flows to them end on it.
    const ImVec2 label(tl.area_left() - tl.label_width() * 0.5f, gy + 4);
    frame(app, &label);
    frame(app, &label, 0, false);
    frame(app, &label, 0, true);
    settle();
    gi = group();
    EXPECT_FALSE(gi.open);
    EXPECT_TRUE(gi.laid_out);
    for (const ZoneRef& r : {zw2, zw3, zw4}) EXPECT_FALSE(shown(r));
    EXPECT_LT(tl.content_height(), h_open);
    tl.select(zio, false);
    settle();
    {
        const auto anchors = tl.flow_anchors(F);
        ASSERT_EQ(anchors.size(), 2);
        EXPECT_GT(anchors[1].pos.y, gy);  // (the header row's middle)
        EXPECT_LT(anchors[1].pos.y, gy + ImGui::GetFontSize() * 1.5f);
    }
    // A click on the strip expands it again, as does revealing one of its zones.
    frame(app, &strip);
    frame(app, &strip, 0, false);
    frame(app, &strip, 0, true);
    settle();
    EXPECT_TRUE(group().open);
    tl.set_thread_group_open(0, "worker", false);
    settle();
    EXPECT_FALSE(shown(zw3));
    tl.reveal(zw3);
    for (int i = 0; i < 60; ++i) frame(app);
    EXPECT_TRUE(group().open);
    EXPECT_TRUE(shown(zw3));
    // All groups of the process at once (the process menu).
    tl.set_thread_groups_open(0, false);
    settle();
    EXPECT_FALSE(group().open);
    tl.set_thread_groups_open(0, true);
    settle();
    EXPECT_TRUE(group().open);

    // Hide idle tracks: the group stays while one of its threads has something in view; idle ones are left out.
    tl.clear_selection();
    tl.set_auto_fit(false);
    const int64_t off = m.stream(0).display_offset();
    tl.set_view(off + 1010, 40.0 / tl.area_width());  // [1010, 1050]: only the first worker (and main) busy
    settle();
    gi = group();
    EXPECT_TRUE(gi.laid_out);
    EXPECT_EQ(gi.shown, 1);
    EXPECT_TRUE(shown(zw2));
    tl.set_view(off + 150, 100.0 / tl.area_width());  // [150, 250]: no worker busy
    settle();
    EXPECT_FALSE(group().laid_out);
    tl.fit_all(false);
    settle();
    EXPECT_TRUE(group().laid_out);

    // Hiding the name hides the group; pinning the name takes its threads to the band (no group left).
    tl.set_name_hidden(false, "worker", true);
    settle();
    EXPECT_FALSE(group().laid_out);
    tl.set_name_hidden(false, "worker", false);
    tl.set_thread_name_pinned("worker", true);
    settle();
    EXPECT_TRUE(tl.thread_groups(0).empty());
    EXPECT_TRUE(tl.track_in_band(zw2.track));
    tl.set_thread_name_pinned("worker", false);
    settle();
    EXPECT_TRUE(group().laid_out);
}

// ---------------------------------------------------------------------------------------------------------------
// Authentication (PROTOCOL 3.3): the prompt, the stored credentials, the command line's and the environment's
// ---------------------------------------------------------------------------------------------------------------
namespace {

namespace proto = svkt::proto;
using svkt::test::MockProducer;
using Field = AuthPrompt::Field;

// The environment of an authentication test: no SVKT_AUTH_* credentials, and the configuration directory (where the
// default key file would be) an empty temporary directory.
struct AuthEnv {
    std::filesystem::path dir;
    svkt::test::EnvOverride user{"SVKT_AUTH_USER", ""}, password{"SVKT_AUTH_PASSWORD", ""},
        token{"SVKT_AUTH_TOKEN", ""}, key{"SVKT_AUTH_KEY", ""};
    svkt::test::EnvOverride config;  // APPDATA (Windows) or XDG_CONFIG_HOME
    explicit AuthEnv(const char* name)
        : dir(std::filesystem::temp_directory_path() /
              ("svkt_viewer_auth_" + std::string(name) + "_" + std::to_string(current_pid()))),
#ifdef _WIN32
          config("APPDATA", FileDialog::to_utf8(dir))
#else
          config("XDG_CONFIG_HOME", FileDialog::to_utf8(dir))
#endif
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }
    ~AuthEnv() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    AuthEnv(const AuthEnv&) = delete;
    AuthEnv& operator=(const AuthEnv&) = delete;
};

// Frames until pred() holds (a hang guard of 10 s): the connection's network thread works meanwhile.
template <class Pred>
bool frames_until(App& app, Pred pred, int timeout_ms = 10000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        frame(app);
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

// Frames for a while; false as soon as pred() holds.
template <class Pred>
bool frames_never(App& app, Pred pred, int ms) {
    return !frames_until(app, pred, ms);
}

// The session's state for a failure message.
std::string describe(App& app, const std::string& ep) {
    const auto st = app.session_status(ep);
    if (!st) return "no session for " + ep;
    return std::string("state ") + conn_state_name(st->state) + ", auth outcome " +
           std::to_string(int(st->auth.outcome)) + ", used " + std::to_string(st->auth.used) + ", error '" + st->error +
           "', prompt " + (app.auth_prompt().is_open() ? "open" : "closed");
}

bool streaming(App& app, const std::string& ep) {
    const auto st = app.session_status(ep);
    return st && st->state == ConnState::Streaming && st->auth.outcome == AuthOutcome::Accepted;
}

bool ended(App& app, const std::string& ep) {
    const auto st = app.session_status(ep);
    return st && (st->state == ConnState::Failed || st->state == ConnState::Closed);
}

// Opens the context menu of the session row number i of Live sessions with a right-click: the left edge of the
// Sources panel is tried from the top down until that row's menu is open.
bool open_session_menu(App& app, int i) {
    ImGuiContext& g = *GImGui;
    ImGuiWindow* src = nullptr;
    for (ImGuiWindow* w : g.Windows)
        if (std::strstr(w->Name, "##sources")) src = w;
    if (!src) return false;
    const int row_id = i + 1000;  // (PushID in draw_sources_panel)
    const ImGuiID menu = ImHashStr("##session_ctx", 0, ImHashData(&row_id, sizeof(row_id), src->ID));
    for (float y = src->Pos.y + 4; y < src->Pos.y + src->Size.y; y += 4) {
        const ImVec2 m(src->Pos.x + 14, y);
        frame(app, &m);
        frame(app, &m, 1, false);
        frame(app, &m, 1, true);
        frame(app, &m);
        if (ImGui::IsPopupOpen(menu, ImGuiPopupFlags_None)) return true;
        if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) key(app, ImGuiKey_Escape);  // (another item's menu)
    }
    return false;
}

// True when Dear ImGui's own copies of edited text hold s.
bool imgui_text_state_holds(const std::string& s) {
    auto holds = [&](const ImVector<char>& v) {
        return v.Data && std::string_view(v.Data, size_t(v.Capacity)).find(s) != std::string_view::npos;
    };
    const ImGuiContext& g = *GImGui;
    return holds(g.InputTextState.TextA) || holds(g.InputTextState.TextToRevertTo) ||
           holds(g.InputTextState.CallbackTextBackup) || holds(g.InputTextDeactivatedState.TextA);
}

}  // namespace

// headless UI: authentication prompt: only the offered fields; a refused token asks again with an empty field; Cancel
// leaves the session with its error; the row's menu asks again; the right token streams; Reconnect reuses it
TEST(ViewerUi, HeadlessUIAuthenticationPromptTokenRefusedCancelCredentialsMenuAcceptedReconnect) {
    AuthEnv env("prompt");
    MockProducer::Auth au;
    au.require = true;
    au.methods = {uint8_t(proto::AuthMethod::Token)};
    au.token = "right-token";
    MockProducer mock(MockProducer::Mode::Normal, 0, au);
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    AuthPrompt& p = app.auth_prompt();
    const std::string ep = "127.0.0.1:" + std::to_string(mock.port);
    ASSERT_TRUE(app.connect(ep));

    // Nothing to send: the prompt opens, with only the token field; nothing was sent.
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); }));
    frame(app);
    EXPECT_EQ(p.request().endpoint, ep);
    EXPECT_TRUE(p.shows(Field::Token));
    EXPECT_FALSE(p.shows(Field::User) || p.shows(Field::Password) || p.shows(Field::KeyFile));
    EXPECT_STREQ(p.reason(), "The producer requires authentication.");
    EXPECT_EQ(mock.auth_responses.load(), 0);
    EXPECT_TRUE(ended(app, ep));

    // Typed into the token field (it has the keyboard), confirmed with Enter: refused, so the prompt comes back with
    // "Authentication failed" and an empty token field.
    ImGui::GetIO().AddInputCharactersUTF8("wrong-token");
    frame(app);
    EXPECT_EQ(p.text(Field::Token), "wrong-token");
    key(app, ImGuiKey_Enter);
    EXPECT_FALSE(p.is_open());
    EXPECT_FALSE(imgui_text_state_holds("wrong-token"));  // (wiped with the prompt's buffers)
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); }));
    frame(app);
    EXPECT_STREQ(p.reason(), "Authentication failed.");
    EXPECT_EQ(p.text(Field::Token), "");
    ASSERT_EQ(mock.received().size(), 1u);
    EXPECT_EQ(mock.received()[0].token, "wrong-token");
    ASSERT_NE(app.stored_auth(ep), nullptr);
    EXPECT_TRUE(app.stored_auth(ep)->token.empty());  // (a refused token is not kept)

    // Cancel: the prompt does not come back by itself; the session shows its error.
    p.press_cancel();
    frame(app);
    EXPECT_FALSE(p.is_open());
    EXPECT_TRUE(frames_never(app, [&] { return p.is_open(); }, 300));
    const auto st = app.session_status(ep);
    ASSERT_TRUE(st.has_value());
    EXPECT_EQ(st->state, ConnState::Failed);
    EXPECT_EQ(st->auth.outcome, AuthOutcome::Refused);
    EXPECT_FALSE(st->error.empty());

    // The session row's context menu: Credentials... asks again.
    ASSERT_TRUE(open_session_menu(app, 0));
    {
        const ImGuiWindow* menu = GImGui->OpenPopupStack[0].Window;
        ASSERT_NE(menu, nullptr);
        const ImVec2 item(menu->ContentRegionRect.Min.x + 10,
                          menu->ContentRegionRect.Min.y + ImGui::GetFontSize() * 0.5f);
        frame(app, &item);
        frame(app, &item, 0, false);
        frame(app, &item, 0, true);
        frame(app, &item);
    }
    ASSERT_TRUE(p.is_open());
    EXPECT_STREQ(p.reason(), "Authentication failed.");
    EXPECT_EQ(p.text(Field::Token), "");

    // The right token (typed: the empty field has the keyboard again): streaming, no prompt; the entry keeps the
    // method that worked.
    frame(app);
    ImGui::GetIO().AddInputCharactersUTF8("right-token");
    frame(app);
    EXPECT_EQ(p.text(Field::Token), "right-token");
    p.press_connect();
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_FALSE(p.is_open());
    ASSERT_TRUE(frames_until(app, [&] { return app.stored_auth(ep)->method != 0; }));
    EXPECT_EQ(app.stored_auth(ep)->method, uint8_t(proto::AuthMethod::Token));
    EXPECT_EQ(app.session_status(ep)->auth.used, uint8_t(proto::AuthMethod::Token));

    // Reconnect reuses the stored entry: no prompt.
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    ASSERT_TRUE(app.reconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_FALSE(p.is_open());
    const auto got = mock.received();
    ASSERT_EQ(got.size(), 3u);
    EXPECT_EQ(got[1].token, "right-token");
    EXPECT_EQ(got[2].token, "right-token");
    EXPECT_TRUE(got[2].accepted);

    // Nothing secret in the log or the settings file's text.
    for (const std::string& line : app.log_lines()) {
        EXPECT_EQ(line.find("right-token"), std::string::npos) << line;
        EXPECT_EQ(line.find("wrong-token"), std::string::npos) << line;
    }
    const std::string ini = format_prefs(app.timeline().settings);
    EXPECT_EQ(ini.find("right-token"), std::string::npos);
    EXPECT_EQ(ini.find("wrong-token"), std::string::npos);
}

// headless UI: authentication: the environment's token is sent to a command-line endpoint by itself; another endpoint
// (discovered or typed in) gets a prompt prefilled with it, and nothing is sent before the user confirms
TEST(ViewerUi, HeadlessUIAuthenticationEnvironmentTokenOnlyForCommandLineEndpointsPrefillsThePromptOtherwise) {
    AuthEnv env("environment");
    svkt::test::EnvOverride token("SVKT_AUTH_TOKEN", "env-token");
    MockProducer::Auth au;
    au.require = true;
    au.methods = {uint8_t(proto::AuthMethod::Token)};
    au.token = "env-token";
    MockProducer mock(MockProducer::Mode::Normal, 0, au);
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    AuthPrompt& p = app.auth_prompt();
    const std::string ep = "127.0.0.1:" + std::to_string(mock.port);

    ASSERT_TRUE(app.connect(ep));  // (as a discovery row's connect button, or the address field)
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); }));
    frame(app);
    EXPECT_EQ(p.text(Field::Token), "env-token");
    EXPECT_EQ(mock.auth_responses.load(), 0);
    EXPECT_EQ(app.session_status(ep)->auth.outcome, AuthOutcome::NoCredentials);
    p.press_cancel();
    frame(app);

    ASSERT_TRUE(app.connect(ep, /*command_line=*/true));
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_FALSE(p.is_open());
    ASSERT_EQ(mock.received().size(), 1u);
    EXPECT_EQ(mock.received()[0].token, "env-token");
    EXPECT_TRUE(frames_never(app, [&] { return p.is_open(); }, 200));  // (the cancelled session does not ask again)
    EXPECT_EQ(app.stored_auth(ep), nullptr);                           // (only the prompt stores credentials)
}

// headless UI: authentication: in automated runs (--screenshot, --selftest) no prompt: the session shows its error
TEST(ViewerUi, HeadlessUIAuthenticationNoPromptInAutomatedRuns) {
    AuthEnv env("automated");
    MockProducer::Auth au;
    au.require = true;
    au.methods = {uint8_t(proto::AuthMethod::Password)};
    au.user = "op";
    au.password = "pw";
    MockProducer mock(MockProducer::Mode::Normal, 0, au);
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    ao.auth_prompt = false;
    App app(ao);
    const std::string ep = "127.0.0.1:" + std::to_string(mock.port);
    ASSERT_TRUE(app.connect(ep, true));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    EXPECT_TRUE(frames_never(app, [&] { return app.auth_prompt().is_open(); }, 200));
    const auto st = app.session_status(ep);
    EXPECT_EQ(st->auth.outcome, AuthOutcome::NoCredentials);
    EXPECT_NE(st->error.find("requires authentication"), std::string::npos) << st->error;
    EXPECT_FALSE(app.prompt_credentials(ep));
    EXPECT_EQ(mock.auth_responses.load(), 0);
}

// headless UI: authentication: a key file entered in the prompt logs in and is kept in the settings (the one
// credential that is); the password fields are shown too, the token field is not
TEST(ViewerUi, HeadlessUIAuthenticationKeyFileFromThePromptIsKeptInTheSettings) {
    AuthEnv env("key");
    const svkt::auth::Key32 seed = svkt::test::test_seed(0x23);
    svkt::auth::Key32 pub{};
    svkt::auth::ed25519_public_key(seed, pub);
    const std::filesystem::path key_path = env.dir / "keys" / "viewer key";
    std::filesystem::create_directories(key_path.parent_path());
    std::ofstream(key_path, std::ios::binary) << svkt::test::openssh_key_file(seed);
    MockProducer::Auth au;
    au.require = true;
    au.methods = {uint8_t(proto::AuthMethod::Password), uint8_t(proto::AuthMethod::Ed25519)};
    au.user = "op";
    au.password = "pw";
    au.keys = {pub};
    MockProducer mock(MockProducer::Mode::Normal, 0, au);
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    AuthPrompt& p = app.auth_prompt();
    const std::string ep = "127.0.0.1:" + std::to_string(mock.port);
    ASSERT_TRUE(app.connect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); }));
    frame(app);
    EXPECT_TRUE(p.shows(Field::User) && p.shows(Field::Password) && p.shows(Field::KeyFile));
    EXPECT_FALSE(p.shows(Field::Token));
    EXPECT_EQ(p.text(Field::KeyFile), "");  // (no key file in the settings; the default one does not exist)
    p.set_text(Field::KeyFile, FileDialog::to_utf8(key_path));
    p.press_connect();
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    ASSERT_FALSE(mock.received().empty());
    EXPECT_EQ(mock.received().back().method, uint8_t(proto::AuthMethod::Ed25519));
    EXPECT_EQ(mock.received().back().public_key, pub);
    ASSERT_TRUE(frames_until(app, [&] { return !app.timeline().settings.auth_key_file.empty(); }));
    EXPECT_EQ(app.timeline().settings.auth_key_file, FileDialog::to_utf8(key_path));
    EXPECT_EQ(app.stored_auth(ep)->method, uint8_t(proto::AuthMethod::Ed25519));
    // A later endpoint without an entry uses the settings' key file (any endpoint, not only command-line ones).
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    ASSERT_TRUE(app.connect("localhost:" + std::to_string(mock.port)));
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, "localhost:" + std::to_string(mock.port)); }));
    EXPECT_FALSE(p.is_open());
    EXPECT_EQ(mock.received().back().method, uint8_t(proto::AuthMethod::Ed25519));
}

// headless UI: authentication: the settings' key file that does not load (moved, half typed) fails the connection
// before anything is sent: the prompt says why under its reason line, and with the field cleared the token logs in
TEST(ViewerUi, HeadlessUIAuthenticationPromptShowsWhyTheKeyFileCouldNotBeUsed) {
    AuthEnv env("badkey");
    MockProducer::Auth au;
    au.require = true;
    au.methods = {uint8_t(proto::AuthMethod::Token), uint8_t(proto::AuthMethod::Ed25519)};
    au.token = "tok";
    MockProducer mock(MockProducer::Mode::Normal, 0, au);
    Headless h;
    AppOptions ao;
    ao.discovery = false;
    App app(ao);
    AuthPrompt& p = app.auth_prompt();
    const std::string missing = FileDialog::to_utf8(env.dir / "moved" / "id_ed25519");
    app.timeline().settings.auth_key_file = missing;
    const std::string ep = "127.0.0.1:" + std::to_string(mock.port);
    ASSERT_TRUE(app.connect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
    frame(app);
    EXPECT_STREQ(p.reason(), "The producer requires authentication.");
    EXPECT_EQ(p.request().error, "key file " + missing + " does not exist");
    EXPECT_EQ(p.text(Field::KeyFile), missing);
    EXPECT_EQ(mock.auth_responses.load(), 0);
    // The token field (empty: it has the keyboard) typed, the key file field cleared: the token goes.
    ImGui::GetIO().AddInputCharactersUTF8("tok");
    frame(app);
    p.set_text(Field::KeyFile, "");
    p.press_connect();
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_EQ(mock.received().back().method, uint8_t(proto::AuthMethod::Token));
}

// headless UI: authentication: a stored token goes by itself only to the producer that accepted it, as the endpoint's
// discovery rows tell: Reconnect to the same instance sends it; when another process has the port, the prompt asks
// (prefilled, saying so) and nothing is sent before the user confirms
TEST(ViewerUi, HeadlessUIAuthenticationStoredTokenGoesByItselfOnlyToTheProducerThatAcceptedIt) {
    AuthEnv env("instance");
    MockProducer::Auth au;
    au.require = true;
    au.methods = {uint8_t(proto::AuthMethod::Token)};
    au.token = "right-token";
    MockProducer mock(MockProducer::Mode::Normal, 0, au);
    const std::filesystem::path registry = env.dir / "registry";
    std::filesystem::create_directories(registry);
    // A registry file of a producer on the mock's port (this process's pid: a live process).
    const auto announce = [&](uint64_t instance) {
        for (const auto& f : std::filesystem::directory_iterator(registry)) std::filesystem::remove(f.path());
        Announcement a;
        a.protocol_version = proto::kVersion;
        a.tcp_port = mock.port;
        a.pid = current_pid();
        a.instance_id = instance;
        a.process_name = "mock";
        a.host_name = "here";
        a.clock_domain_id = "mock-domain";
        const std::vector<uint8_t> bytes = encode_announcement(a);
        char name[32];
        std::snprintf(name, sizeof(name), "%016llx.ann", static_cast<unsigned long long>(instance));
        std::ofstream(registry / name, std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    };
    Headless h;
    AppOptions ao;
    ao.multicast = false;
    ao.registry_dir = FileDialog::to_utf8(registry);
    App app(ao);
    AuthPrompt& p = app.auth_prompt();
    const std::string ep = "127.0.0.1:" + std::to_string(mock.port);
    const auto shows_instance = [&](uint64_t instance) {
        for (const ProducerInfo& pi : app.discovery()->producers())
            if (pi.endpoint() == ep && pi.ann.instance_id == instance) return true;
        return false;
    };
    announce(0x5151);  // (the instance the mock's Hello says)
    ASSERT_NE(app.discovery(), nullptr);
    ASSERT_TRUE(frames_until(app, [&] { return shows_instance(0x5151); }));

    // Entered in the prompt and accepted.
    ASSERT_TRUE(app.connect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); }));
    frame(app);
    EXPECT_FALSE(p.request().other_process);
    ImGui::GetIO().AddInputCharactersUTF8("right-token");
    frame(app);
    p.press_connect();
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    ASSERT_TRUE(frames_until(app, [&] { return app.stored_auth(ep)->method != 0; }));

    // Reconnect to the same instance: sent without asking.
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    ASSERT_TRUE(app.reconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_FALSE(p.is_open());
    ASSERT_EQ(mock.received().size(), 2u);

    // Another process on that port now: the token is held back, the prompt asks, prefilled.
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    mock.instance_id = 0x7777;
    announce(0x7777);
    ASSERT_TRUE(frames_until(app, [&] { return shows_instance(0x7777) && !shows_instance(0x5151); }));
    ASSERT_TRUE(app.reconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
    frame(app);
    EXPECT_EQ(mock.received().size(), 2u);
    EXPECT_EQ(app.session_status(ep)->auth.outcome, AuthOutcome::NoCredentials);
    EXPECT_TRUE(p.request().other_process);
    EXPECT_EQ(p.request().accepted_pid, 4242u);  // (the pid the mock's Hello says)
    EXPECT_EQ(p.text(Field::Token), "right-token");
    bool logged = false;
    for (const std::string& line : app.log_lines())
        logged = logged || line.find("not the producer the stored credentials were given to") != std::string::npos;
    EXPECT_TRUE(logged);
    // Confirmed: sent, and bound to the new instance (Reconnect sends it by itself again).
    p.press_connect();
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    ASSERT_EQ(mock.received().size(), 3u);
    EXPECT_EQ(mock.received()[2].token, "right-token");
    ASSERT_TRUE(frames_until(app, [&] { return app.stored_auth(ep)->method != 0; }));
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    ASSERT_TRUE(app.reconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_FALSE(p.is_open());
    EXPECT_EQ(mock.received().size(), 4u);

    // The producer's row is gone (it exited; what answers there now is not known): asked again.
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    for (const auto& f : std::filesystem::directory_iterator(registry)) std::filesystem::remove(f.path());
    ASSERT_TRUE(frames_until(app, [&] { return !shows_instance(0x7777); }));
    ASSERT_TRUE(app.reconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
    EXPECT_TRUE(p.request().other_process);
    EXPECT_EQ(mock.received().size(), 4u);
    p.press_cancel();
    frame(app);
}

namespace {
// Adds the announcement of a producer on `port` (this process's pid: a live process) to the registry's files.
void announce_also(const std::filesystem::path& registry, uint16_t port, uint64_t instance) {
    Announcement a;
    a.protocol_version = proto::kVersion;
    a.tcp_port = port;
    a.pid = current_pid();
    a.instance_id = instance;
    a.process_name = "mock";
    a.host_name = "here";
    a.clock_domain_id = "mock-domain";
    const std::vector<uint8_t> bytes = encode_announcement(a);
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.ann", static_cast<unsigned long long>(instance));
    std::ofstream(registry / name, std::ios::binary)
        .write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

// Replaces the registry's files by that announcement.
void announce_only(const std::filesystem::path& registry, uint16_t port, uint64_t instance) {
    for (const auto& f : std::filesystem::directory_iterator(registry)) std::filesystem::remove(f.path());
    announce_also(registry, port, instance);
}

bool shows_instance(App& app, const std::string& ep, uint64_t instance) {
    for (const ProducerInfo& pi : app.discovery()->producers())
        if (pi.endpoint() == ep && pi.ann.instance_id == instance) return true;
    return false;
}
}  // namespace

// headless UI: authentication: a token confirmed in the prompt is bound to the process the prompt showed also when no
// Hello accepts it (the producer could not check it, or was busy): Reconnect to that instance sends it, and once
// another instance has the address the prompt asks and nothing is sent. Confirmed without a discovery row, it goes
// to the prompt's connection only: after a session that ended without a Hello, Reconnect asks first.
TEST(ViewerUi, HeadlessUIAuthenticationCredentialsAreBoundWhenConfirmedNotOnlyWhenAccepted) {
    AuthEnv env("bind");
    struct Case {
        const char* name;
        bool busy, row;
    };
    int n = 0;
    for (const Case c : {Case{"unavailable", false, true}, Case{"busy", true, true},
                         Case{"unavailable, no row", false, false}, Case{"busy, no row", true, false}}) {
        SCOPED_TRACE(c.name);
        MockProducer::Auth au;
        au.require = true;
        au.methods = {uint8_t(proto::AuthMethod::Token)};
        au.token = "tok";
        if (!c.busy) {
            au.error_code = uint32_t(proto::ErrorCode::AuthUnavailable);
            au.error_text = "the check timed out";
        }
        MockProducer mock(c.busy ? MockProducer::Mode::Busy : MockProducer::Mode::Normal, 0, au);
        const std::filesystem::path registry = env.dir / ("registry" + std::to_string(++n));
        std::filesystem::create_directories(registry);
        Headless h;
        AppOptions ao;
        ao.multicast = false;
        ao.registry_dir = FileDialog::to_utf8(registry);
        App app(ao);
        AuthPrompt& p = app.auth_prompt();
        const std::string ep = "127.0.0.1:" + std::to_string(mock.port);
        if (c.row) {
            announce_only(registry, mock.port, 0x5151);
            ASSERT_TRUE(frames_until(app, [&] { return shows_instance(app, ep, 0x5151); }));
        }
        ASSERT_TRUE(app.connect(ep));
        ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
        frame(app);
        ImGui::GetIO().AddInputCharactersUTF8("tok");
        frame(app);
        p.press_connect();
        ASSERT_TRUE(frames_until(app, [&] { return !p.is_open(); }));
        ASSERT_TRUE(frames_until(app, [&] { return mock.auth_responses.load() == 1 && ended(app, ep); }))
            << describe(app, ep);
        EXPECT_EQ(app.session_status(ep)->auth.outcome, c.busy ? AuthOutcome::Accepted : AuthOutcome::Unavailable);
        EXPECT_FALSE(app.session_status(ep)->have_hello);
        if (!c.busy) {  // (the prompt comes back for a session from the prompt that the producer could not check)
            ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
            p.press_cancel();
            frame(app);
        }
        if (c.row) {
            // The same instance: sent by itself.
            ASSERT_TRUE(app.reconnect(ep));
            ASSERT_TRUE(frames_until(app, [&] { return mock.auth_responses.load() == 2 && ended(app, ep); }))
                << describe(app, ep);
            EXPECT_FALSE(p.is_open());
            // Another instance has the address now.
            mock.instance_id = 0x7777;
            announce_only(registry, mock.port, 0x7777);
            ASSERT_TRUE(
                frames_until(app, [&] { return shows_instance(app, ep, 0x7777) && !shows_instance(app, ep, 0x5151); }));
        }
        const int sent = mock.auth_responses.load();
        ASSERT_TRUE(app.reconnect(ep));
        ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
        frame(app);
        EXPECT_EQ(mock.auth_responses.load(), sent);
        EXPECT_EQ(app.session_status(ep)->auth.outcome, AuthOutcome::NoCredentials);
        EXPECT_EQ(p.request().other_process, c.row);
        EXPECT_EQ(p.request().not_accepted, !c.row);  // (its own line: not accepted yet)
        EXPECT_EQ(p.text(Field::Token), "tok");       // (prefilled: held back, not dropped)
        EXPECT_TRUE(frames_never(app, [&] { return mock.auth_responses.load() != sent; }, 100));
        p.press_cancel();
        frame(app);
    }
}

// headless UI: authentication: a discovery row that appears only after the Hello accepted the token (a typed-in
// address, announced later) binds it to that instance: once the row is gone, Reconnect asks and sends nothing
TEST(ViewerUi, HeadlessUIAuthenticationARowThatAppearsAfterTheHelloBindsTheToken) {
    AuthEnv env("latch");
    MockProducer::Auth au;
    au.require = true;
    au.methods = {uint8_t(proto::AuthMethod::Token)};
    au.token = "tok";
    MockProducer mock(MockProducer::Mode::Normal, 0, au);
    const std::filesystem::path registry = env.dir / "registry";
    std::filesystem::create_directories(registry);
    Headless h;
    AppOptions ao;
    ao.multicast = false;
    ao.registry_dir = FileDialog::to_utf8(registry);
    App app(ao);
    AuthPrompt& p = app.auth_prompt();
    const std::string ep = "127.0.0.1:" + std::to_string(mock.port);
    ASSERT_TRUE(app.connect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
    frame(app);
    ImGui::GetIO().AddInputCharactersUTF8("tok");
    frame(app);
    p.press_connect();
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    ASSERT_TRUE(frames_until(app, [&] { return app.stored_auth(ep)->method != 0; }));
    // No row yet: Reconnect sends it by itself (nothing to check against).
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    ASSERT_TRUE(app.reconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_EQ(mock.auth_responses.load(), 2);
    // The row of the accepted instance appears, then goes.
    announce_only(registry, mock.port, 0x5151);
    ASSERT_TRUE(frames_until(app, [&] { return shows_instance(app, ep, 0x5151); }));
    frame(app);
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    for (const auto& f : std::filesystem::directory_iterator(registry)) std::filesystem::remove(f.path());
    ASSERT_TRUE(frames_until(app, [&] { return !shows_instance(app, ep, 0x5151); }));
    ASSERT_TRUE(app.reconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
    EXPECT_TRUE(p.request().other_process);
    EXPECT_EQ(mock.auth_responses.load(), 2);
    p.press_cancel();
    frame(app);
}

// headless UI: authentication: rows of two instances on the endpoint (a restarted producer's stale row next to the
// new one, until it expires): a confirm in the prompt sends the token once, on the prompt's connection, and the
// session streams (bound to the prompt's row, the other row would hold it back and the prompt would come back)
TEST(ViewerUi, HeadlessUIAuthenticationAConfirmWithRowsOfTwoInstancesSendsOnceAndStreams) {
    AuthEnv env("tworows");
    MockProducer::Auth au;
    au.require = true;
    au.methods = {uint8_t(proto::AuthMethod::Token)};
    au.token = "tok";
    MockProducer mock(MockProducer::Mode::Normal, 0, au);
    const std::filesystem::path registry = env.dir / "registry";
    std::filesystem::create_directories(registry);
    Headless h;
    AppOptions ao;
    ao.multicast = false;
    ao.registry_dir = FileDialog::to_utf8(registry);
    App app(ao);
    AuthPrompt& p = app.auth_prompt();
    const std::string ep = "127.0.0.1:" + std::to_string(mock.port);
    announce_only(registry, mock.port, 0x1111);  // (stale: the mock's Hello says 0x5151)
    announce_also(registry, mock.port, 0x5151);
    ASSERT_TRUE(frames_until(app, [&] { return shows_instance(app, ep, 0x1111) && shows_instance(app, ep, 0x5151); }));
    ASSERT_TRUE(app.connect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return p.is_open(); })) << describe(app, ep);
    frame(app);
    EXPECT_TRUE(p.request().row);
    ImGui::GetIO().AddInputCharactersUTF8("tok");
    frame(app);
    p.press_connect();
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_FALSE(p.is_open());
    EXPECT_EQ(mock.auth_responses.load(), 1);
    ASSERT_EQ(mock.received().size(), 1u);
    EXPECT_EQ(mock.received()[0].token, "tok");
    EXPECT_TRUE(frames_never(app, [&] { return p.is_open(); }, 100));
    EXPECT_EQ(mock.auth_responses.load(), 1);
    // The Hello bound it to the instance that accepted it: with the stale row gone, Reconnect sends it by itself.
    ASSERT_TRUE(frames_until(app, [&] { return app.stored_auth(ep)->method != 0; }));
    ASSERT_TRUE(app.disconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return ended(app, ep); }));
    announce_only(registry, mock.port, 0x5151);
    ASSERT_TRUE(frames_until(app, [&] { return !shows_instance(app, ep, 0x1111) && shows_instance(app, ep, 0x5151); }));
    ASSERT_TRUE(app.reconnect(ep));
    ASSERT_TRUE(frames_until(app, [&] { return streaming(app, ep); })) << describe(app, ep);
    EXPECT_FALSE(p.is_open());
    EXPECT_EQ(mock.auth_responses.load(), 2);
}

// authentication prompt: the permission to send in clear is asked for a network peer only, and the buffers are wiped
// when it closes
TEST(ViewerUi, AuthPromptCleartextOnlyForANetworkPeerBuffersWipedOnClose) {
    Headless h;
    auto run = [](AuthPrompt& p) {
        AuthPrompt::Result r = AuthPrompt::Result::None;
        for (int i = 0; i < 3 && r == AuthPrompt::Result::None; ++i) {
            ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
            ImGui::NewFrame();
            ImGui::Begin("##host");
            ImGui::End();
            r = p.draw();
            ImGui::Render();
        }
        return r;
    };
    for (const bool network : {true, false}) {
        AuthPrompt p;
        AuthPrompt::Request r;
        r.endpoint = network ? "10.0.0.5:47474" : "127.0.0.1:47474";
        r.offered = 1u << unsigned(proto::AuthMethod::Token);
        r.network = network;
        r.values.token = "t0k3n";
        r.values.key_file = "id";
        p.open(r);
        EXPECT_TRUE(p.request().values.token.empty());  // (the request keeps no secret)
        EXPECT_EQ(p.text(Field::Token), "t0k3n");
        p.set_cleartext_allowed(true);  // (the checkbox; only shown for a network peer)
        p.press_connect();
        EXPECT_EQ(run(p), AuthPrompt::Result::Connect);
        EXPECT_FALSE(p.is_open());
        EXPECT_EQ(p.text(Field::Token), "");
        const AuthOptions v = p.take_values();
        EXPECT_EQ(v.token, "t0k3n");
        EXPECT_TRUE(v.username.empty() && v.password.empty());  // (fields not shown are not taken)
        EXPECT_EQ(v.key_file, "id");
        EXPECT_TRUE(v.use_default_keys);
        EXPECT_EQ(v.allow_cleartext_network, network);
        EXPECT_EQ(v.method, 0);
    }
    AuthPrompt p;
    AuthPrompt::Request r;
    r.endpoint = "127.0.0.1:1";
    r.offered = 1u << unsigned(proto::AuthMethod::Password);
    r.values.password = "secret";
    p.open(r);
    p.press_cancel();
    EXPECT_EQ(run(p), AuthPrompt::Result::Cancel);
    EXPECT_EQ(p.text(Field::Password), "");
    EXPECT_TRUE(p.take_values().password.empty());
}
