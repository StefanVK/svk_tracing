// Multi-stream file round trip (save_svkt -> reload) and Chrome JSON export validity.
#include "builder.hpp"
#include "temp_path.hpp"

#include <gtest/gtest.h>
#include <svkt/reader/decoder.hpp>
#include <svkt/reader/export.hpp>
#include <svkt/reader/file.hpp>
#include <svkt/reader/model.hpp>

#include <clocale>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#endif

using namespace svkt::reader;
using svkt::test::Builder;
using svkt::test::TestArg;
namespace P = svkt::proto;

namespace {

constexpr uint64_t kReal = 1700000000000000000ull;

std::vector<uint8_t> two_stream_file() {
    std::vector<uint8_t> f;
    P::write_file_header(f);
    for (uint32_t sidx = 0; sidx < 2; ++sidx) {
        Builder b;
        b.hello(100 + sidx, 0.5, sidx == 0 ? "dom-A" : "dom-B", 10 + sidx, sidx == 0 ? "alpha" : "beta");
        // Stream 0 has a SystemInfo with a repeated key (the last value counts); stream 1 none.
        if (sidx == 0)
            b.system_info({{"os", "Test \"OS\""}, {"ram_bytes", "1"}, {"x-key", "v"}, {"ram_bytes", "2048"}});
        b.clock(2000, 1000, kReal + 1000);
        b.clock(2000000002000ull, 1000000001000ull, kReal + 1000000001000ull);
        b.history_begin(1);
        b.str(1, "work");
        b.str(2, "sub");
        b.str(3, "k");
        b.str(4, "queue");
        b.str(5, "cam \"0\"\n\x01");
        b.str(6, "fl");
        b.loc(1, 1, 0, 0, 1, 0x00ff00, 2);
        b.loc(2, 2, 0, 0, 2, 0, 0);
        b.track(1, P::TrackKind::Thread, "main", 111);
        b.track(2, P::TrackKind::Fiber, "fib", 0, 1);
        b.begin_events(1);
        const uint64_t fid = P::make_flow_id(100, 1);
        for (int i = 0; i < 20; ++i) {
            uint64_t t = 10000 + uint64_t(i) * 10000;
            b.zone(0, 1, 2, 0, t + 1000, t + 2000);
            b.zone(2, 0, 1, 0, t, t + 8000, sidx == 0 && i == 3 ? svkt::test::Flows{{1, fid}} : svkt::test::Flows{},
                   {TestArg::I(3, i), TestArg::S(3, "s\"q")});
        }
        if (sidx == 1) b.flow(3, fid, 31500);  // end of the cross-process flow, binds to the depth-1 zone
        b.fiber_slice(2, 1, 13000, 14000);
        b.instant(1, 0, 2, 15000, {}, {TestArg::F(3, 0.25)});
        b.counter(4, 16000, 1.5);
        b.counter(4, 17000, 2.5);
        b.message(18000, "log line \xff bad utf8");
        b.frame(5, 19000);
        b.end_events();
        b.begin_events(2);
        b.zone(1, 0, 2, 0, 13100, 13900);
        b.end_events();
        b.begin_events(1);
        b.open_zone(2, 0, 1, 0, 500000);
        b.end_events();
        b.dropped(1, 9, 3000, 4000);
        b.tier(1, 0, 0, 2000, 500000, 0);
        b.history_end();
        b.time_offset(sidx == 1 ? 1234 : 0);
        b.append_to_file(f, sidx);
    }
    return f;
}

// Minimal strict JSON parser: validates syntax and collects "ph" values of traceEvents.
struct Json {
    const std::string& s;
    size_t i = 0;
    bool ok = true;
    std::map<std::string, int> ph_counts;
    explicit Json(const std::string& str) : s(str) {}
    void ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i;
    }
    bool lit(const char* l) {
        size_t n = std::strlen(l);
        if (s.compare(i, n, l) == 0) {
            i += n;
            return true;
        }
        return false;
    }
    bool string(std::string* out) {
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        while (i < s.size() && s[i] != '"') {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (c < 0x20) return false;
            if (c == '\\') {
                ++i;
                if (i >= s.size()) return false;
                char e = s[i];
                if (e == 'u') {
                    for (int k = 1; k <= 4; ++k)
                        if (i + size_t(k) >= s.size() || !std::isxdigit(static_cast<unsigned char>(s[i + size_t(k)])))
                            return false;
                    i += 4;
                } else if (!std::strchr("\"\\/bfnrt", e)) {
                    return false;
                }
                if (out) out->push_back('?');
            } else if (out) {
                out->push_back(char(c));
            }
            ++i;
        }
        if (i >= s.size()) return false;
        ++i;
        return true;
    }
    bool number() {
        size_t st = i;
        if (i < s.size() && s[i] == '-') ++i;
        while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.' || s[i] == 'e' ||
                                s[i] == 'E' || s[i] == '+' || s[i] == '-'))
            ++i;
        return i > st;
    }
    bool value(int depth, bool in_events) {
        ws();
        if (i >= s.size() || depth > 64) return false;
        char c = s[i];
        if (c == '{') {
            ++i;
            ws();
            if (i < s.size() && s[i] == '}') {
                ++i;
                return true;
            }
            for (;;) {
                ws();
                std::string key;
                if (!string(&key)) return false;
                ws();
                if (i >= s.size() || s[i] != ':') return false;
                ++i;
                ws();
                if (in_events && key == "ph") {
                    std::string ph;
                    if (!string(&ph)) return false;
                    ph_counts[ph]++;
                } else if (!value(depth + 1, key == "traceEvents")) {
                    return false;
                }
                ws();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == '}') {
                    ++i;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            ++i;
            ws();
            if (i < s.size() && s[i] == ']') {
                ++i;
                return true;
            }
            for (;;) {
                if (!value(depth + 1, in_events)) return false;
                ws();
                if (i < s.size() && s[i] == ',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == ']') {
                    ++i;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') return string(nullptr);
        if (lit("true") || lit("false") || lit("null")) return true;
        return number();
    }
    bool parse() {
        bool r = value(0, false);
        ws();
        return r && i == s.size();
    }
};

struct Summary {
    size_t streams, tracks, zones, open, instants, messages, counters, frames, flows, dropped;
    std::vector<std::string> names;
    bool operator==(const Summary&) const = default;
};
Summary summarize(const TraceModel& m) {
    Summary s{};
    s.streams = m.streams().size();
    s.tracks = m.tracks().size();
    for (const auto& t : m.tracks()) {
        s.zones += t->zone_count();
        s.open += t->open_zones().size();
        s.instants += t->instants().size();
        s.dropped += t->dropped().size();
    }
    for (const auto& st : m.streams()) {
        s.messages += st->messages().size();
        for (const auto& c : st->counters()) s.counters += c.samples().size();
        for (const auto& f : st->frame_sets()) s.frames += f.marks.size();
    }
    s.flows = m.flow_point_count();
    for (const auto& st : m.range_statistics(kTimeMin, kTimeMax))
        s.names.push_back(st.name + ":" + std::to_string(st.count));
    return s;
}

}  // namespace

// file: multi-stream load, save_svkt and reload preserve the model
TEST(Export, FileMultiStreamLoadSaveSvktAndReloadPreserveTheModel) {
    TraceModel a;
    ASSERT_NE(a.add_file_image(two_stream_file(), "two"), kNone);
    a.ingest_all();
    ASSERT_EQ(a.streams().size(), 2);
    EXPECT_EQ(a.stream(0).info.process_name, "alpha");
    EXPECT_EQ(a.stream(1).user_offset_ns, 1234);
    const std::vector<std::pair<std::string, std::string>> sys = {
        {"os", "Test \"OS\""}, {"ram_bytes", "2048"}, {"x-key", "v"}};
    EXPECT_EQ(a.stream(0).info.system, sys);
    EXPECT_EQ(a.stream(0).info.system_number("ram_bytes"), 2048);
    EXPECT_EQ(a.stream(0).info.system_number("os"), 0);
    EXPECT_TRUE(a.stream(0).info.system_value("missing").empty());
    EXPECT_TRUE(a.stream(1).info.system.empty());
    // Cross-stream flow: begin in stream 0, end bound in stream 1.
    auto chain = a.flow_chain(P::make_flow_id(100, 1));
    ASSERT_EQ(chain.size(), 2);
    EXPECT_EQ(chain[0].stream, 0);
    EXPECT_EQ(chain[1].stream, 1);
    EXPECT_TRUE(chain[1].bound);
    EXPECT_EQ(chain[1].zone.lane, 1);
    const svkt::test::TempPath tmp_path("test_reader_model_roundtrip.svkt");
    const std::string& path = tmp_path.str();
    std::string err;
    ASSERT_TRUE(save_svkt(a, path, &err));
    TraceModel b;
    ASSERT_TRUE(b.load_file(path, &err));
    EXPECT_TRUE(err.empty());
    Summary sa = summarize(a), sb = summarize(b);
    EXPECT_EQ(sa, sb);
    EXPECT_EQ(sa.zones, 2 * (40 + 1 + 1));  // 40 zones + 1 fiber slice per stream + 1 fiber zone
    // Times, alignment, args and names survive.
    for (uint32_t si = 0; si < 2; ++si) {
        const Stream& x = a.stream(si);
        const Stream& y = b.stream(si);
        EXPECT_EQ(x.first_ns(), y.first_ns());
        EXPECT_EQ(x.last_ns(), y.last_ns());
        EXPECT_EQ(x.alignment.offset_ns, y.alignment.offset_ns);
        EXPECT_TRUE(y.alignment.from_file);
        EXPECT_EQ(x.user_offset_ns, y.user_offset_ns);
        EXPECT_EQ(x.clock.realtime_offset_ns(), y.clock.realtime_offset_ns());
        EXPECT_EQ(x.info.system, y.info.system);
    }
    const Track* t = b.find_track(0, 1);
    ASSERT_TRUE(t);
    const Zone& z = t->lanes()[0].blocks()[0].z[3];
    Payload p = b.payload(0, z.payload);
    ASSERT_EQ(p.args.size(), 2);
    EXPECT_EQ(p.args[0].key, "k");
    EXPECT_EQ(p.args[0].i, 3);
    EXPECT_EQ(p.args[1].s, "s\"q");
    ASSERT_EQ(p.flows.size(), 1);
    EXPECT_EQ(b.zone_color(z), 0x00ff00);
    auto chain2 = b.flow_chain(P::make_flow_id(100, 1));
    ASSERT_EQ(chain2.size(), 2);
    EXPECT_TRUE(chain2[1].bound);
}

// file: save_svkt keeps the level of Counter, standalone Flow, Frame and Message records
TEST(Export, FileSaveSvktKeepsTheLevelOfCounterStandaloneFlowFrameAndMessageRecords) {
    // The reload drops these levels again, so the saved file is decoded raw.
    Builder b;
    b.hello(1, 1.0, "lvl-domain");
    b.clock(1000, 1000, kReal + 1000);
    b.str(1, "q");
    b.str(2, "fr");
    b.track(7, P::TrackKind::Thread, "main", 1);
    b.begin_events(7);
    for (uint8_t lvl = 0; lvl <= P::kLevelCritical; ++lvl) {
        std::vector<uint8_t> body;
        P::Writer w(body);
        w.u8(lvl);
        w.u16(0);
        w.u32(0);
        w.u32(1);
        w.u64(2000 + uint64_t(lvl) * 100);
        w.f64(double(lvl));
        b.unknown_record(static_cast<uint8_t>(P::Rec::Counter), body);
        body.clear();
        w.u8(1);  // phase
        w.u8(lvl);
        w.u16(0);
        w.u16(P::kFlowDepthInnermost);
        w.u64(P::make_flow_id(1, 10 + lvl));
        w.u32(0);
        w.u64(3000 + uint64_t(lvl) * 100);
        b.unknown_record(static_cast<uint8_t>(P::Rec::Flow), body);
        b.message(4000 + uint64_t(lvl) * 100, std::string(1, char('0' + lvl)), 0, lvl);
    }
    b.frame(2, 5000);  // the builder writes level 2
    b.end_events();
    TraceModel a;
    SourceId src = a.add_manual_source("lvl");
    a.feed(src, 0, b.out.data(), b.out.size());
    a.end_manual_source(src);
    a.ingest_all();
    const svkt::test::TempPath tmp_path("test_reader_levels.svkt");
    std::string err;
    ASSERT_TRUE(save_svkt(a, tmp_path.str(), &err));

    // Keyed by what identifies each record independently of how the saved file maps times: the counter value, the
    // flow id and the message text.
    struct Levels : svkt::reader::DecodeHandler {
        std::map<int, int> counter, message, frame;  // record key -> level
        std::map<uint64_t, int> flow;
        void on_counter(uint64_t, const CounterRec& r) override { counter[int(r.value)] = r.level; }
        void on_flow(uint64_t, const FlowRec& r) override { flow[r.flow_id] = r.level; }
        void on_message(uint64_t, const MessageRec& r) override {
            message[r.text.empty() ? -1 : r.text[0] - '0'] = r.level;
        }
        void on_frame(uint64_t, const FrameRec& r) override { frame[0] = r.level; }
    } h;
    FileReader fr;
    ASSERT_TRUE(fr.open(tmp_path.str()));
    FileMessage msg;
    while (fr.next(msg)) decode_message(msg.type, msg.payload.data(), msg.payload.size(), h);
    EXPECT_TRUE(fr.error().empty());
    ASSERT_EQ(h.counter.size(), 4);
    ASSERT_EQ(h.flow.size(), 4);
    ASSERT_EQ(h.message.size(), 4);
    for (int lvl = 0; lvl <= int(P::kLevelCritical); ++lvl) {
        EXPECT_EQ(h.counter[lvl], lvl);
        EXPECT_EQ(h.flow[P::make_flow_id(1, 10 + uint64_t(lvl))], lvl);
        EXPECT_EQ(h.message[lvl], lvl);
    }
    ASSERT_EQ(h.frame.size(), 1);
    EXPECT_EQ(h.frame[0], 2);
}

// file: a fully read file is released, so the model can save over it and the file can be deleted
TEST(Export, FileAFullyReadFileIsReleasedSoTheModelCanSaveOverItAndTheFileCanBeDeleted) {
    // svkt convert x.svkt -o x.svkt and the viewer's "Save session" to the loaded path: a finished file source
    // kept its handle open, and Windows opens it deny-write ("Permission denied").
    TraceModel a;
    a.add_file_image(two_stream_file(), "two");
    a.ingest_all();
    const svkt::test::TempPath tmp_path("test_reader_resave.svkt");
    const std::string& path = tmp_path.str();
    std::string err;
    ASSERT_TRUE(save_svkt(a, path, &err));
    TraceModel b;
    ASSERT_TRUE(b.load_file(path, &err));
    ASSERT_EQ(b.sources().size(), 1);
    EXPECT_TRUE(b.sources()[0].done);
    EXPECT_TRUE(b.sources()[0].error.empty());
    EXPECT_EQ(b.sources()[0].bytes, b.sources()[0].total_bytes);
    EXPECT_TRUE(save_svkt(b, path, &err));
    SCOPED_TRACE(err);
    TraceModel c;
    ASSERT_TRUE(c.load_file(path, &err));
    EXPECT_EQ(summarize(b), summarize(c));
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::remove(tmp_path.path(), ec));  // the finished file source released its handle
}

// chrome export: valid JSON with all event kinds
TEST(Export, ChromeExportValidJSONWithAllEventKinds) {
    TraceModel m;
    m.add_file_image(two_stream_file(), "two");
    m.ingest_all();
    const svkt::test::TempPath tmp_path("test_reader_export.json");
    const std::string& path = tmp_path.str();
    ChromeJsonExporter ex(m);
    std::string err;
    ASSERT_TRUE(ex.write(path, {}, &err));
    std::string json = svkt::test::read_file(tmp_path.path());
    Json j(json);
    ASSERT_TRUE(j.parse());
    EXPECT_EQ(j.ph_counts["X"], 2 * (40 + 1 + 1));  // zones + fiber slices + fiber zone
    EXPECT_EQ(j.ph_counts["B"], 2);
    EXPECT_EQ(j.ph_counts["i"], 2 * 3);  // instant + message + frame per stream
    EXPECT_EQ(j.ph_counts["C"], 4);
    EXPECT_EQ(j.ph_counts["s"], 1);
    EXPECT_EQ(j.ph_counts["f"], 1);
    EXPECT_GE(j.ph_counts["M"], 2 * 3 + 4 * 2);
    EXPECT_NE(json.find("\"id\":\"0x"), std::string::npos);
    EXPECT_NE(json.find("\"bp\":\"e\""), std::string::npos);
    EXPECT_NE(json.find("\"svkt_origin_realtime_ns\":\""), std::string::npos);  // a string (PROTOCOL 9)
    EXPECT_NE(json.find("fiber: fib"), std::string::npos);
    // PROTOCOL 9 metadata keys and categories (shared with the C++ library and Python exporters).
    EXPECT_NE(json.find("\"svkt_origin_monotonic_ns\":"), std::string::npos);
    EXPECT_NE(json.find("\"track_id\":\"0x"), std::string::npos);
    EXPECT_NE(json.find("\"track_kind\":\"fiber\""), std::string::npos);
    EXPECT_NE(json.find("\"track_kind\":\"thread\""), std::string::npos);
    EXPECT_NE(json.find("\"fiber_track\":\"0x"), std::string::npos);
    EXPECT_EQ(json.find("\"cat\":\"zone\""), std::string::npos);  // zones carry their level name as cat
    EXPECT_NE(json.find("\"cat\":\"counter\""), std::string::npos);
    EXPECT_NE(json.find("\"level\":\""), std::string::npos);  // message level as its name
    EXPECT_EQ(json.find("\"level\":0"), std::string::npos);
    EXPECT_EQ(json.find("\"ts\":-"), std::string::npos);  // relative to the earliest event
    EXPECT_EQ(json.find("\\ufffd"), std::string::npos);   // invalid UTF-8 is replaced by the raw U+FFFD bytes
    EXPECT_NE(json.find("\xEF\xBF\xBD"), std::string::npos);
    // SystemInfo of stream 0 as a "system" object, each key once (PROTOCOL 9); stream 1 has none.
    EXPECT_TRUE(json.find("\"system\":{\"os\":\"Test \\\"OS\\\"\",\"ram_bytes\":\"2048\",\"x-key\":\"v\"}") !=
                std::string::npos);
    EXPECT_EQ(json.find("\"system\":"), json.rfind("\"system\":"));
    // Range-limited export.
    ChromeExportOptions o;
    o.streams = {0};
    o.flows = false;
    ASSERT_TRUE(ex.write(path, o, &err));
    std::string json2 = svkt::test::read_file(tmp_path.path());
    Json j2(json2);
    ASSERT_TRUE(j2.parse());
    EXPECT_EQ(j2.ph_counts["X"], 42);
}

// async tracks (kind 3) are fiber-like, exported as async; an unknown kind is custom
TEST(Export, AsyncTracksKind3AreFiberLikeExportedAsAsyncAnUnknownKindIsCustom) {
    std::vector<uint8_t> f;
    P::write_file_header(f);
    Builder b;
    b.hello(100, 1.0, "dom-A", 10, "alpha");
    b.clock(1000, 1000, kReal + 1000);
    b.history_begin(1);
    b.str(1, "LoadRecipe");
    b.loc(1, 1, 0, 0, 1, 0, 1);
    b.track(1, P::TrackKind::Thread, "main", 111);
    b.track(2, P::TrackKind::Async, "Commands", 0, 1, 1500);
    b.track(3, static_cast<P::TrackKind>(9), "future kind", 0);
    b.begin_events(2);
    b.zone(1, 0, 1, 1, 2000, 5000);  // the command: level Normal, depth 0, runtime name "LoadRecipe"
    b.end_events();
    b.history_end();
    b.append_to_file(f, 0);
    TraceModel m;
    m.add_file_image(std::move(f), "async");
    m.ingest_all();
    ASSERT_EQ(m.streams().size(), 1);
    const Track* async = nullptr;
    const Track* unknown = nullptr;
    for (uint32_t ti : m.stream(0).tracks()) {
        if (m.track(ti).id == 2) async = &m.track(ti);
        if (m.track(ti).id == 3) unknown = &m.track(ti);
    }
    ASSERT_TRUE(async);
    ASSERT_TRUE(unknown);
    EXPECT_EQ(async->kind, P::TrackKind::Async);
    EXPECT_TRUE(async->is_fiber());
    EXPECT_TRUE(async->is_async());
    EXPECT_EQ(async->zone_count(), 1);
    EXPECT_EQ(unknown->kind, P::TrackKind::Custom);
    EXPECT_FALSE(unknown->is_fiber());
    EXPECT_FALSE(unknown->is_async());
    const svkt::test::TempPath tmp_path("test_reader_export_async.json");
    ChromeJsonExporter ex(m);
    std::string err;
    ASSERT_TRUE(ex.write(tmp_path.str(), {}, &err));
    const std::string json = svkt::test::read_file(tmp_path.path());
    EXPECT_NE(json.find("\"track_kind\":\"async\""), std::string::npos);
    EXPECT_NE(json.find("\"async: Commands\""), std::string::npos);
    EXPECT_NE(json.find("\"track_kind\":\"custom\""), std::string::npos);
}

TEST(Export, JsonEscaping) {
    std::string out;
    json_escape_append(out, std::string("a\"b\\c\n\t\x01\x7f") + "\xC3\xA9" + "\xC0\xAF" + "\xED\xA0\x80");
    EXPECT_EQ(out,
              "a\\\"b\\\\c\\n\\t\\u0001\\u007f\xC3\xA9\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");
}

// chrome export: numbers do not depend on the C locale of the embedding process
TEST(Export, ChromeExportNumbersDoNotDependOnTheCLocaleOfTheEmbeddingProcess) {
    // An application embedding the reader may set a comma-decimal LC_NUMERIC; snprintf("%g") would then write
    // "1,5" (invalid JSON). Skipped when no such locale is installed.
    const std::string saved = std::setlocale(LC_NUMERIC, nullptr) ? std::setlocale(LC_NUMERIC, nullptr) : "C";
    const char* names[] = {"de_DE.UTF-8", "de_DE.utf8", "de_DE",       "de-DE", "German_Germany.1252",
                           "nl_NL.UTF-8", "nl-NL",      "fr_FR.UTF-8", "fr-FR"};
    const char* used = nullptr;
    for (const char* n : names) {
        if (!std::setlocale(LC_NUMERIC, n)) continue;
        char b[16];
        std::snprintf(b, sizeof(b), "%.1f", 1.5);
        if (std::string(b) == "1,5") {
            used = n;
            break;
        }
    }
    if (!used) {
        std::setlocale(LC_NUMERIC, saved.c_str());
        GTEST_SKIP() << "no comma-decimal locale installed";
    }
    TraceModel m;
    m.add_file_image(two_stream_file(), "two");
    m.ingest_all();
    const svkt::test::TempPath tmp_path("test_reader_export_locale.json");
    const std::string& path = tmp_path.str();
    ChromeJsonExporter ex(m);
    const bool ok = ex.write(path);
    std::setlocale(LC_NUMERIC, saved.c_str());
    ASSERT_TRUE(ok);
    std::string json = svkt::test::read_file(tmp_path.path());
    SCOPED_TRACE(used);
    Json j(json);
    EXPECT_TRUE(j.parse());
    EXPECT_NE(json.find(":1.5}"), std::string::npos);  // counter value
    EXPECT_NE(json.find(":0.25"), std::string::npos);  // F64 arg
}

// files the reader opens are never inherited by a child process
TEST(Export, FilesTheReaderOpensAreNeverInheritedByAChildProcess) {
    // open_file_utf8 serves the file reader and writer, the Chrome export, the CLI and the viewer, which start ssh and
    // other programs while files are open: every mode gets the no-inherit flag (also when it already has it).
    const svkt::test::TempPath tmp_path("test_reader_noinherit.bin");
#ifdef _WIN32
    const char* modes[] = {"wb", "rb", "ab", "wbN"};
#else
    const char* modes[] = {"wb", "rb", "ab", "wbe"};
#endif
    for (const char* mode : modes) {
        SCOPED_TRACE(mode);
        std::FILE* f = open_file_utf8(tmp_path.str(), mode);
        ASSERT_NE(f, nullptr);
#ifdef _WIN32
        DWORD flags = 0;
        EXPECT_TRUE(GetHandleInformation(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f))), &flags));
        EXPECT_EQ(flags & HANDLE_FLAG_INHERIT, 0u);
#else
        EXPECT_NE(::fcntl(fileno(f), F_GETFD) & FD_CLOEXEC, 0);
#endif
        std::fclose(f);
    }
}
