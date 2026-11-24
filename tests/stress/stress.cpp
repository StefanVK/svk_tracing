// r5 verify-concurrency: adversarial stress of the lock-free chunk handoff, the R1/R2 lock policy,
// unlocked discard bookkeeping and the fiber-metadata retention (not product code).
//
// Load: W pure writers (instants with arg i, deterministic level by i; checked), M mixed writers
// (nested zones, messages, flows, counters), thread churn (short-lived threads, slot reuse,
// fibers destroyed on exiting threads), fiber churn (fibers hopping between threads via
// FiberScope, SVKT_FIBER_ZONE from other threads, renames, destruction on random threads), a
// "descheduled" pool-lock / tier-mutex holder, service pause toggling, snapshot checker,
// saver (native + decode), streaming consumer (reconnects).
//
// Checks: (1) no silent holes: a missing qualifying record of a checked writer between two retained
// records inside a TierCoverage range must be accounted as dropped-at-switch (g_loss_test_hook kind 0);
// (2) coverage ranges of one thread are disjoint and ordered by tier; (3) per-thread tier seq order;
// (4) saved files and live streams decode without errors, no duplicate live records;
// (5) pool accounting at checkpoints: every chunk exactly once in free stack / FIFOs / demo / limbo /
// writing, states consistent, counts consistent.
#include "core.hpp"
#include "snapshot.hpp"
#include "svkt_test_consumer.hpp"
#include "test_common.hpp"

#include <svkt/coro.hpp>
#include <svkt/svkt.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if !defined(_WIN32)
#include <time.h>
#else
#include <windows.h>
#endif

using namespace svkt::detail;
using Clock = std::chrono::steady_clock;

namespace {

int g_writers = 16, g_mixed = 4, g_fiber_workers = 4;
int g_seconds = 60;
bool g_holder = true, g_pause_toggle = true, g_stream = true, g_save = true;
uint32_t g_chunk = 4096;
uint32_t g_scale = 1;
bool g_check_turned = false;
bool g_turn_tier0 = false;

std::atomic<bool> g_stop{false};
std::atomic<bool> g_hold{false};  // checkpoint request
std::atomic<int> g_parked{0};
std::atomic<int> g_participants{0};  // threads that must park at a checkpoint

std::atomic<uint64_t> g_fail{0};
#define FAILF(...)                                      \
    do {                                                \
        if (g_fail.fetch_add(1) < 40) {                 \
            std::fprintf(stderr, "FAIL: " __VA_ARGS__); \
            std::fprintf(stderr, "\n");                 \
        }                                               \
    } while (0)

void park_if_requested() {
    if (!g_hold.load(std::memory_order_acquire)) return;
    g_parked.fetch_add(1);
    while (g_hold.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    g_parked.fetch_sub(1);
}

struct Participant {
    Participant() { g_participants.fetch_add(1); }
    ~Participant() { g_participants.fetch_sub(1); }
};

constinit svkt::SourceLoc g_lv[4] = {
    {"w0", "f", "stress.cpp", 1, 0, svkt::Level::Detail},
    {"w1", "f", "stress.cpp", 2, 0, svkt::Level::Normal},
    {"w2", "f", "stress.cpp", 3, 0, svkt::Level::Important},
    {"w3", "f", "stress.cpp", 4, 0, svkt::Level::Critical},
};
inline int lv_of(uint64_t i) { return (i % 64 == 0) ? 3 : (i % 16 == 0) ? 2 : (i % 4 == 0) ? 1 : 0; }
// Instant "w<level>" with arg i: what SVKT_INSTANT(...).args("i", ...) expands to, at a site chosen at run time.
inline void emit_i(uint64_t i) {
    namespace d = svkt::detail;
    d::InstantHead{&g_lv[lv_of(i)], 0}->*d::Builder<d::chain::Root>{}.args("i", static_cast<int64_t>(i));
}

// loss accounting (g_loss_test_hook)
struct LossSet {
    std::mutex mu;
    std::unordered_map<uint64_t, std::unordered_set<uint64_t>> k0, k1;  // src -> seqs
    std::unordered_map<uint64_t, std::unordered_set<uint64_t>> self0;   // drops seen by the writer itself
} g_loss;
void loss_hook(uint64_t src, uint64_t seq, int kind) {
    // Kind 2 (every record of a chunk dropped without demotion, reclaim_drop) is not needed here: holes
    // are judged inside TierCoverage only. Such a drop clips the ranges of tiers >= 1 (t_lost); tier
    // 0's range starts at the thread's retained tier-0 data, newer than a dropped head (a pinned head
    // left behind a dropped chunk is aged by the snapshot, TierState::gap_seq). Recording millions of
    // them would slow the writers and the checker down.
    if (kind == 2) return;
    std::lock_guard<std::mutex> lk(g_loss.mu);
    (kind == 0 ? g_loss.k0 : g_loss.k1)[src].insert(seq & ((1ull << 40) - 1));
}

inline uint64_t thread_cpu_ns() {
#if defined(_WIN32)
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return static_cast<uint64_t>(static_cast<double>(c) * G()->ns_per_tick);
#else
    timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#endif
}
inline uint64_t wall_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}
std::atomic<uint64_t> g_bl_meas{0}, g_bl_over1ms{0}, g_bl_over1ms_oncpu{0}, g_bl_max_cpu{0};
std::atomic<uint64_t> g_sw_meas{0}, g_sw_over1ms{0}, g_sw_over1ms_oncpu{0}, g_sw_over100us{0}, g_sw_max_wall{0},
    g_sw_max_cpu{0};
void amax(std::atomic<uint64_t>& a, uint64_t v) {
    uint64_t c = a.load();
    while (v > c && !a.compare_exchange_weak(c, v)) {
    }
}
std::mutex g_wmu;
std::set<uint64_t> g_writer_tracks;  // checked writers' tracks
// Per-writer log of the records the writer itself saw dropped at a chunk switch (its own
// n_dropped_no_chunk went up during the emit), ascending seqs; pruned below the oldest retained seq.
struct WriterLog {
    std::mutex mu;
    std::vector<uint64_t> drops;
};
std::map<uint64_t, WriterLog*> g_wlogs;
bool g_use_hook = false;
struct HoleRec {
    uint64_t src, seq;
};
std::mutex g_hmu;
std::vector<HoleRec> g_holes;

// ---------------------------------------------------------------------------------------------
void pure_writer(int id) {
    Participant p;
    uint64_t i = 0;
    std::mt19937 rng(id * 7919u);
    // first record -> attach -> register track
    emit_i(i);
    ++i;
    WriterLog* wl = new WriterLog;
    {
        std::lock_guard<std::mutex> lk(g_wmu);
        g_writer_tracks.insert(current_track());
        g_wlogs[current_track()] = wl;
    }
    ThreadSlot* me = current_slot();
    (void)current_track();
    const uint64_t base_seq = me->seq - (i - 1);  // seq of record i = base_seq + i (me->seq = seq of record i-1)
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        const int burst = 50 + static_cast<int>(rng() % 2000);
        for (int b = 0; b < burst; ++b) {
            const uint64_t d0 = me->n_dropped_no_chunk.load(std::memory_order_relaxed);
            const bool sw = me->write_off + 64 > me->cap;  // this emit switches chunks
            const bool bl = !sw && (i % 128) == 7;         // control: a non-switching emit
            uint64_t w0 = 0, c0 = 0;
            if (sw || bl) {
                c0 = thread_cpu_ns();
                w0 = wall_ns();
            }
            emit_i(i);
            if (bl) {
                const uint64_t w1 = wall_ns(), c1 = thread_cpu_ns();
                g_bl_meas.fetch_add(1, std::memory_order_relaxed);
                if (w1 - w0 > 1000000) {
                    g_bl_over1ms.fetch_add(1, std::memory_order_relaxed);
                    if (c1 - c0 > 200000) g_bl_over1ms_oncpu.fetch_add(1, std::memory_order_relaxed);
                }
                amax(g_bl_max_cpu, c1 - c0);
            }
            if (sw) {
                const uint64_t w1 = wall_ns(), c1 = thread_cpu_ns();
                const uint64_t dw = w1 - w0, dc = c1 - c0;
                g_sw_meas.fetch_add(1, std::memory_order_relaxed);
                if (dw > 100000) g_sw_over100us.fetch_add(1, std::memory_order_relaxed);
                if (dw > 1000000) {
                    g_sw_over1ms.fetch_add(1, std::memory_order_relaxed);
                    if (dc > 200000) g_sw_over1ms_oncpu.fetch_add(1, std::memory_order_relaxed);
                }
                amax(g_sw_max_wall, dw);
                amax(g_sw_max_cpu, dc);
            }
            if (me->n_dropped_no_chunk.load(std::memory_order_relaxed) != d0) {
                std::lock_guard<std::mutex> lk(wl->mu);
                wl->drops.push_back((base_seq + i) & ((1ull << 40) - 1));
            }
            ++i;
        }
        const uint32_t r = rng() % 100;
        if (r < 10) std::this_thread::sleep_for(std::chrono::microseconds(rng() % 2000));
        else if (r < 30) std::this_thread::yield();
    }
}

void mixed_work(std::mt19937& rng, int n) {
    for (int k = 0; k < n; ++k) {
        switch (rng() % 8) {
            case 0: {
                SVKT_ZONE("mz_outer", svkt::Level::Normal);
                {
                    SVKT_ZONE("mz_d", svkt::Level::Detail);
                }
                {
                    SVKT_ZONE("mz_args").args("k", k, "s", "hello");
                }
                break;
            }
            case 1: SVKT_MESSAGEF(svkt::Level::Important, "msg %d", k); break;
            case 2: {
                const uint64_t fid = svkt::new_flow_id();
                SVKT_ZONE("mz_flow", svkt::Level::Normal);
                SVKT_FLOW_BEGIN(fid);
                SVKT_FLOW_END(fid);
                break;
            }
            case 3: SVKT_PLOT("mz_plot", static_cast<double>(k)); break;
            case 4: SVKT_FRAME("mz_frame"); break;
            case 5: {
                SVKT_ZONE("mz_crit", svkt::Level::Critical);
                break;
            }
            default: {
                SVKT_ZONE("mz_detail", svkt::Level::Detail);
                break;
            }
        }
    }
}

void mixed_writer(int id) {
    Participant p;
    std::mt19937 rng(id * 104729u);
    char nm[32];
    std::snprintf(nm, sizeof nm, "mixed-%d", id);
    svkt::set_thread_name(nm);
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        mixed_work(rng, 200);
        if (rng() % 10 == 0) std::this_thread::sleep_for(std::chrono::microseconds(rng() % 500));
    }
}

// ---------------------------------------------------------------------------------------------
// Fiber churn: a shared pool of fibers; workers take one, enter it (FiberScope), record, maybe
// rename, release it; sometimes record SVKT_FIBER_ZONE on a fiber without entering; destroy and
// replace on random threads.
struct FiberSlot {
    std::mutex mu;
    std::unique_ptr<svkt::Fiber> f;
    uint64_t n = 0;
};
constexpr int kFiberSlots = 192;
FiberSlot g_fibers[kFiberSlots];
std::atomic<uint64_t> g_fiber_made{0}, g_fiber_destroyed{0};

void fiber_worker(int id) {
    Participant p;
    std::mt19937 rng(id * 15485863u);
    char nm[48];
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        FiberSlot& s = g_fibers[rng() % kFiberSlots];
        std::unique_lock<std::mutex> lk(s.mu, std::try_to_lock);
        if (!lk.owns_lock()) continue;
        if (!s.f) {
            std::snprintf(nm, sizeof nm, "fb-%llu", static_cast<unsigned long long>(g_fiber_made.fetch_add(1)));
            s.f = std::make_unique<svkt::Fiber>(nm);
            s.n = 0;
        }
        const uint32_t r = rng() % 100;
        if (r < 60) {
            svkt::FiberScope fs(*s.f);
            mixed_work(rng, 5 + rng() % 40);
            if (rng() % 50 == 0) {
                std::snprintf(nm, sizeof nm, "fb-renamed-%llu", static_cast<unsigned long long>(rng()));
                s.f->set_name(nm);
            }
        } else if (r < 80) {
            SVKT_FIBER_ZONE(*s.f, "fz");
            if (rng() % 8 == 0) {
                SVKT_FIBER_ZONE(*s.f, "fz_inner");
            }
        } else if (r < 92 && ++s.n > 3) {
            s.f.reset();
            g_fiber_destroyed.fetch_add(1);
        } else {
            lk.unlock();
            std::this_thread::sleep_for(std::chrono::microseconds(rng() % 200));
        }
    }
}

// Short-lived threads: attach, record, create and destroy a fiber, exit.
void churn_spawner() {
    Participant p;
    std::mt19937 rng(4242);
    uint64_t n = 0;
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        std::vector<std::thread> ts;
        const int k = 2 + static_cast<int>(rng() % 6);
        for (int j = 0; j < k; ++j) {
            const uint32_t seed = rng();
            ts.emplace_back([seed, n, j] {
                std::mt19937 r2(seed);
                char nm[32];
                std::snprintf(nm, sizeof nm, "churn-%llu-%d", static_cast<unsigned long long>(n), j);
                svkt::set_thread_name(nm);
                mixed_work(r2, 50 + r2() % 400);
                {
                    svkt::Fiber f("churn-fiber");
                    svkt::FiberScope fs(f);
                    mixed_work(r2, 10);
                }
                if (r2() % 3 == 0) {
                    // a fiber that outlives nothing: destroyed after the thread recorded in it on another
                    std::lock_guard<std::mutex> lk(g_fibers[0].mu);
                    if (g_fibers[0].f) {
                        SVKT_FIBER_ZONE(*g_fibers[0].f, "churn_fz");
                    }
                }
            });
        }
        for (auto& t : ts) t.join();
        ++n;
        std::this_thread::sleep_for(std::chrono::microseconds(rng() % 3000));
    }
}

// "Descheduled" pool-lock holder (and tier-mutex holder).
void holder() {
    Participant p;
    std::mt19937 rng(99);
    Global& g = *G();
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        std::this_thread::sleep_for(std::chrono::milliseconds(100 + rng() % 300));
        const uint32_t ms = 1 + rng() % 8;
        const uint32_t which = rng() % 3;
        if (which == 0) {
            BulkLock lk(g.mu);
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        } else if (which == 1 && g.ntiers > 1) {
#ifdef HEAD_COMPAT
            std::lock_guard<std::mutex> tl(g.tiers[1].mu);
#else
            polite_lock(g.tiers[1].mu);
            std::lock_guard<std::mutex> tl(g.tiers[1].mu, std::adopt_lock);
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        } else {
#ifdef HEAD_COMPAT
            std::lock_guard<PoolMutex> lk(g.mu);
#else
            g.mu.lock_urgent();
            std::lock_guard<PoolMutex> lk(g.mu, std::adopt_lock);
#endif
            std::this_thread::sleep_for(std::chrono::microseconds(200 + rng() % 2000));
        }
    }
}

void pause_toggler() {
    Participant p;
    std::mt19937 rng(7);
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        std::this_thread::sleep_for(std::chrono::milliseconds(300 + rng() % 700));
        service_pause(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(20 + rng() % 150));
        service_pause(false);
    }
}

// ---------------------------------------------------------------------------------------------
// Snapshot checks
struct SnapStats {
    uint64_t snaps = 0, ranges = 0, gaps_checked = 0, missing_k0 = 0, missing_k1_in_range = 0, holes = 0, overlap = 0,
             order_inv = 0, base_mismatch = 0, fiber_refs = 0, fiber_orphans = 0, chunks_missed = 0, records = 0,
             turned_over = 0;
} g_ss;

int64_t arg_i(const rec::View& v) {
    rec::PayloadReader pr(v.payload, v.payload_len);
    rec::Item it;
    while (pr.next(it))
        if (it.tag == rec::TagArg && it.str == "i") return static_cast<int64_t>(it.u);
    return -1;
}

void check_snapshot(const Snapshot& s) {
    std::set<uint64_t> writers;
    {
        std::lock_guard<std::mutex> lk(g_wmu);
        writers = g_writer_tracks;
    }
    struct R {
        uint64_t seq, t;
        uint8_t tier, src_kind;
        int64_t i;
    };
    std::unordered_map<uint64_t, std::vector<R>> per;
    std::unordered_set<uint64_t> fiber_tracks_ref, fiber_end_tracks;
    for (const SnapChunk& c : s.chunks) {
        const uint8_t* p = c.bytes.data();
        const size_t n = c.bytes.size();
        rec::View v;
        for (size_t off = 0; off < n;) {
            if (!rec::decode(p + off, n - off, c.owner_track, v)) {
                FAILF("undecodable record in snapshot chunk (tier %d source %d off %zu)", c.tier, c.source, off);
                break;
            }
            off += v.size;
#ifndef HEAD_COMPAT
            if (v.kind == rec::kRecFiberEnd) {
                fiber_end_tracks.insert(v.fiber);
                continue;
            }
#endif
            if (is_fiber_track(v.track)) fiber_tracks_ref.insert(v.track);
            if (v.kind == static_cast<uint8_t>(svkt::proto::Rec::FiberSlice) && is_fiber_track(v.fiber))
                fiber_tracks_ref.insert(v.fiber);
            if (!writers.count(v.src) || v.kind != static_cast<uint8_t>(svkt::proto::Rec::Instant)) continue;
            per[v.src].push_back(R{v.seq, v.t1, c.tier, c.source, arg_i(v)});
        }
    }
    g_ss.snaps++;
    g_ss.records += s.records;
    g_ss.chunks_missed += s.chunks_missed;
    // fiber metadata presence (orphans: referenced fibers with no entry / FiberEnd -> fallback name)
    {
        std::unordered_set<uint64_t> known;
#ifndef HEAD_COMPAT
        for (const auto& m : s.fibers) known.insert(m.track);
        for (const auto& m : s.fibers_at_start) known.insert(m.track);
        for (uint64_t t : fiber_tracks_ref) {
            ++g_ss.fiber_refs;
            if (!known.count(t) && !fiber_end_tracks.count(t) && fiber_track_slot(t) != kFiberNoSlot)
                ++g_ss.fiber_orphans;
        }
#endif
    }
    std::map<uint64_t, std::vector<const CoverageInfo*>> cov;
    for (const auto& ci : s.coverage) {
        cov[ci.src].push_back(&ci);
        if (ci.t_first > ci.t_last)
            FAILF("coverage t_first > t_last (src %llx tier %d)", (unsigned long long)ci.src, ci.tier);
    }
    // (2) disjoint, ordered by tier
    for (auto& kv : cov) {
        for (const CoverageInfo* a : kv.second)
            for (const CoverageInfo* b : kv.second)
                if (a->tier < b->tier && a->t_first < b->t_last) {
                    ++g_ss.overlap;
                    FAILF("coverage overlap src %llx tier %d [%llu,%llu] vs tier %d [%llu,%llu]",
                          (unsigned long long)kv.first, a->tier, (unsigned long long)a->t_first,
                          (unsigned long long)a->t_last, b->tier, (unsigned long long)b->t_first,
                          (unsigned long long)b->t_last);
                }
    }
    std::map<uint64_t, WriterLog*> wlogs;
    {
        std::lock_guard<std::mutex> lk(g_wmu);
        wlogs = g_wlogs;
    }
    for (auto& kv : per) {
        auto& rs = kv.second;
        std::sort(rs.begin(), rs.end(), [](const R& a, const R& b) { return a.seq < b.seq; });
        // base consistency: seq - i constant
        int64_t base = static_cast<int64_t>(rs[0].seq) - rs[0].i;
        for (const R& r : rs)
            if (static_cast<int64_t>(r.seq) - r.i != base) {
                ++g_ss.base_mismatch;
                FAILF("writer %llx: seq %llu has i %lld, base %lld", (unsigned long long)kv.first,
                      (unsigned long long)r.seq, (long long)r.i, (long long)base);
                break;
            }
        // (3) tier order: seqs in tier k+1 below seqs in tier k
        uint64_t max_seq[kMaxTiers] = {}, min_seq[kMaxTiers];
        for (auto& m : min_seq) m = ~0ull;
        for (const R& r : rs) {
            max_seq[r.tier] = std::max(max_seq[r.tier], r.seq);
            min_seq[r.tier] = std::min(min_seq[r.tier], r.seq);
        }
        for (uint32_t k = 0; k + 1 < kMaxTiers; ++k)
            for (uint32_t j = k + 1; j < kMaxTiers; ++j)
                if (min_seq[k] != ~0ull && max_seq[j] && max_seq[j] > min_seq[k]) ++g_ss.order_inv;
        // (1) holes inside coverage ranges
        auto cit = cov.find(kv.first);
        if (cit == cov.end()) continue;
        WriterLog* wl = wlogs.count(kv.first) ? wlogs[kv.first] : nullptr;
        if (!wl) continue;
        std::lock_guard<std::mutex> wlk(wl->mu);
        auto dropped = [&](uint64_t q) { return std::binary_search(wl->drops.begin(), wl->drops.end(), q); };
        auto lostdemote = [&](uint64_t q) {
            if (!g_use_hook) return false;
            std::lock_guard<std::mutex> lk(g_loss.mu);
            auto it = g_loss.k1.find(kv.first);
            return it != g_loss.k1.end() && it->second.count(q) != 0;
        };
        struct Pruner {
            WriterLog* w;
            uint64_t lo;
            ~Pruner() { w->drops.erase(w->drops.begin(), std::lower_bound(w->drops.begin(), w->drops.end(), lo)); }
        } pruner{wl, rs.front().seq > 2000000 ? rs.front().seq - 2000000 : 0};
        for (const CoverageInfo* ci : cit->second) {
            ++g_ss.ranges;
            for (size_t x = 1; x < rs.size(); ++x) {
                const R& a = rs[x - 1];
                const R& b = rs[x];
                if (b.seq == a.seq + 1) continue;
                if (!(ci->t_first <= a.t && b.t <= ci->t_last)) continue;
                ++g_ss.gaps_checked;
                for (uint64_t q = a.seq + 1; q < b.seq; ++q) {
                    const int64_t iq = static_cast<int64_t>(q) - base;
                    if (iq < 0 || lv_of(static_cast<uint64_t>(iq)) < ci->min_level) continue;
                    if (dropped(q)) {
                        ++g_ss.missing_k0;
                        continue;
                    }
                    const bool ld = lostdemote(q);
                    if (ld) ++g_ss.missing_k1_in_range;
                    ++g_ss.holes;
                    {
                        std::lock_guard<std::mutex> hl(g_hmu);
                        g_holes.push_back({kv.first, q});
                    }
                    if (g_ss.holes <= 2) {
                        // dump this writer's snapshot pieces (also when the snapshot missed or aged
                        // chunks: a piece's tier, source and owner tell where it came from)
                        int pi = 0;
                        for (const SnapChunk& c : s.chunks) {
                            ++pi;
                            uint64_t lo = ~0ull, hi = 0, nn = 0;
                            rec::View v2;
                            for (size_t off = 0; off < c.bytes.size();) {
                                if (!rec::decode(c.bytes.data() + off, c.bytes.size() - off, c.owner_track, v2)) break;
                                off += v2.size;
                                if (v2.src != kv.first) continue;
                                lo = std::min(lo, v2.seq);
                                hi = std::max(hi, v2.seq);
                                ++nn;
                            }
                            if (nn)
                                std::fprintf(stderr,
                                             "   piece %d: tier %d source %d owner %llx bytes %zu: seqs %llu..%llu "
                                             "(%llu records)\n",
                                             pi, c.tier, c.source, (unsigned long long)c.owner_track, c.bytes.size(),
                                             (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)nn);
                        }
                    }
                    FAILF(
                        "silent hole: writer %llx seq %llu (lv %d, %s) missing inside tier-%d coverage [%llu,%llu] min "
                        "%d; "
                        "neighbours %llu (tier %d src %d, t %llu) and %llu (tier %d src %d, t %llu); snapshot missed "
                        "%llu aged %llu dup %llu",
                        (unsigned long long)kv.first, (unsigned long long)q, lv_of(static_cast<uint64_t>(iq)),
                        ld ? "lost-demote" : "unaccounted", ci->tier, (unsigned long long)ci->t_first,
                        (unsigned long long)ci->t_last, ci->min_level, (unsigned long long)a.seq, a.tier, a.src_kind,
                        (unsigned long long)a.t, (unsigned long long)b.seq, b.tier, b.src_kind, (unsigned long long)b.t,
                        (unsigned long long)s.chunks_missed, (unsigned long long)s.records_aged,
                        (unsigned long long)s.duplicates);
                    break;
                }
            }
        }
    }
}

void snapshotter() {
    Participant p;
    std::mt19937 rng(5);
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        Global& g = *G();
        uint64_t rem0[kMaxTiers];
        for (uint32_t k = 0; k < g.ntiers; ++k) rem0[k] = g.tiers[k].removed.load();
        Snapshot s;
        if (!take_snapshot(s)) FAILF("take_snapshot failed");
        bool turned = false;
        for (uint32_t k = g_turn_tier0 ? 0 : 1; k < g.ntiers; ++k)
            if (g.tiers[k].removed.load() - rem0[k] >= (g_turn_tier0 ? g.tiers[k].budget / 2 : g.tiers[k].budget))
                turned = true;
        if (turned && !g_check_turned) {
            ++g_ss.turned_over;
            continue;
        }
        check_snapshot(s);
        std::this_thread::sleep_for(std::chrono::milliseconds(20 + rng() % 120));
    }
}

std::string g_dir;
std::atomic<uint64_t> g_saves{0}, g_save_err{0}, g_json{0};
void saver() {
    Participant p;
    std::mt19937 rng(11);
    uint64_t n = 0;
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        const std::string path = g_dir + "/s" + std::to_string(n % 2) + ".svkt";
        if (!svkt::save(path.c_str())) {
            FAILF("save failed");
        } else {
            svkt_test::File f = svkt_test::load(path);
            g_saves++;
            if (!f.errors.empty()) {
                g_save_err++;
                FAILF("saved file decode error: %s (%zu errors)", f.errors[0].c_str(), f.errors.size());
            }
            if (f.undefined_refs) FAILF("saved file: %zu undefined refs", f.undefined_refs);
            for (const auto& kv : f.track_end)
                if (!f.tracks.count(kv.first)) FAILF("TrackEnd for undefined track %llx", (unsigned long long)kv.first);
        }
        if (n % 10 == 5) {
            const std::string jp = g_dir + "/s.json";
            if (svkt::export_chrome_json(jp.c_str())) g_json++;
            else FAILF("json export failed");
        }
        ++n;
        std::this_thread::sleep_for(std::chrono::milliseconds(100 + rng() % 400));
    }
}

std::atomic<uint64_t> g_conns{0}, g_live_dupes{0}, g_stream_err{0}, g_stream_bytes{0}, g_stream_instants{0};
void consumer() {
    Participant p;
    std::mt19937 rng(13);
    const uint16_t port = svkt::stats().port;
    while (!g_stop.load(std::memory_order_relaxed)) {
        park_if_requested();
        svkt_test::Consumer c;
        if (!c.connect(port)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        g_conns++;
        const auto until = Clock::now() + std::chrono::milliseconds(500 + rng() % 4000);
        while (Clock::now() < until && !g_stop.load(std::memory_order_relaxed)) {
            if (g_hold.load()) break;
            c.pump_for(50);
            if (c.f.instants.size() > 400000 || c.f.zones.size() > 400000) break;  // bound harness memory
        }
        if (!c.f.errors.empty()) {
            g_stream_err++;
            FAILF("stream decode error: %s", c.f.errors[0].c_str());
        }
        if (c.f.undefined_refs) FAILF("stream: %zu undefined refs", c.f.undefined_refs);
        // duplicates of checked-writer instants within one connection
        std::set<std::pair<uint64_t, uint64_t>> seen;
        uint64_t dup = 0;
        for (const auto& in : c.f.instants) {
            const svkt_test::Arg* a = c.f.arg(in.args, "i");
            if (!a) continue;
            if (!seen.insert({in.track, a->u}).second) ++dup;
        }
        g_stream_instants += seen.size();
        if (dup) {
            g_live_dupes += dup;
            FAILF("stream: %llu duplicate writer records in one connection", (unsigned long long)dup);
        }
        g_stream_bytes += c.bytes_received;
        if (rng() % 2) c.bye();
        c.disconnect();
    }
}

// ---------------------------------------------------------------------------------------------
// Pool accounting at a checkpoint (all recording threads parked, service paused and idle).
#ifdef HEAD_COMPAT
void pool_check(const char* when) { std::printf("[%s] pool check skipped (HEAD)\n", when); }
#else
void pool_check(const char* when) {
    Global& g = *G();
    service_pause(true);
    {
        const uint64_t v = g.svc_passes.load();
        const auto until = Clock::now() + std::chrono::seconds(5);
        while (g.svc_passes.load() < v + 2 && Clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto until = Clock::now() + std::chrono::seconds(5);
    while ((g.recycles_in_flight.load() != 0) && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    BulkLock lk(g.mu);                         // (drains the closed list)
    std::vector<uint8_t> where(g.nchunks, 0);  // 0 none, 1 free, 2 fifo, 3 demo, 4 limbo, 5 writing
    uint64_t bad = 0;
    auto mark = [&](uint32_t idx, uint8_t w) {
        if (idx >= g.nchunks) {
            FAILF("[%s] chunk index %u out of range (place %d)", when, idx, w);
            ++bad;
            return;
        }
        if (where[idx]) {
            FAILF("[%s] chunk %u in two places (%d and %d)", when, idx, where[idx], w);
            ++bad;
        }
        where[idx] = w;
    };
    if (g.fl.closed_head.load() != kNone) FAILF("[%s] closed list not empty under the lock", when);
    uint32_t nfree = 0;
    for (uint32_t i = static_cast<uint32_t>(g.fl.free_head.load()); i != kNone && nfree <= g.nchunks;
         i = g.chunks[i].link.load()) {
        mark(i, 1);
        ++nfree;
        if (g.chunks[i].state.load() != ChunkState::Free)
            FAILF("[%s] free-stack chunk %u state %d", when, i, (int)g.chunks[i].state.load());
        if (g.chunks[i].pins.load()) FAILF("[%s] free-stack chunk %u pinned", when, i);
    }
    if (nfree != g.fl.free_count.load())
        FAILF("[%s] free stack length %u != free_count %u", when, nfree, g.fl.free_count.load());
    uint32_t per_tier[kMaxTiers] = {};
    for (uint32_t k = 0; k < g.ntiers; ++k) {
        uint32_t n = 0, prev = kNone;
        uint64_t last_seq = 0;
        for (uint32_t i = g.tiers[k].head; i != kNone && n <= g.nchunks; i = g.chunks[i].next) {
            mark(i, 2);
            ++n;
            const ChunkHdr& c = g.chunks[i];
            if (c.state.load() != ChunkState::Closed || c.tier != k)
                FAILF("[%s] tier %u FIFO chunk %u state %d tier %d", when, k, i, (int)c.state.load(), c.tier);
            if (c.prev != prev) FAILF("[%s] tier %u FIFO chunk %u prev link broken", when, k, i);
            if (c.close_seq <= last_seq && k == 0) FAILF("[%s] tier 0 FIFO close_seq not increasing at %u", when, i);
            last_seq = c.close_seq;
            prev = i;
        }
        if (n != g.tiers[k].fifo_count)
            FAILF("[%s] tier %u fifo_count %u != walked %u", when, k, g.tiers[k].fifo_count, n);
        per_tier[k] = n;
        if (g.tiers[k].demo != kNone) {
            mark(g.tiers[k].demo, 3);
            per_tier[k]++;
            if (g.chunks[g.tiers[k].demo].state.load() != ChunkState::Demotion)
                FAILF("[%s] tier %u demo chunk state %d", when, k, (int)g.chunks[g.tiers[k].demo].state.load());
        }
    }
    uint32_t nlimbo = 0;
    for (uint32_t i = g.limbo_head; i != kNone && nlimbo <= g.nchunks; i = g.chunks[i].next) {
        mark(i, 4);
        ++nlimbo;
    }
    uint32_t nwriting = 0;
    for (uint32_t s = 0; s < g.max_threads; ++s) {
        const ThreadSlot& t = g.slots[s];
        const uint32_t c = t.chunk.load();
        if (c == kNone) continue;
        if (t.state.load() != SlotState::Active)
            FAILF("[%s] slot %u (state %d) still names chunk %u", when, s, (int)t.state.load(), c);
        mark(c, 5);
        ++nwriting;
        if (g.chunks[c].state.load() != ChunkState::Writing || g.chunks[c].owner_track.load() != t.ctx.track.load())
            FAILF("[%s] slot %u writing chunk %u state %d owner mismatch", when, s, c, (int)g.chunks[c].state.load());
    }
    per_tier[0] += nwriting;
    uint32_t missing = 0;
    for (uint32_t i = 0; i < g.nchunks; ++i)
        if (!where[i]) {
            if (missing < 5)
                FAILF("[%s] chunk %u is nowhere (state %d tier %d pins %u)", when, i, (int)g.chunks[i].state.load(),
                      g.chunks[i].tier, g.chunks[i].pins.load());
            ++missing;
        }
    for (uint32_t k = 0; k < g.ntiers; ++k)
        if (per_tier[k] != g.tiers[k].count.load())
            FAILF("[%s] tier %u count %u != fifo+demo(+writing) %u", when, k, g.tiers[k].count.load(), per_tier[k]);
    std::printf("[%s] pool: nchunks %u free %u limbo %u writing %u fifo/demo per tier %u %u %u; missing %u bad %llu\n",
                when, g.nchunks, nfree, nlimbo, nwriting, per_tier[0], g.ntiers > 1 ? per_tier[1] : 0,
                g.ntiers > 2 ? per_tier[2] : 0, missing, (unsigned long long)bad);
    std::fflush(stdout);
}

#endif
void checkpoint(const char* when) {
    g_hold.store(true, std::memory_order_release);
    const auto until = Clock::now() + std::chrono::seconds(60);
    while (g_parked.load() < g_participants.load() && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (g_parked.load() < g_participants.load()) {
        FAILF("[%s] checkpoint: only %d of %d threads parked within 60 s (hang?)", when, g_parked.load(),
              g_participants.load());
    } else {
        pool_check(when);
    }
    service_pause(false);
    g_hold.store(false, std::memory_order_release);
}

}  // namespace

int main(int argc, char** argv) {
    for (int a = 1; a < argc; ++a) {
        std::string s = argv[a];
        auto val = [&](const char* k) -> const char* {
            return s.rfind(k, 0) == 0 ? s.c_str() + std::strlen(k) : nullptr;
        };
        if (const char* v = val("--seconds=")) g_seconds = std::atoi(v);
        else if (const char* v2 = val("--writers=")) g_writers = std::atoi(v2);
        else if (const char* v3 = val("--mixed=")) g_mixed = std::atoi(v3);
        else if (const char* v4 = val("--fibers=")) g_fiber_workers = std::atoi(v4);
        else if (const char* v5 = val("--chunk=")) g_chunk = static_cast<uint32_t>(std::atoi(v5));
        else if (const char* v6 = val("--scale=")) g_scale = static_cast<uint32_t>(std::atoi(v6));
        else if (s == "--check-turned") g_check_turned = true;
        else if (s == "--hook") g_use_hook = true;
        else if (s == "--strict-turnover") g_turn_tier0 = true;
        else if (s == "--no-holder") g_holder = false;
        else if (s == "--no-pause") g_pause_toggle = false;
        else if (s == "--no-stream") g_stream = false;
        else if (s == "--no-save") g_save = false;
    }
    g_dir = svkt_test::temp_path("stress");
    std::filesystem::create_directories(g_dir);
    svkt::Config c = svkt_test::test_config();
    c.process_name = "r5_stress";
    c.enable_server = g_stream;
    c.enable_discovery = false;
    c.bind_address = "127.0.0.1";
    c.port = 0;
    c.chunk_size = g_chunk;
    c.tiers = {{48ull * g_scale * g_chunk, svkt::Level::Detail},
               {24ull * g_scale * g_chunk, svkt::Level::Normal},
               {24ull * g_scale * g_chunk, svkt::Level::Important}};
    c.reserve_chunks = 4;
    c.max_threads = 48;
    c.max_fibers = 256;
    if (!svkt::init(c)) {
        std::fprintf(stderr, "init failed\n");
        return 2;
    }
#ifndef HEAD_COMPAT
    if (g_use_hook) g_loss_test_hook.store(&loss_hook);
#endif
    std::printf("stress: %d s, %d pure writers, %d mixed, %d fiber workers, chunk %u, nchunks %u, port %u\n", g_seconds,
                g_writers, g_mixed, g_fiber_workers, g_chunk, G()->nchunks, svkt::stats().port);
    std::fflush(stdout);
    std::vector<std::thread> ts;
    for (int i = 0; i < g_writers; ++i) ts.emplace_back(pure_writer, i);
    for (int i = 0; i < g_mixed; ++i) ts.emplace_back(mixed_writer, i);
    for (int i = 0; i < g_fiber_workers; ++i) ts.emplace_back(fiber_worker, i);
    ts.emplace_back(churn_spawner);
    if (g_holder) ts.emplace_back(holder);
    if (g_pause_toggle) ts.emplace_back(pause_toggler);
    ts.emplace_back(snapshotter);
    if (g_save) ts.emplace_back(saver);
    if (g_stream) ts.emplace_back(consumer);

    const auto t0 = Clock::now();
    auto next_cp = t0 + std::chrono::seconds(std::min(30, std::max(5, g_seconds / 4)));
    int cps = 0;
    double worst_switch_ms = 0;
    uint64_t secs_over5 = 0;
    auto next_mon = t0 + std::chrono::seconds(1);
    while (Clock::now() - t0 < std::chrono::seconds(g_seconds)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (Clock::now() >= next_mon) {
            next_mon += std::chrono::seconds(1);
            const double ms = static_cast<double>(G()->switch_max_ticks.exchange(0)) * G()->ns_per_tick / 1e6;
            worst_switch_ms = std::max(worst_switch_ms, ms);
            if (ms > 5.0) {
                ++secs_over5;
                if (secs_over5 <= 20)
                    std::printf("t=%.0fs max switch %.2f ms\n",
                                std::chrono::duration<double>(Clock::now() - t0).count(), ms);
            }
        }
        if (Clock::now() >= next_cp) {
            char nm[32];
            std::snprintf(nm, sizeof nm, "cp%d", ++cps);
            checkpoint(nm);
            next_cp = Clock::now() + std::chrono::seconds(std::min(60, std::max(5, g_seconds / 4)));
        }
    }
    g_stop = true;
    for (auto& t : ts) t.join();
    // final
    std::printf(
        "writer-measured switches %llu: >100us %llu, >1ms %llu, >1ms with on-CPU >0.2ms %llu, max wall %.2f ms, max "
        "on-CPU %.3f ms\n",
        (unsigned long long)g_sw_meas.load(), (unsigned long long)g_sw_over100us.load(),
        (unsigned long long)g_sw_over1ms.load(), (unsigned long long)g_sw_over1ms_oncpu.load(),
        g_sw_max_wall.load() / 1e6, g_sw_max_cpu.load() / 1e6);
    std::printf("control (non-switch emits) %llu: >1ms %llu, >1ms with on-CPU >0.2ms %llu, max on-CPU %.3f ms\n",
                (unsigned long long)g_bl_meas.load(), (unsigned long long)g_bl_over1ms.load(),
                (unsigned long long)g_bl_over1ms_oncpu.load(), g_bl_max_cpu.load() / 1e6);
    std::printf("worst switch per 1-s window %.2f ms, windows with a switch > 5 ms: %llu\n", worst_switch_ms,
                (unsigned long long)secs_over5);
    flush_current_thread();
    pool_check("final");
#ifndef HEAD_COMPAT
    g_loss_test_hook.store(nullptr);
#endif
    {
        uint64_t later0 = 0, later1 = 0, still = 0;
        for (const HoleRec& h : g_holes) {
            if (g_wlogs.count(h.src) &&
                std::binary_search(g_wlogs[h.src]->drops.begin(), g_wlogs[h.src]->drops.end(), h.seq))
                ++later0;
            else if (g_loss.k1[h.src].count(h.seq)) ++later1;
            else ++still;
        }
        std::printf(
            "holes re-checked at end: accounted later as dropped %llu, as lost-demote %llu, never accounted %llu\n",
            (unsigned long long)later0, (unsigned long long)later1, (unsigned long long)still);
    }
#ifdef HEAD_COMPAT
    struct {
        uint64_t switches, self_recycles, chunks_dropped, over_100us;
        double max_switch_ns;
        uint64_t lock_timeouts = 0, backoff_drops = 0, cov_unlocked = 0, events_lost_demote = 0;
        uint32_t drain_max = 0, headroom = 0;
    } sp;
    {
        const SlowPathStats h = slow_path_stats();
        sp.switches = h.switches;
        sp.self_recycles = h.self_recycles;
        sp.chunks_dropped = h.chunks_dropped;
        sp.over_100us = h.over_100us;
        sp.max_switch_ns = h.max_switch_ns;
    }
    const uint64_t meta_lost = 0, untracked = 0, parks = 0, bsleeps = 0;
#else
    const SlowPathStats sp = slow_path_stats();
    const uint64_t meta_lost = G()->fiber_meta_lost.load(), untracked = G()->untracked_fibers.load(),
                   parks = G()->mu.parks(), bsleeps = G()->mu.bulk_sleeps();
#endif
    const svkt::Stats st = svkt::stats();
    uint64_t k0 = 0, k1 = 0;
    for (auto& kv : g_loss.k0) k0 += kv.second.size();
    for (auto& kv : g_loss.k1) k1 += kv.second.size();
    std::printf(
        "RESULT fails=%llu\n turned_over_skipped=%llu snaps=%llu records=%llu ranges=%llu gaps_in_ranges=%llu "
        "missing_dropped_k0=%llu holes=%llu "
        "(lost-demote %llu) overlap=%llu tier_order_inversions=%llu base_mismatch=%llu chunks_missed=%llu\n "
        "fiber_refs=%llu "
        "fiber_orphans=%llu fibers made=%llu destroyed=%llu meta_lost=%llu untracked_now=%u\n saves=%llu save_err=%llu "
        "json=%llu "
        "conns=%llu stream_err=%llu live_dupes=%llu stream_MB=%.1f stream_writer_instants=%llu\n switches=%llu "
        "self_recycles=%llu "
        "chunks_dropped=%llu over_100us=%llu max_switch_us=%.1f lock_timeouts=%llu backoff_drops=%llu "
        "cov_unlocked=%llu "
        "lost_demote=%llu drain_max=%u headroom=%u\n loss_hook k0=%llu k1=%llu written=%llu dropped_no_chunk=%llu "
        "discarded=%llu "
        "demoted=%llu parks=%llu bulk_sleeps=%llu\n",
        (unsigned long long)g_fail.load(), (unsigned long long)g_ss.turned_over, (unsigned long long)g_ss.snaps,
        (unsigned long long)g_ss.records, (unsigned long long)g_ss.ranges, (unsigned long long)g_ss.gaps_checked,
        (unsigned long long)g_ss.missing_k0, (unsigned long long)g_ss.holes,
        (unsigned long long)g_ss.missing_k1_in_range, (unsigned long long)g_ss.overlap,
        (unsigned long long)g_ss.order_inv, (unsigned long long)g_ss.base_mismatch,
        (unsigned long long)g_ss.chunks_missed, (unsigned long long)g_ss.fiber_refs,
        (unsigned long long)g_ss.fiber_orphans, (unsigned long long)g_fiber_made.load(),
        (unsigned long long)g_fiber_destroyed.load(), (unsigned long long)meta_lost, (unsigned)untracked,
        (unsigned long long)g_saves.load(), (unsigned long long)g_save_err.load(), (unsigned long long)g_json.load(),
        (unsigned long long)g_conns.load(), (unsigned long long)g_stream_err.load(),
        (unsigned long long)g_live_dupes.load(), g_stream_bytes.load() / 1e6,
        (unsigned long long)g_stream_instants.load(), (unsigned long long)sp.switches,
        (unsigned long long)sp.self_recycles, (unsigned long long)sp.chunks_dropped, (unsigned long long)sp.over_100us,
        sp.max_switch_ns / 1000.0, (unsigned long long)sp.lock_timeouts, (unsigned long long)sp.backoff_drops,
        (unsigned long long)sp.cov_unlocked, (unsigned long long)sp.events_lost_demote, sp.drain_max, sp.headroom,
        (unsigned long long)k0, (unsigned long long)k1, (unsigned long long)st.events_written,
        (unsigned long long)st.events_dropped_no_chunk, (unsigned long long)st.events_discarded,
        (unsigned long long)st.events_demoted, (unsigned long long)parks, (unsigned long long)bsleeps);
    std::fflush(stdout);
    for (auto& s : g_fibers) s.f.reset();
    svkt::shutdown();
    return g_fail.load() ? 1 : 0;
}
