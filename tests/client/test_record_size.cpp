// Record size limits (record.hpp, svkt.hpp kMaxPayloadBytes): with chunks larger than 64 KiB an oversized
// payload fits a chunk but not the 16-bit record size, so the recorder must drop it (not write a header whose
// size wraps and whose bits spill into the kind), and a payload at the limit must still survive demotion and
// encoding. Own executable: the library is initialized once per process with 1 MiB chunks.
#include "svkt_gtest.hpp"

#include "core.hpp"
#include "test_common.hpp"

#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace svkt_test;
using namespace svkt::detail;

namespace {

constexpr uint32_t kChunk = 1u << 20;  // the largest chunk_size: room for records far beyond 0xFFF8 bytes

void ensure_init() {
    static bool done = [] {
        svkt::Config c = test_config();
        c.process_name = "svkt_record_size_test";
        c.chunk_size = kChunk;
        c.tiers = {{4 * kChunk, svkt::Level::Detail}, {16 * kChunk, svkt::Level::Normal}};
        c.reserve_chunks = 4;
        c.max_threads = 8;
        return svkt::init(c);
    }();
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(done));
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(svkt::is_active()));
}

constinit svkt::SourceLoc g_before = {"before", "f", "test_record_size.cpp", 1, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_after = {"after", "f", "test_record_size.cpp", 2, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_big = {"big", "f", "test_record_size.cpp", 3, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_big_zone = {"big_zone", "f", "test_record_size.cpp", 4, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_at_cap = {"at_cap", "f", "test_record_size.cpp", 5, 0, svkt::Level::Normal};
constinit svkt::SourceLoc g_filler = {"filler", "f", "test_record_size.cpp", 6, 0, svkt::Level::Detail};

std::string loc_name(const File& f, uint32_t loc) {
    auto l = f.locs.find(loc);
    if (l == f.locs.end()) return "<undefined loc>";
    auto s = f.strings.find(l->second.name);
    return s == f.strings.end() ? "<undefined string>" : s->second;
}

// A payload of exactly n bytes: one NAME item (u16 length) filling it.
std::vector<uint8_t> name_payload(uint32_t n) {
    std::vector<uint8_t> p(n, 'x');
    p[0] = rec::TagName;
    const uint16_t l = static_cast<uint16_t>(n - 3);
    std::memcpy(p.data() + 1, &l, 2);
    return p;
}

}  // namespace

// payloads above kMaxPayloadBytes are dropped and the records around them stay intact
TEST(RecordSize, PayloadsAboveKMaxPayloadBytesAreDroppedAndTheRecordsAroundThemStayIntact) {
    ensure_init();
    const uint64_t d0 = svkt::stats().events_dropped_no_chunk;
    // On a thread of its own: the file also holds the records of the other test case if it ran before.
    uint64_t track = 0;
    std::thread([&] {
        instant_args(g_before, "i", 1);
        track = current_track();
        // Bytes that would be parsed as record headers if a wrapped size let a scan continue inside the payload.
        std::vector<uint8_t> junk(100000, 0x41);
        for (uint32_t n : {100000u, 70000u, 65535u, kMaxPayloadBytes + 1}) instant_x(g_big, junk.data(), n, 0);
        for (uint32_t n : {65535u, 65500u, kMaxPayloadBytes + 1}) {
            ZoneState z;
            zone_begin(z, g_big_zone);
            ASSERT_NE(z.ctx, nullptr);
            zone_end_x(z, junk.data(), n, 0);
        }
        const std::vector<uint8_t> cap = name_payload(kMaxPayloadBytes);
        instant_x(g_at_cap, cap.data(), static_cast<uint32_t>(cap.size()), 0);
        instant_args(g_after, "i", 2);
    }).join();
    ASSERT_NE(track, 0);
    EXPECT_EQ(svkt::stats().events_dropped_no_chunk - d0, 7);

    File f = save_and_load("record_size.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_TRUE(f.errors.empty());
    int before = 0, after = 0, at_cap = 0, other = 0;
    for (const auto& in : f.instants) {
        if (in.track != track) continue;
        const std::string n = loc_name(f, in.loc);
        if (n == "before") ++before;
        else if (n == "after") ++after;
        else if (n == "at_cap") ++at_cap;
        else ++other;
    }
    for (const auto& z : f.zones) {
        if (z.track != track) continue;
        SCOPED_TRACE(loc_name(f, z.loc));
        ++other;
    }
    EXPECT_EQ(before, 1);
    EXPECT_EQ(after, 1);
    EXPECT_EQ(at_cap, 1);
    EXPECT_EQ(other, 0);
    EXPECT_TRUE(f.counters.empty());
    EXPECT_TRUE(f.messages.empty());
}

// a payload of kMaxPayloadBytes survives demotion (copied with src + track) and encoding
TEST(RecordSize, APayloadOfKMaxPayloadBytesSurvivesDemotionCopiedWithSrcTrackAndEncoding) {
    ensure_init();
    service_pause(true);
    Global& g = *G();
    const uint64_t lost0 = g.events_lost_demote.load();
    const uint64_t demoted0 = svkt::stats().events_demoted;
    const std::vector<uint8_t> cap = name_payload(kMaxPayloadBytes);
    // Detail fillers between the Normal records: a tier-0 chunk then has records that do not qualify for
    // tier 1, so demotion copies the Normal ones (rewritten 16 bytes larger) instead of moving the chunk.
    constexpr int kRecords = 400;  // about 13 MiB: tier 0 (4 chunks) must hand most of it on
    for (int i = 0; i < kRecords; ++i) {
        instant_x(g_at_cap, cap.data(), static_cast<uint32_t>(cap.size()), 0);
        instant_args(g_filler, "i", i);
    }
    service_run_once();
    EXPECT_GT(svkt::stats().events_demoted, demoted0);
    EXPECT_EQ(g.events_lost_demote.load(), lost0);

    File f = save_and_load("record_size_demote.svkt");
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_TRUE(f.errors.empty());
    int at_cap = 0;
    for (const auto& in : f.instants)
        if (loc_name(f, in.loc) == "at_cap") ++at_cap;
    // tier 1 (16 chunks) keeps far more than tier 0 alone (4 chunks, about 31 records each) could hold
    EXPECT_GT(at_cap, 4 * 31);
    service_pause(false);
}
