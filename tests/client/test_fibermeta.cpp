// Fiber metadata retention (DESIGN 1.8): FiberEnd records (level rule, ordering against the fiber's
// records through the tiers), the fiber table (slot in the track id, next-fit bounded claim, untracked
// fibers, Busy reads), snapshot start/end captures, the encoder's snapshot / live resolution (save,
// Chrome JSON, connect history, live ended-fiber cache, anonymous-forgotten re-definition).
#include "svkt_gtest.hpp"

#include "core.hpp"
#include "encoder.hpp"
#include "json_check.hpp"
#include "snapshot.hpp"
#include "streamer.hpp"
#include "test_common.hpp"

#include <svkt/coro.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace svkt_test;
namespace sd = svkt::detail;
namespace proto = svkt::proto;

namespace {

constexpr uint32_t kChunk = 4096;
constexpr uint32_t kMaxFibers = 4096;

svkt::Config fm_config() {
    svkt::Config c = test_config();
    c.process_name = "svkt_fibermeta_test";
    c.chunk_size = kChunk;
    c.tiers = {
        {64 * kChunk, svkt::Level::Detail}, {32 * kChunk, svkt::Level::Normal}, {32 * kChunk, svkt::Level::Important}};
    c.reserve_chunks = 4;
    c.max_threads = 64;
    c.max_fibers = kMaxFibers;
    return c;
}

void ensure_init() {
    static bool done = svkt::init(fm_config());
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(done));
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(svkt::is_active()));
}

constinit svkt::SourceLoc g_lv[4] = {
    {"fm_lv0", "f", "test_fibermeta.cpp", 1, 0, svkt::Level::Detail},
    {"fm_lv1", "f", "test_fibermeta.cpp", 2, 0, svkt::Level::Normal},
    {"fm_lv2", "f", "test_fibermeta.cpp", 3, 0, svkt::Level::Important},
    {"fm_lv3", "f", "test_fibermeta.cpp", 4, 0, svkt::Level::Critical},
};

struct ERec {
    uint64_t src = 0, fiber = 0, parent = 0, t_create = 0, t_end = 0;
    uint8_t level = 0, tier = 0;
    std::string name;
};

template <class Fn>
void for_each_rec_tier(const sd::Snapshot& s, Fn&& fn) {
    sd::rec::View v;
    for (const sd::SnapChunk& c : s.chunks) {
        for (size_t off = 0; off < c.bytes.size();) {
            if (!sd::rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v)) break;
            off += v.size;
            fn(static_cast<const sd::rec::View&>(v), c.tier);
        }
    }
}

std::vector<ERec> fiber_ends(const sd::Snapshot& s) {
    std::vector<ERec> out;
    for_each_rec_tier(s, [&](const sd::rec::View& v, uint8_t tier) {
        if (v.kind != sd::rec::kRecFiberEnd) return;
        ERec e;
        e.src = v.src;
        e.fiber = v.fiber;
        e.parent = v.parent;
        e.t_create = v.t_create;
        e.t_end = v.t0;
        e.level = v.level;
        e.tier = tier;
        sd::rec::PayloadReader pr(v.payload, v.payload_len);
        sd::rec::Item it;
        while (pr.next(it))
            if (it.tag == sd::rec::TagName) e.name = std::string(it.str);
        out.push_back(e);
    });
    return out;
}

std::optional<ERec> fiber_end_of(uint64_t track) {
    sd::Snapshot s;
    SVKT_THROW_ON_FAILURE(EXPECT_TRUE(sd::take_snapshot(s)));
    std::optional<ERec> r;
    for (const ERec& e : fiber_ends(s))
        if (e.fiber == track) {
            EXPECT_FALSE(r.has_value());  // one per fiber
            r = e;
        }
    return r;
}

int end_level(uint64_t track) {
    std::optional<ERec> e = fiber_end_of(track);
    return e ? e->level : -1;
}

// Creates fibers without records until `track`'s table slot holds another fiber (next-fit: about
// max_fibers creations).
bool churn_until_reused(uint64_t track) {
    sd::Global& g = *sd::G();
    for (uint32_t i = 0; i < 8 * g.max_fibers; ++i) {
        if (!sd::lookup_track(g, track).known) return true;
        svkt::Fiber f("churn");
    }
    return !sd::lookup_track(g, track).known;
}

std::string hex_id(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%016" PRIx64, v);
    return b;
}

void quiesce_service() {
    sd::service_pause(true);
    sd::Global& g = *sd::G();
    const uint64_t v = g.svc_passes.load();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (g.svc_passes.load() < v + 2 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// Decodes the complete messages in a Streamer's / encoder's output (framed, no stream header).
void feed(File& f, std::vector<uint8_t>& out) {
    size_t off = 0;
    while (out.size() - off >= 4) {
        uint32_t size;
        std::memcpy(&size, out.data() + off, 4);
        if (out.size() - off - 4 < size) break;
        proto::Reader m(out.data() + off + 4, size);
        decode_message(f, m, size);
        off += 4 + size;
    }
    out.erase(out.begin(), out.begin() + static_cast<ptrdiff_t>(off));
}

void check_clean(const File& f) {
    for (const auto& e : f.errors) ADD_FAILURE() << e;
    EXPECT_EQ(f.undefined_refs, 0);
}

void zone_on(svkt::Fiber& f, int level) {
    sd::ZoneState z;
    sd::zone_begin_fiber(z, g_lv[level & 3], f);
    if (z.ctx) sd::zone_end(z);
}

uint64_t written_total() { return svkt::stats().events_written; }

}  // namespace

// FiberEnd: none without records; its level is the highest level recorded on the fiber
TEST(FiberMeta, FiberEndNoneWithoutRecordsItsLevelIsTheHighestLevelRecordedOnTheFiber) {
    ensure_init();
    uint64_t t = 0;
    {
        svkt::Fiber f("no records");
        t = f.track_id();
    }
    EXPECT_EQ(end_level(t), -1);
    {
        svkt::Fiber f("detail fiber zones");
        t = f.track_id();
        for (int i = 0; i < 3; ++i) zone_on(f, 0);
    }
    EXPECT_EQ(end_level(t), 0);
    {
        svkt::Fiber f("entered, detail zones");
        t = f.track_id();
        svkt::FiberScope in(f);
        SVKT_ZONE("fm_det_in", svkt::Level::Detail);
    }
    EXPECT_EQ(end_level(t), 1);  // its FiberSlice is Normal
    {
        svkt::Fiber f("important message");
        t = f.track_id();
        svkt::FiberScope in(f);
        SVKT_MESSAGE(svkt::Level::Important, "important in fiber");
    }
    EXPECT_EQ(end_level(t), 2);
    {
        svkt::Fiber f("owned important zone");
        t = f.track_id();
        svkt::FiberScope in(f);
        SVKT_ZONE("fm_imp_in", svkt::Level::Important);
    }
    EXPECT_EQ(end_level(t), 2);
    {
        svkt::Fiber f("cross-context important zone");
        t = f.track_id();
        sd::ZoneState z;
        {
            svkt::FiberScope in(f);
            sd::zone_begin(z, g_lv[2]);
        }
        sd::zone_end(z);  // ended outside the fiber: CROSS_CONTEXT record on the fiber's track
    }
    EXPECT_EQ(end_level(t), 2);
    {
        svkt::Fiber f("critical instant");
        t = f.track_id();
        svkt::FiberScope in(f);
        SVKT_INSTANT("fm_crit_in", svkt::Level::Critical);
    }
    EXPECT_EQ(end_level(t), 3);
    {
        svkt::Fiber f("important explicit fiber zone");
        t = f.track_id();
        zone_on(f, 2);
    }
    EXPECT_EQ(end_level(t), 2);
}

// FiberEnd carries the final name, parent and t_create; events_written counts it
TEST(FiberMeta, FiberEndCarriesTheFinalNameParentAndTCreateEventsWrittenCountsIt) {
    ensure_init();
    (void)sd::current_slot();  // attach (in a fresh process the thread has no track yet)
    const uint64_t parent = sd::current_track();
    const uint64_t w0 = written_total();
    uint64_t t = 0;
    {
        svkt::Fiber f("initial name");
        t = f.track_id();
        zone_on(f, 1);
        f.set_name(std::string(80, 'x') + "\xC3\xA9");  // truncated to 47 bytes
        f.set_name("final name \xC3\xA9");
    }
    EXPECT_EQ(written_total() - w0, 2);  // the zone and the FiberEnd record
    std::optional<ERec> e = fiber_end_of(t);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->name, "final name \xC3\xA9");
    EXPECT_EQ(e->parent, parent);
    EXPECT_NE(e->t_create, 0);
    EXPECT_GE(e->t_end, e->t_create);
    EXPECT_EQ(e->src, sd::current_track());
    EXPECT_EQ(e->level, 1);
}

// concurrent SVKT_FIBER_ZONE from two threads never loses a level bit
TEST(FiberMeta, ConcurrentSVKTFIBERZONEFromTwoThreadsNeverLosesALevelBit) {
    ensure_init();
    constexpr int kIters = 3000;
    std::atomic<int> gen{0}, done{0};
    std::atomic<svkt::Fiber*> cur{nullptr};
    // Spin (the two workers race only while both run), then yield: three threads in lockstep on fewer than three
    // cores otherwise wait a scheduler quantum per step (2-core hosted Windows runner: 175 s for this case).
    auto wait_until = [](auto&& ready) {
        for (int spins = 0; !ready(); ++spins) {
            if (spins < 4096) sd::cpu_relax();
            else std::this_thread::yield();
        }
    };
    auto worker = [&](int level) {
        for (int k = 1; k <= kIters; ++k) {
            wait_until([&] { return gen.load(std::memory_order_acquire) >= k; });
            zone_on(*cur.load(), level);
            done.fetch_add(1, std::memory_order_release);
        }
    };
    std::thread a(worker, 1), b(worker, 2);
    int lost = 0;
    for (int k = 1; k <= kIters; ++k) {
        svkt::Fiber f("concurrent");
        cur.store(&f);
        gen.store(k, std::memory_order_release);
        wait_until([&] { return done.load(std::memory_order_acquire) >= 2 * k; });
        const uint8_t seen = f.context()->levels_seen.load();
        if ((seen & 6u) != 6u) ++lost;
    }
    a.join();
    b.join();
    EXPECT_EQ(lost, 0);
}

// a fiber zone that ends after its fiber's entry was reused never marks the new fiber
TEST(FiberMeta, AFiberZoneThatEndsAfterItsFibersEntryWasReusedNeverMarksTheNewFiber) {
    ensure_init();
    auto old_fiber = std::make_unique<svkt::Fiber>("old");
    const uint32_t slot = sd::fiber_track_slot(old_fiber->track_id());
    ASSERT_NE(slot, sd::kFiberNoSlot);
    sd::ZoneState z;
    sd::zone_begin_fiber(z, g_lv[3], *old_fiber);
    ASSERT_TRUE(z.ctx);
    old_fiber.reset();
    std::unique_ptr<svkt::Fiber> reuser;
    for (uint32_t i = 0; i < 8 * kMaxFibers && !reuser; ++i) {
        auto f = std::make_unique<svkt::Fiber>("new");
        if (sd::fiber_track_slot(f->track_id()) == slot) reuser = std::move(f);
    }
    ASSERT_TRUE(reuser);
    EXPECT_EQ(reuser->context(), z.ctx);
    EXPECT_EQ(reuser->context()->levels_seen.load(), 0);
    sd::zone_end(z);
    EXPECT_EQ(reuser->context()->levels_seen.load(), 0);
    const uint64_t t = reuser->track_id();
    reuser.reset();
    EXPECT_EQ(end_level(t), -1);  // no record of its own: no FiberEnd
}

// save: an ended fiber whose slot was reused keeps its metadata; TrackEnd at its end, TrackDef first
TEST(FiberMeta, SaveAnEndedFiberWhoseSlotWasReusedKeepsItsMetadataTrackEndAtItsEndTrackDefFirst) {
    ensure_init();
    (void)sd::current_slot();  // attach (in a fresh process the thread has no track yet)
    const uint64_t parent = sd::current_track();
    uint64_t t = 0;
    {
        svkt::Fiber f("worker session 7");
        t = f.track_id();
        {
            svkt::FiberScope in(f);
            SVKT_ZONE("fm_save_zone");
        }
        SVKT_FIBER_ZONE(f, "fm_save_fiber_zone");
    }
    std::optional<ERec> e = fiber_end_of(t);
    ASSERT_TRUE(e);
    ASSERT_TRUE(churn_until_reused(t));
    File f = save_and_load("fm_save.svkt");
    check_clean(f);
    ASSERT_EQ(f.tracks.count(t), 1);
    const TrackDef& d = f.tracks.at(t);
    EXPECT_EQ(d.kind, static_cast<uint8_t>(proto::TrackKind::Fiber));
    EXPECT_EQ(d.name, "worker session 7");
    EXPECT_EQ(d.parent, parent);
    EXPECT_EQ(d.t_create, e->t_create);
    ASSERT_EQ(f.track_end.count(t), 1);
    EXPECT_EQ(f.track_end.at(t), e->t_end);
    size_t zones = 0, slices = 0;
    for (const auto& z : f.zones)
        if (z.track == t) {
            ++zones;
            EXPECT_LE(z.t1, e->t_end);
        }
    for (const auto& s : f.slices) slices += s.fiber == t;
    EXPECT_EQ(zones, 2);
    EXPECT_EQ(slices, 1);
}

// Chrome JSON: reused-slot fiber named with its parent; no thread_name for a FiberEnd-only thread
TEST(FiberMeta, ChromeJSONReusedSlotFiberNamedWithItsParentNoThreadNameForAFiberEndOnlyThread) {
    ensure_init();
    (void)sd::current_slot();  // attach (in a fresh process the thread has no track yet)
    const uint64_t parent = sd::current_track();
    auto fp = std::make_unique<svkt::Fiber>("json fiber");
    const uint64_t ft = fp->track_id();
    {
        svkt::FiberScope in(*fp);
        SVKT_ZONE("fm_json_zone");
    }
    uint64_t e_only = 0;
    std::thread th([&] {
        fp.reset();  // attaches this thread: its only record is the FiberEnd
        e_only = sd::current_track();
    });
    th.join();
    ASSERT_NE(e_only, 0);
    ASSERT_TRUE(churn_until_reused(ft));
    const std::string path = temp_path("fm_json.json");
    ASSERT_TRUE(svkt::export_chrome_json(path.c_str()));
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    in.close();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    json::Value root;
    std::string err;
    ASSERT_TRUE(json::parse(ss.str(), root, err)) << err;
    const json::Value* evs = root.get("traceEvents");
    ASSERT_TRUE(evs);
    bool named = false, e_only_named = false;
    std::set<double> e_only_tids;
    for (const json::Value& ev : evs->arr) {
        if (ev.s("name") != "thread_name") continue;
        const json::Value* args = ev.get("args");
        ASSERT_TRUE(args);
        if (args->s("track_id") == hex_id(ft)) {
            named = true;
            EXPECT_EQ(args->s("name"), "fiber: json fiber");
            EXPECT_EQ(args->s("track_kind"), "fiber");
            EXPECT_EQ(args->s("parent_track"), hex_id(parent));
        }
        if (args->s("track_id") == hex_id(e_only)) e_only_named = true;
    }
    EXPECT_TRUE(named);
    EXPECT_FALSE(e_only_named);
}

// tiers: FiberEnd follows the fiber's records into the long-term tier, and only if they qualify
TEST(FiberMeta, TiersFiberEndFollowsTheFibersRecordsIntoTheLongTermTierAndOnlyIfTheyQualify) {
    ensure_init();
    quiesce_service();
    // The filler runs the service step itself every 256 events (~1.5 chunks; the free reserve is 4), so the
    // demotions are the service's. Left to the filler's own chunk switches (pool exhausted, where an application
    // thread may drop a chunk instead of demoting it), whether the Important zone reached tier 2 depended on
    // what earlier test cases had left in the pool: first in a process, it was lost.
    auto filler = [](int n) {
        std::thread([n] {
            svkt::set_thread_name("fm tier filler");
            for (int i = 0; i < n; ++i) {
                SVKT_INSTANT("fm_filler_normal");  // Normal: never enters tier 2
                if (i % 256 == 255) sd::service_run_once();
            }
        }).join();
    };
    uint64_t imp = 0, nrm = 0;
    std::thread w([&] {
        svkt::set_thread_name("fm tier writer");
        {
            svkt::Fiber f("tier fiber");
            imp = f.track_id();
            svkt::FiberScope in(f);
            for (int i = 0; i < 20; ++i) {
                SVKT_ZONE("fm_tier_normal");
            }
            SVKT_ZONE("fm_tier_important", svkt::Level::Important);
        }
        {
            svkt::Fiber f("normal only fiber");
            nrm = f.track_id();
            svkt::FiberScope in(f);
            for (int i = 0; i < 20; ++i) {
                SVKT_ZONE("fm_tier_normal2");
            }
        }
    });
    w.join();
    filler(200000);  // ~1100 chunks: tiers 0 and 1 (96 chunks) age completely, several times
    sd::service_run_once();
    sd::Snapshot s;
    ASSERT_TRUE(sd::take_snapshot(s));
    int imp_zone_tier = -1, imp_end_tier = -1, nrm_refs = 0, imp_low = 0;
    for_each_rec_tier(s, [&](const sd::rec::View& v, uint8_t tier) {
        if (v.kind == sd::rec::kRecFiberEnd) {
            if (v.fiber == imp) imp_end_tier = tier;
            if (v.fiber == nrm) ++nrm_refs;
            return;
        }
        const bool slice = v.kind == static_cast<uint8_t>(proto::Rec::FiberSlice);
        if (v.track == nrm || (slice && v.fiber == nrm)) ++nrm_refs;
        if (v.track == imp && v.level >= 2) imp_zone_tier = tier;
        if ((v.track == imp && v.level < 2) || (slice && v.fiber == imp)) ++imp_low;
    });
    sd::service_pause(false);
    EXPECT_EQ(imp_zone_tier, 2);
    EXPECT_EQ(imp_end_tier, 2);
    EXPECT_EQ(imp_low, 0);
    EXPECT_EQ(nrm_refs, 0);  // no metadata of a fiber without qualifying records leaks into tier 2
    File f = save_and_load("fm_tiers.svkt");
    check_clean(f);
    ASSERT_EQ(f.tracks.count(imp), 1);
    EXPECT_EQ(f.tracks.at(imp).name, "tier fiber");
    EXPECT_EQ(f.track_end.count(imp), 1);
    EXPECT_EQ(f.tracks.count(nrm), 0);
}

// property: a fiber's records never outlive its FiberEnd on the same thread (deterministic stepping)
TEST(FiberMeta, PropertyAFibersRecordsNeverOutliveItsFiberEndOnTheSameThreadDeterministicStepping) {
    ensure_init();
    quiesce_service();
    sd::Global& g = *sd::G();
    std::mt19937 rng(12345);
    std::set<uint64_t> destroyed;
    const svkt::Stats s0 = svkt::stats();
    const uint64_t lost0 = g.fiber_meta_lost.load();
    uint64_t checks = 0, referenced_dead = 0, orphans = 0;
    auto check = [&] {
        sd::Snapshot s;
        SVKT_THROW_ON_FAILURE(EXPECT_TRUE(sd::take_snapshot(s)));
        std::set<uint64_t> refs, ends;
        for_each_rec_tier(s, [&](const sd::rec::View& v, uint8_t) {
            if (v.kind == sd::rec::kRecFiberEnd) {
                ends.insert(v.fiber);
                return;
            }
            if (sd::is_fiber_track(v.track)) refs.insert(v.track);
            if (v.kind == static_cast<uint8_t>(proto::Rec::FiberSlice)) refs.insert(v.fiber);
        });
        for (uint64_t t : refs) {
            if (!destroyed.count(t)) continue;
            ++referenced_dead;
            if (!ends.count(t)) ++orphans;
        }
        ++checks;
    };
    std::thread w([&] {
        svkt::set_thread_name("fm property writer");
        for (int iter = 0; iter < 4000; ++iter) {
            const int nf = 1 + static_cast<int>(rng() % 3);
            std::vector<std::unique_ptr<svkt::Fiber>> fs;
            for (int i = 0; i < nf; ++i) fs.push_back(std::make_unique<svkt::Fiber>("prop"));
            for (auto& f : fs) {
                const int ops = static_cast<int>(rng() % 6);
                for (int k = 0; k < ops; ++k) {
                    const int lv = static_cast<int>(rng() % 4);
                    switch (rng() % 3) {
                        case 0: zone_on(*f, lv); break;
                        case 1: {
                            svkt::FiberScope in(*f);
                            sd::ZoneState z;
                            sd::zone_begin(z, g_lv[lv]);
                            if (z.ctx) sd::zone_end(z);
                            break;
                        }
                        default: {
                            svkt::FiberScope in(*f);
                            sd::instant(g_lv[lv], nullptr);
                            break;
                        }
                    }
                }
            }
            for (auto& f : fs) {
                destroyed.insert(f->track_id());
                f.reset();
            }
            const int filler = static_cast<int>(rng() % 300);
            for (int i = 0; i < filler; ++i) sd::instant(g_lv[rng() % 4], nullptr);
            if (rng() % 5 == 0) sd::service_run_once();
            if (iter % 97 == 0) check();
        }
        check();
    });
    w.join();
    sd::service_pause(false);
    const svkt::Stats s1 = svkt::stats();
    SVKT_NOTE("checks " << checks << ", referenced dead fibers " << referenced_dead << ", orphans " << orphans
                        << ", dropped " << (s1.events_dropped_no_chunk - s0.events_dropped_no_chunk));
    ASSERT_EQ(s1.events_dropped_no_chunk, s0.events_dropped_no_chunk);  // (a dropped FiberEnd would be an orphan)
    EXPECT_EQ(g.fiber_meta_lost.load(), lost0);
    EXPECT_GT(referenced_dead, 1000);
    EXPECT_EQ(orphans, 0);
}

// property: cross-thread fibers - orphans only from other threads' records (skew), reported
TEST(FiberMeta, PropertyCrossThreadFibersOrphansOnlyFromOtherThreadsRecordsSkewReported) {
    ensure_init();
    struct Pool {
        std::mutex mu;
        std::vector<std::unique_ptr<svkt::Fiber>> alive;
        // (fiber track, destroying thread's track) in destruction order since the last take. The main
        // thread swaps it out under mu (O(1)) instead of copying a map of every fiber ever destroyed,
        // which grows by thousands per second and would block the hoppers for the copy.
        std::vector<std::pair<uint64_t, uint64_t>> destroyed;
    } pool;
    for (int i = 0; i < 64; ++i) pool.alive.push_back(std::make_unique<svkt::Fiber>("hop"));
    std::atomic<bool> stop{false};
    auto worker = [&](int idx, int sleep_ms) {
        svkt::set_thread_name(sleep_ms ? "fm sparse hopper" : "fm hopper");
        const uint64_t self = sd::current_slot()->ctx.track.load();
        std::mt19937 rng(static_cast<uint32_t>(idx * 7919 + 1));
        while (!stop.load(std::memory_order_relaxed)) {
            std::unique_ptr<svkt::Fiber> mine;
            {
                std::lock_guard<std::mutex> lk(pool.mu);
                const size_t k = rng() % pool.alive.size();
                if (!pool.alive[k]) continue;
                mine = std::move(pool.alive[k]);
            }
            {
                svkt::FiberScope in(*mine);
                const int n = 1 + static_cast<int>(rng() % 4);
                for (int i = 0; i < n; ++i) {
                    sd::ZoneState z;
                    sd::zone_begin(z, g_lv[rng() % 4]);
                    if (z.ctx) sd::zone_end(z);
                }
            }
            {
                std::lock_guard<std::mutex> lk(pool.mu);
                if (rng() % 8 == 0) {
                    pool.destroyed.emplace_back(mine->track_id(), self);
                    mine.reset();
                    mine = std::make_unique<svkt::Fiber>("hop");
                }
                for (auto& slot : pool.alive)
                    if (!slot) {
                        slot = std::move(mine);
                        break;
                    }
            }
            // Outside mu: sleeping under it let the sparse thread re-take the (unfair) mutex every
            // time, starving the other hoppers and the snapshot loop for seconds per iteration.
            if (sleep_ms) std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        }
    };
    // Overload losses (DESIGN 1.8, residual 5): this tiny pool is overrun by three hoppers on a
    // loaded machine (one CPU: thousands of chunk drops per snapshot interval). A FiberEnd can then
    // be lost while older records of its fiber stay: not written for lack of a chunk
    // (fiber_meta_lost), lost mid-demotion (events_lost_demote), or in a younger tier's chunk dropped while the older
    // records wait in the next tier's demotion chunk, which an overload drop does not take
    // (chunks_dropped). A same-thread orphan is a failure only if none of these counters moved
    // after its fiber was destroyed.
    auto overload_losses = [] {
        const sd::Global& gg = *sd::G();
        return std::array<uint64_t, 3>{gg.fiber_meta_lost.load(), gg.events_lost_demote.load(),
                                       gg.chunks_dropped.load()};
    };
    const std::array<uint64_t, 3> loss0 = overload_losses();
    std::vector<std::array<uint64_t, 3>> loss_at_copy;  // [i]: read before snapshot i's destroyer copy
    std::map<uint64_t, size_t> first_listed;            // dead fiber -> first snapshot whose copy lists it
    std::map<uint64_t, uint64_t> destroyer;             // dead fiber -> destroying thread (as of the last copy)
    std::vector<std::thread> ths;
    for (int i = 0; i < 3; ++i) ths.emplace_back(worker, i, 0);
    ths.emplace_back(worker, 3, 20);  // a sparse thread
    uint64_t same_thread_orphans = 0, overload_orphans = 0, cross_orphans = 0, rescued = 0, dead_refs = 0, snaps = 0;
    double max_snap_ms = 0;
    const auto t_start = std::chrono::steady_clock::now();
    // at least 3 s (SVKT_STRESS_SECONDS) and 10 snapshots (sanitizer builds are slow), at most 60 s more
    const auto t_min = std::chrono::seconds(stress_seconds(3));
    const auto t_max = t_min + std::chrono::seconds(60);
    for (;;) {
        const auto el = std::chrono::steady_clock::now() - t_start;
        if ((el >= t_min && snaps >= 10) || el >= t_max) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const size_t si = loss_at_copy.size();
        loss_at_copy.push_back(overload_losses());
        std::vector<std::pair<uint64_t, uint64_t>> fresh;
        {
            std::lock_guard<std::mutex> lk(pool.mu);
            fresh.swap(pool.destroyed);
        }
        // Applied in destruction order: the same map a full copy under mu would give.
        for (const auto& [fiber, thread] : fresh) {
            destroyer[fiber] = thread;
            first_listed.emplace(fiber, si);
        }
        sd::Snapshot s;
        const auto s0 = std::chrono::steady_clock::now();
        ASSERT_TRUE(sd::take_snapshot(s));
        const std::array<uint64_t, 3> loss_now = overload_losses();
        max_snap_ms = std::max(
            max_snap_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s0).count());
        ++snaps;
        std::set<uint64_t> ends;
        std::map<uint64_t, std::set<uint64_t>> srcs;  // dead fiber -> sources of its records
        for_each_rec_tier(s, [&](const sd::rec::View& v, uint8_t) {
            if (v.kind == sd::rec::kRecFiberEnd) {
                ends.insert(v.fiber);
                return;
            }
            uint64_t f = sd::is_fiber_track(v.track) ? v.track : 0;
            if (v.kind == static_cast<uint8_t>(proto::Rec::FiberSlice)) f = v.fiber;
            if (f && destroyer.count(f)) srcs[f].insert(v.src);
        });
        for (const auto& kv : srcs) {
            ++dead_refs;
            if (ends.count(kv.first)) continue;
            // (destroyed after the copies: E not in this snapshot although the destroyer map has it)
            if (sd::lookup_track(*sd::G(), kv.first).known) {
                ++rescued;
                continue;
            }
            if (!kv.second.count(destroyer[kv.first])) {
                ++cross_orphans;
                continue;
            }
            // Destroyed after the destroyer copy of the snapshot before the one that first listed
            // it, so after that snapshot's loss reading (or before the first snapshot: loss0).
            const size_t fl = first_listed[kv.first];
            const std::array<uint64_t, 3>& base = fl == 0 ? loss0 : loss_at_copy[fl - 1];
            if (loss_now != base) ++overload_orphans;
            else ++same_thread_orphans;
        }
    }
    stop = true;
    for (auto& t : ths) t.join();
    const std::array<uint64_t, 3> loss_end = overload_losses();
    SVKT_NOTE(
        "snapshots " << snaps << " (longest " << max_snap_ms << " ms), referenced dead fibers " << dead_refs
                     << ", cross-thread orphans " << cross_orphans << " ("
                     << (dead_refs ? 100.0 * static_cast<double>(cross_orphans) / static_cast<double>(dead_refs) : 0.0)
                     << "%), table rescue " << rescued << ", same-thread orphans after overload losses "
                     << overload_orphans << " (FiberEnds lost " << loss_end[0] - loss0[0]
                     << ", records lost mid-demotion " << loss_end[1] - loss0[1] << ", chunks dropped "
                     << loss_end[2] - loss0[2] << ")");
    EXPECT_GE(snaps, 10);  // the cap must not cut the property check short
    EXPECT_GT(dead_refs, 100);
    EXPECT_EQ(same_thread_orphans, 0);
}

namespace {
svkt::Fiber* g_race_fiber = nullptr;
bool g_race_reuse = false;
void race_hook() {
    const uint64_t t = g_race_fiber->track_id();
    delete g_race_fiber;  // after the chunk copies: its FiberEnd is not in this snapshot
    g_race_fiber = nullptr;
    if (g_race_reuse) churn_until_reused(t);
}
}  // namespace

// snapshot race: a fiber ending during the copy is named; ended with its time, or 0 if its slot was reused
TEST(FiberMeta, SnapshotRaceAFiberEndingDuringTheCopyIsNamedEndedWithItsTimeOr0IfItsSlotWasReused) {
    ensure_init();
    for (int variant = 0; variant < 2; ++variant) {
        SCOPED_TRACE(::testing::Message() << "variant = " << variant);
        g_race_fiber = new svkt::Fiber(variant ? "race fiber reused" : "race fiber");
        const uint64_t t = g_race_fiber->track_id();
        {
            svkt::FiberScope in(*g_race_fiber);
            SVKT_ZONE("fm_race_zone");
        }
        g_race_reuse = variant == 1;
        sd::g_snapshot_test_hook.store(&race_hook);
        File f = save_and_load("fm_race.svkt");
        sd::g_snapshot_test_hook.store(nullptr);
        EXPECT_EQ(g_race_fiber, nullptr);
        check_clean(f);
        ASSERT_EQ(f.tracks.count(t), 1);
        EXPECT_EQ(f.tracks.at(t).name, (variant ? "race fiber reused" : "race fiber"));
        ASSERT_EQ(f.track_end.count(t), 1);
        if (variant == 0) {
            const sd::TrackInfo now = sd::lookup_track(*sd::G(), t);
            ASSERT_TRUE(now.known);
            EXPECT_EQ(f.track_end.at(t), now.t_end);
            EXPECT_NE(now.t_end, 0);
        } else {
            EXPECT_EQ(f.track_end.at(t), 0);  // from the start capture: ended at an unknown time
        }
    }
}

// Busy fiber entries (owner renaming in a loop) are never ended in saves or live streams
TEST(FiberMeta, BusyFiberEntriesOwnerRenamingInALoopAreNeverEndedInSavesOrLiveStreams) {
    ensure_init();
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> track{0};
    std::thread owner([&] {
        svkt::set_thread_name("fm renamer");
        svkt::Fiber f("session 0: start");
        {
            svkt::FiberScope in(f);
            SVKT_ZONE("fm_busy_zone");
        }
        track = f.track_id();
        char buf[48];
        for (uint64_t i = 0; !stop.load(std::memory_order_relaxed); ++i) {
            std::snprintf(buf, sizeof buf, "session %llu: state %llu", static_cast<unsigned long long>(i & 7),
                          static_cast<unsigned long long>(i));
            f.set_name(buf);
        }
    });
    while (!track.load()) std::this_thread::yield();
    const uint64_t t = track.load();
    sd::Streamer st(*sd::G());
    st.start(0);
    File live;
    for (int i = 0; i < 1000 && st.in_history(); ++i) {
        st.pump(64u << 20);
        feed(live, st.out());
    }
    for (int round = 0; round < 10; ++round) {
        File f = save_and_load("fm_busy.svkt");
        check_clean(f);
        EXPECT_EQ(f.tracks.count(t), 1);
        EXPECT_EQ(f.track_end.count(t), 0);
        for (int i = 0; i < 5; ++i) {
            st.pump(64u << 20);
            st.track_maintenance();
            feed(live, st.out());
        }
        EXPECT_EQ(live.track_end.count(t), 0);
    }
    stop = true;
    owner.join();
    st.stop();
}

// Busy entry (metadata write in progress for every read attempt): alive, never ended, name kept
TEST(FiberMeta, BusyEntryMetadataWriteInProgressForEveryReadAttemptAliveNeverEndedNameKept) {
    ensure_init();
    sd::Global& g = *sd::G();
    svkt::Fiber f("preempted renamer");
    const uint64_t t = f.track_id();
    {
        svkt::FiberScope in(f);
        SVKT_ZONE("fm_busy_det_zone");
    }
    const uint32_t slot = sd::fiber_track_slot(t);
    ASSERT_LT(slot, g.max_fibers);
    sd::Streamer st(g);
    st.start(0);
    File live;
    for (int i = 0; i < 1000 && st.in_history(); ++i) {
        st.pump(64u << 20);
        feed(live, st.out());
    }
    ASSERT_EQ(live.tracks.count(t), 1);
    EXPECT_EQ(live.tracks.at(t).name, "preempted renamer");
    // The owner is preempted inside set_name()'s seqlock write section: every read attempt sees it odd.
    g.fibers[slot].meta_seq.fetch_add(1);
    sd::FiberMetaRead m;
    EXPECT_EQ(sd::read_fiber_entry(g, slot, m), sd::FiberRead::Busy);
    EXPECT_EQ(m.track, t);
    EXPECT_TRUE(m.alive);
    const sd::TrackInfo info = sd::lookup_track(g, t);
    EXPECT_TRUE(info.known);
    EXPECT_TRUE(info.busy);
    EXPECT_FALSE(info.ended);
    {
        File f1 = save_and_load("fm_busy_det.svkt");
        check_clean(f1);
        ASSERT_EQ(f1.tracks.count(t), 1);
        EXPECT_EQ(f1.track_end.count(t), 0);  // alive (no capture had its name: fallback name)
    }
    for (int i = 0; i < 3; ++i) {
        st.pump(64u << 20);
        st.track_maintenance();
        feed(live, st.out());
    }
    EXPECT_EQ(live.track_end.count(t), 0);
    EXPECT_EQ(live.tracks.at(t).name, "preempted renamer");  // not replaced by a fallback name
    g.fibers[slot].meta_seq.fetch_add(1);                    // the write section ends
    st.track_maintenance();
    feed(live, st.out());
    EXPECT_EQ(live.track_end.count(t), 0);

    // A fiber first referenced in the live stream while its entry is Busy is defined with a fallback name;
    // when it has ended, its real name is sent before its TrackEnd.
    auto f2 = std::make_unique<svkt::Fiber>("busy when defined");
    const uint64_t t2 = f2->track_id();
    const uint32_t slot2 = sd::fiber_track_slot(t2);
    ASSERT_LT(slot2, g.max_fibers);
    g.fibers[slot2].meta_seq.fetch_add(1);
    zone_on(*f2, 1);
    st.pump(64u << 20);
    feed(live, st.out());
    ASSERT_EQ(live.tracks.count(t2), 1);
    EXPECT_EQ(live.tracks.at(t2).name.rfind("fiber ", 0), 0);
    g.fibers[slot2].meta_seq.fetch_add(1);
    f2.reset();
    st.track_maintenance();  // (before its FiberEnd record is streamed)
    feed(live, st.out());
    for (int i = 0; i < 3; ++i) {
        st.pump(64u << 20);
        st.track_maintenance();
        feed(live, st.out());
    }
    check_clean(live);
    EXPECT_EQ(live.tracks.at(t2).name, "busy when defined");
    ASSERT_EQ(live.track_end.count(t2), 1);
    EXPECT_NE(live.track_end.at(t2), 0);
    st.stop();
}

// fiber table claim: long-lived fibers never push others out of the table; full table is O(1)
TEST(FiberMetaPerf, FiberTableClaimLongLivedFibersNeverPushOthersOutOfTheTableFullTableIsO1) {
    ensure_init();
    sd::Global& g = *sd::G();
    ASSERT_EQ(g.max_fibers, kMaxFibers);
    {
        // 4 threads x 600 long-lived fibers taken in blocks between churn (the old 64-probe window failed
        // at ~17% occupancy here).
        std::atomic<uint64_t> untracked{0};
        std::vector<std::thread> ths;
        for (int i = 0; i < 4; ++i)
            ths.emplace_back([&] {
                std::vector<std::unique_ptr<svkt::Fiber>> keep;
                for (int k = 0; k < 20000; ++k) {
                    auto f = std::make_unique<svkt::Fiber>(k % 33 == 0 ? "long-lived" : "churn");
                    if (sd::fiber_track_slot(f->track_id()) == sd::kFiberNoSlot) untracked.fetch_add(1);
                    if (k % 33 == 0 && keep.size() < 600) keep.push_back(std::move(f));
                }
                while (keep.size() < 600) keep.push_back(std::make_unique<svkt::Fiber>("long-lived"));
                for (int k = 0; k < 5000; ++k) {
                    svkt::Fiber f("churn");
                    if (sd::fiber_track_slot(f.track_id()) == sd::kFiberNoSlot) untracked.fetch_add(1);
                }
            });
        for (auto& t : ths) t.join();
        EXPECT_EQ(untracked.load(), 0);
        EXPECT_EQ(g.untracked_fibers.load(), 0);
    }
    std::vector<std::unique_ptr<svkt::Fiber>> fill;
    std::unique_ptr<svkt::Fiber> first_untracked;
    for (uint32_t i = 0; i < 2 * kMaxFibers && !first_untracked; ++i) {
        auto f = std::make_unique<svkt::Fiber>("filler");
        if (sd::fiber_track_slot(f->track_id()) == sd::kFiberNoSlot) first_untracked = std::move(f);
        else fill.push_back(std::move(f));
    }
    ASSERT_TRUE(first_untracked);
    EXPECT_EQ(fill.size(), kMaxFibers);
    EXPECT_EQ(g.untracked_fibers.load(), 1);
    auto p99_ns = [](std::vector<double>& v) {
        std::sort(v.begin(), v.end());
        return v[v.size() * 99 / 100];
    };
    // Best p99 of 3 rounds: a round's p99 also contains preemptions when other tests or processes load the CPUs.
    double best = 1e18;
    for (int round = 0; round < 3; ++round) {
        std::vector<double> dt;
        dt.reserve(100000);
        uint64_t got_slot = 0;
        std::optional<svkt::Fiber> o;
        for (int i = 0; i < 100000; ++i) {
            const auto a = std::chrono::steady_clock::now();
            o.emplace("full table");
            const auto b = std::chrono::steady_clock::now();
            dt.push_back(std::chrono::duration<double, std::nano>(b - a).count());
            got_slot += sd::fiber_track_slot(o->track_id()) != sd::kFiberNoSlot;
            o.reset();
        }
        best = std::min(best, p99_ns(dt));
        EXPECT_EQ(got_slot, 0);
    }
    SVKT_NOTE("full table: create p99 " << best << " ns (best of 3 rounds)");
    SVKT_PERF_EXPECT_LT(best, 2000.0);
    fill.pop_back();  // n - 1 alive
    best = 1e18;
    for (int round = 0; round < 3; ++round) {
        std::vector<double> dt;
        dt.reserve(20000);
        uint64_t no_slot = 0;
        std::optional<svkt::Fiber> o;
        for (int i = 0; i < 20000; ++i) {
            const auto a = std::chrono::steady_clock::now();
            o.emplace("nearly full table");
            const auto b = std::chrono::steady_clock::now();
            dt.push_back(std::chrono::duration<double, std::nano>(b - a).count());
            no_slot += sd::fiber_track_slot(o->track_id()) == sd::kFiberNoSlot;
            o.reset();
        }
        best = std::min(best, p99_ns(dt));
        EXPECT_EQ(no_slot, 0);
    }
    SVKT_NOTE("nearly full table (n-1 alive): create p99 " << best << " ns (best of 3 rounds)");
    SVKT_PERF_EXPECT_LT(best, 20000.0);
    first_untracked.reset();
    fill.clear();
    EXPECT_EQ(g.untracked_fibers.load(), 0);
}

// untracked fibers: contexts in library memory; zones that outlive the Fiber; side pool full = inert
TEST(FiberMeta, UntrackedFibersContextsInLibraryMemoryZonesThatOutliveTheFiberSidePoolFullInert) {
    ensure_init();
    sd::Global& g = *sd::G();
    ASSERT_EQ(g.untracked_cap, std::max(sd::kUntrackedMin, kMaxFibers / 4));
    ASSERT_EQ(g.untracked_fibers.load(), 0);
    std::vector<std::unique_ptr<svkt::Fiber>> fill;
    while (fill.size() < kMaxFibers) {
        fill.push_back(std::make_unique<svkt::Fiber>("filler"));
        ASSERT_NE(sd::fiber_track_slot(fill.back()->track_id()), sd::kFiberNoSlot);
    }
    auto in_pool = [&](const sd::Context* c) {
        const auto* p = reinterpret_cast<const unsigned char*>(c);
        const auto* lo = reinterpret_cast<const unsigned char*>(g.untracked);
        return c && p >= lo && p < reinterpret_cast<const unsigned char*>(g.untracked + g.untracked_cap);
    };
    // An untracked Fiber placed in a buffer of ours: whatever happens after ~Fiber, the buffer is not written.
    alignas(svkt::Fiber) unsigned char buf[sizeof(svkt::Fiber)];
    unsigned char after_dtor[sizeof buf];
    for (int mode = 0; mode < 2; ++mode) {
        SCOPED_TRACE(::testing::Message() << "mode = " << mode);
        auto* f = new (buf) svkt::Fiber("untracked in a buffer");
        ASSERT_EQ(sd::fiber_track_slot(f->track_id()), sd::kFiberNoSlot);
        EXPECT_TRUE(in_pool(f->context()));
        EXPECT_EQ(g.untracked_fibers.load(), 1);
        sd::ZoneState z;
        if (mode == 0) {
            // ordinary zone inside a FiberScope, the Fiber destroyed inside the scope (coro.hpp allows it)
            svkt::FiberScope s(*f);
            ASSERT_TRUE(s.entered());
            sd::zone_begin(z, g_lv[0]);  // Detail: its end would note the level in the fiber's context
            ASSERT_EQ(z.ctx, f->context());
            f->~Fiber();
            std::memcpy(after_dtor, buf, sizeof buf);
            sd::zone_end(z);
        } else {
            // explicit fiber zone (SVKT_FIBER_ZONE / svkt_fiber_zone_begin) ended after its fiber
            sd::zone_begin_fiber(z, g_lv[1], *f);
            ASSERT_EQ(z.ctx, f->context());
            f->~Fiber();
            std::memcpy(after_dtor, buf, sizeof buf);
            sd::zone_end(z);  // would store the depth into the fiber's context
        }
        EXPECT_EQ(std::memcmp(after_dtor, buf, sizeof buf), 0);
        EXPECT_EQ(g.untracked_fibers.load(), 0);
    }
    {
        // explicit fiber zones on a live untracked fiber that is not entered: depth 0, 1, back to 0
        svkt::Fiber u("untracked, not entered");
        ASSERT_EQ(sd::fiber_track_slot(u.track_id()), sd::kFiberNoSlot);
        sd::ZoneState a, b, c;
        sd::zone_begin_fiber(a, g_lv[1], u);
        sd::zone_begin_fiber(b, g_lv[1], u);
        EXPECT_EQ(a.depth, 0);
        EXPECT_EQ(b.depth, 1);
        sd::zone_end(b);
        sd::zone_end(a);
        sd::zone_begin_fiber(c, g_lv[1], u);
        EXPECT_EQ(c.depth, 0);
        sd::zone_end(c);
        EXPECT_EQ(u.context()->depth.load(), 0);
    }
    {
        // A zone that ends after its untracked fiber's context was reused never marks the new fiber.
        auto old_fiber = std::make_unique<svkt::Fiber>("untracked old");
        sd::ZoneState z;
        sd::zone_begin_fiber(z, g_lv[3], *old_fiber);
        sd::Context* const ctx = old_fiber->context();
        old_fiber.reset();
        std::unique_ptr<svkt::Fiber> reuser;
        for (uint32_t i = 0; i < 4 * g.untracked_cap && !reuser; ++i) {
            auto f = std::make_unique<svkt::Fiber>("untracked new");
            if (f->context() == ctx) reuser = std::move(f);
        }
        ASSERT_TRUE(reuser);
        EXPECT_EQ(reuser->context()->levels_seen.load(), 0);
        sd::zone_end(z);
        EXPECT_EQ(reuser->context()->levels_seen.load(), 0);
        EXPECT_EQ(reuser->context()->depth.load(), 0);
    }
    {
        // Side pool full too: further fibers are inert (counted), and one becomes free again at ~Fiber.
        std::vector<std::unique_ptr<svkt::Fiber>> untracked;
        while (untracked.size() < g.untracked_cap) {
            untracked.push_back(std::make_unique<svkt::Fiber>("untracked"));
            ASSERT_TRUE(in_pool(untracked.back()->context()));
        }
        EXPECT_EQ(g.untracked_fibers.load(), g.untracked_cap);
        const uint64_t inert0 = g.fibers_inert.load();
        {
            svkt::Fiber inert("inert");
            EXPECT_EQ(inert.context(), nullptr);
            EXPECT_EQ(inert.track_id(), 0);
            EXPECT_EQ(g.fibers_inert.load(), inert0 + 1);
            svkt::FiberScope s(inert);
            EXPECT_FALSE(s.entered());
            SVKT_FIBER_ZONE(inert, "fm_inert_zone");  // dropped
        }
        untracked.pop_back();
        svkt::Fiber again("untracked again");
        EXPECT_TRUE(in_pool(again.context()));
        EXPECT_EQ(g.fibers_inert.load(), inert0 + 1);
    }
    fill.clear();
    EXPECT_EQ(g.untracked_fibers.load(), 0);
}

// unknown fibers: a real slot that holds another track is ended; a slotless one only once no untracked fiber lives
TEST(FiberMeta, UnknownFibersARealSlotThatHoldsAnotherTrackIsEndedASlotlessOneOnlyOnceNoUntrackedFiberLives) {
    ensure_init();
    sd::Global& g = *sd::G();
    uint64_t dead = 0;
    {
        svkt::Fiber f("dead, metadata lost");
        dead = f.track_id();
        zone_on(f, 1);
        f.context()->levels_seen.store(0);  // as if its FiberEnd record had been lost
    }
    ASSERT_TRUE(churn_until_reused(dead));
    std::vector<std::unique_ptr<svkt::Fiber>> fill;
    std::vector<std::unique_ptr<svkt::Fiber>> untracked;
    while (untracked.size() < 2) {
        auto f = std::make_unique<svkt::Fiber>("filler");
        if (sd::fiber_track_slot(f->track_id()) == sd::kFiberNoSlot) untracked.push_back(std::move(f));
        else fill.push_back(std::move(f));
        ASSERT_LE(fill.size(), kMaxFibers);
    }
    const uint64_t u_alive = untracked[0]->track_id(), u_dead = untracked[1]->track_id();
    zone_on(*untracked[0], 1);
    zone_on(*untracked[1], 1);
    untracked[1]->context()->levels_seen.store(0);  // its FiberEnd lost too
    untracked[1].reset();
    {
        File f = save_and_load("fm_unknown1.svkt");
        check_clean(f);
        ASSERT_EQ(f.tracks.count(dead), 1);
        ASSERT_EQ(f.track_end.count(dead), 1);  // provably ended (slot rule), even with untracked fibers alive
        EXPECT_EQ(f.track_end.at(dead), 0);
        ASSERT_EQ(f.tracks.count(u_dead), 1);
        EXPECT_EQ(f.track_end.count(u_dead), 0);  // unknown without a slot: may be alive, not ended
        ASSERT_EQ(f.tracks.count(u_alive), 1);
        EXPECT_EQ(f.track_end.count(u_alive), 0);  // alive
        EXPECT_EQ(f.tracks.at(u_alive).name, "fiber " + std::to_string(sd::fiber_track_id(u_alive)));
    }
    untracked.clear();
    fill.clear();
    EXPECT_EQ(g.untracked_fibers.load(), 0);
    {
        File f = save_and_load("fm_unknown2.svkt");
        check_clean(f);
        ASSERT_EQ(f.track_end.count(u_dead), 1);  // no untracked fiber alive any more: ended, time unknown
        EXPECT_EQ(f.track_end.at(u_dead), 0);
        ASSERT_EQ(f.track_end.count(u_alive), 1);  // from its FiberEnd record
        EXPECT_NE(f.track_end.at(u_alive), 0);
        EXPECT_EQ(f.tracks.at(u_alive).name, "fiber " + std::to_string(sd::fiber_track_id(u_alive)));
    }
}

// fiber track id layout: bit 62 set, bit 63 never, slot field, 40-bit id wrap, fallback name
TEST(FiberMeta, FiberTrackIdLayoutBit62SetBit63NeverSlotField40BitIdWrapFallbackName) {
    ensure_init();
    sd::Global& g = *sd::G();
    sd::ThreadSlot* t = sd::current_slot();
    ASSERT_TRUE(t);
    const uint64_t base = (1ull << 41) - 2;  // unmasked, id << 22 would reach bit 63
    t->fiber_next = t->fiber_end;            // next create takes a new id block ...
    g.next_fiber_block.store(base);          // ... starting just below 2^41 (its id bits wrap at 2^40)
    std::vector<std::unique_ptr<svkt::Fiber>> fs;
    for (int i = 0; i < 4; ++i) fs.push_back(std::make_unique<svkt::Fiber>("id wrap " + std::to_string(i)));
    std::vector<uint64_t> tracks;
    for (int i = 0; i < 4; ++i) {
        const uint64_t tr = fs[static_cast<size_t>(i)]->track_id();
        tracks.push_back(tr);
        SCOPED_TRACE(::testing::Message() << "i = " << i);
        EXPECT_EQ((tr >> 63), 0);
        EXPECT_NE((tr & sd::kFiberTrackBit), 0);
        EXPECT_TRUE(sd::is_fiber_track(tr));
        EXPECT_LT(sd::fiber_track_slot(tr), g.max_fibers);
        EXPECT_EQ(sd::fiber_track_id(tr), ((base + static_cast<uint64_t>(i)) & sd::kFiberIdMask));
        const sd::TrackInfo info = sd::lookup_track(g, tr);
        EXPECT_TRUE(info.known);
        EXPECT_EQ(info.name, "id wrap " + std::to_string(i));
        zone_on(*fs[static_cast<size_t>(i)], 1);
    }
    EXPECT_EQ(sd::fiber_track_id(tracks[2]), 0);
    fs.clear();
    for (uint64_t tr : tracks) {
        ASSERT_TRUE(churn_until_reused(tr));
        const sd::TrackInfo info = sd::lookup_track(g, tr);  // a reused slot never returns the newer fiber
        EXPECT_FALSE(info.known);
        EXPECT_EQ(info.name, "fiber " + std::to_string(sd::fiber_track_id(tr)));
    }
    File f = save_and_load("fm_ids.svkt");
    check_clean(f);
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(f.tracks.count(tracks[static_cast<size_t>(i)]), 1);
        EXPECT_EQ(f.tracks.at(tracks[static_cast<size_t>(i)]).name, "id wrap " + std::to_string(i));
    }
}

// live encoder: an anonymous fiber ended and forgotten before its FiberEnd arrives is re-defined named
TEST(FiberMeta, LiveEncoderAnAnonymousFiberEndedAndForgottenBeforeItsFiberEndArrivesIsReDefinedNamed) {
    ensure_init();
    sd::Global& g = *sd::G();
    uint64_t t = 0;
    {
        svkt::Fiber f("backlog fiber");
        t = f.track_id();
        zone_on(f, 1);
    }
    ASSERT_TRUE(churn_until_reused(t));
    sd::Snapshot s;
    ASSERT_TRUE(sd::take_snapshot(s));
    std::vector<sd::rec::View> recs, ends;
    for_each_rec_tier(s, [&](const sd::rec::View& v, uint8_t) {
        if (v.kind == sd::rec::kRecFiberEnd && v.fiber == t) ends.push_back(v);
        else if (v.track == t) recs.push_back(v);
    });
    ASSERT_EQ(recs.size(), 1);
    ASSERT_EQ(ends.size(), 1);
    sd::WireEncoder enc(g, sd::EncoderOptions{});
    File f;
    EXPECT_TRUE(enc.add(recs[0]));  // live mode: the table no longer knows it, no FiberEnd seen yet
    enc.flush();
    ASSERT_EQ(enc.tracks().count(t), 1);
    EXPECT_FALSE(enc.tracks().at(t).known);
    enc.track_end(t, 0);  // what track maintenance does with an unknown fiber
    enc.forget_track(t);
    EXPECT_EQ(enc.anon_forgotten_size(), 1);
    EXPECT_FALSE(enc.add(ends[0]));  // metadata: not a record
    feed(f, enc.out());
    check_clean(f);
    EXPECT_EQ(f.trackdefs_received, 2);
    EXPECT_EQ(f.tracks.at(t).name, "backlog fiber");
    EXPECT_EQ(f.track_end.at(t), ends[0].t0);
    EXPECT_EQ(enc.anon_forgotten_size(), 0);
    EXPECT_EQ(enc.live_fiber_cache_size(), 1);
    EXPECT_EQ(enc.records_encoded(), 1);

    // Both per-connection structures stay bounded (FIFO) under churn.
    uint8_t payload[3] = {sd::rec::TagName, 0, 0};
    for (uint64_t i = 0; i < sd::WireEncoder::kLiveFiberMetaCap + 3000; ++i) {
        sd::rec::View v = ends[0];
        v.fiber = sd::kFiberTrackBit | ((i + 1) << sd::kFiberSlotBits) | (kMaxFibers + 5);  // slot past the table
        v.payload = payload;
        v.payload_len = sizeof payload;
        enc.add(v);
        const uint64_t anon = sd::kFiberTrackBit | ((i + 1) << sd::kFiberSlotBits) | (kMaxFibers + 7);
        enc.ensure_track(anon);
        enc.forget_track(anon);
    }
    enc.out().clear();
    EXPECT_EQ(enc.live_fiber_cache_size(), sd::WireEncoder::kLiveFiberMetaCap);
    EXPECT_EQ(enc.anon_forgotten_size(), sd::WireEncoder::kLiveFiberMetaCap);
}

#if !defined(_WIN32)
// fork child: destroying a Fiber writes nothing and does not crash
TEST(FiberMeta, ForkChildDestroyingAFiberWritesNothingAndDoesNotCrash) {
    ensure_init();
    auto f = std::make_unique<svkt::Fiber>("forked fiber");
    zone_on(*f, 1);
    const pid_t pid = fork();
    if (pid == 0) {
        alarm(20);
        sd::Global& g = *sd::G();
        uint64_t before = 0, after = 0;
        for (uint32_t i = 0; i < g.max_threads; ++i) before += g.slots[i].n_written.load();
        f.reset();
        for (uint32_t i = 0; i < g.max_threads; ++i) after += g.slots[i].n_written.load();
        _exit(before == after ? 0 : 3);
    }
    ASSERT_GT(pid, 0);
    int st = 0;
    ASSERT_EQ(waitpid(pid, &st, 0), pid);
    EXPECT_TRUE(WIFEXITED(st));
    EXPECT_EQ(WEXITSTATUS(st), 0);
    const uint64_t t = f->track_id();
    f.reset();
    EXPECT_EQ(end_level(t), 1);  // the parent still records it
}
#endif

// Shuts the library down and re-initializes it (init() keeps the first config): the test cases after it find
// it active as before.
// after shutdown(): destroying a fiber writes nothing; it is inert and harmless
TEST(FiberMeta, AfterShutdownDestroyingAFiberWritesNothingItIsInertAndHarmless) {
    ensure_init();
    auto f = std::make_unique<svkt::Fiber>("outlives shutdown");
    const uint64_t t = f->track_id();
    zone_on(*f, 2);
    svkt::shutdown();
    const uint64_t w0 = written_total();
    f.reset();
    EXPECT_EQ(written_total(), w0);
    EXPECT_EQ(end_level(t), -1);
    ASSERT_TRUE(svkt::init(fm_config()));
    {
        svkt::Fiber g2("after re-init");
        zone_on(g2, 1);
        const uint64_t t2 = g2.track_id();
        (void)t2;
    }
}
