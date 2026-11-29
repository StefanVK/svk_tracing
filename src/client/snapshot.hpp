// Snapshot of all retained trace data (DESIGN 1.1 save(), 1.7 history on connect).
//
// take_snapshot() copies every retained chunk (pinning one chunk at a time under the pool
// lock, copying without it), the open-zone stacks of all threads and fibers, tier coverage
// bookkeeping and the clock log. Application threads are only ever blocked for the O(1) pin
// critical sections and the O(chunks in one tier) FIFO listings.
//
// Loss/duplication-free under concurrent recording and demotion: records only ever move
// "forward" (thread's writing chunk -> tier-0 FIFO -> tier-1 demotion chunk -> tier-1 FIFO ->
// tier-2 ...), and the snapshot visits the sources in exactly that order, listing each source
// just before copying it (tier k's FIFO and demotion chunk in one consistent cut, see
// take_snapshot). A record that moves while the snapshot runs is therefore seen at least
// once; repeats are removed by (source thread, seq) deduplication. Records created after the
// snapshot passed their source are not included (the snapshot is "as of" roughly its start).
//
// A chunk recycled between listing and copying loses its records below the next tier's
// min_level; the chunks of its tier copied before it (older) are then aged in the snapshot the
// same way (so is a thread's writing-chunk copy whose chunk left tier 0 before tier 0's FIFO was
// listed), so no tier has a silent hole in the middle of its retained range. At tier k >= 1's cut,
// copies whose source left tier k-1 by the cut are dropped and taken again where the records are
// now (see take_snapshot and DESIGN 1.5 for the exact rules).
//
// The result is ordered for emission: oldest tier first (FIFO oldest -> newest, then the
// tier's demotion chunk), then tier 0, then the threads' current chunks.
#pragma once

#include "clock.hpp"
#include "core.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

namespace svkt::detail {

// Allocator of the snapshot chunk buffers. A snapshot holds a copy of all retained trace data
// (tens to hundreds of MiB) in buffers of up to one chunk (32 KiB by default). glibc keeps freed
// blocks of that size in its arenas (below the dynamic mmap threshold, which grows to 32 MiB after
// the first large free), so every save / history stream would leave the process with that much
// more resident memory. malloc_trim() would return it, but it walks all arenas holding their locks
// for milliseconds and would stall application mallocs. On POSIX, buffers of kPageMin bytes or
// more are therefore mapped from the OS directly and unmapped when freed (save / streaming threads
// only; never an application thread), exactly round_up(bytes, page) of them: no in-band header (a
// header would push every full 32 KiB chunk copy into a ninth page, +12.5% resident memory). If
// mapping fails (e.g. vm.max_map_count) they fall back to an aligned operator new that returns a
// pointer 64 bytes past a 128-byte boundary, which a mapping (page-aligned) never is: deallocate()
// tells the two apart by the address alone. Smaller buffers, and all buffers on Windows (whose heap
// decommits large free ranges itself), use operator new.
void* snap_alloc_pages(size_t bytes) noexcept;  // platform pages, nullptr on failure
void snap_free_pages(void* p, size_t bytes) noexcept;

template <class T>
struct SnapAllocator {
    using value_type = T;
#if defined(_WIN32)
    static constexpr size_t kPageMin = ~size_t{0};
#else
    static constexpr size_t kPageMin = 16 * 1024;
#endif
    static constexpr size_t kFallbackAlign = 128;  // fallback block alignment
    static constexpr size_t kFallbackOffset = 64;  // fallback pointer = block + 64 (never page-aligned)

    SnapAllocator() noexcept = default;
    template <class U>
    SnapAllocator(const SnapAllocator<U>&) noexcept {}

    static bool paged(size_t bytes) noexcept { return bytes >= kPageMin && bytes <= (~size_t{0} >> 2); }
    // Fallback of a page-sized request when mapping fails (public for tests).
    static T* allocate_fallback(size_t bytes) {
        unsigned char* base =
            static_cast<unsigned char*>(::operator new(bytes + kFallbackOffset, std::align_val_t{kFallbackAlign}));
        return reinterpret_cast<T*>(base + kFallbackOffset);
    }
    static bool is_fallback(const T* p) noexcept {
        return (reinterpret_cast<uintptr_t>(p) & (kFallbackAlign - 1)) == kFallbackOffset;
    }

    T* allocate(size_t n) {
        const size_t bytes = n * sizeof(T);
        if (!paged(bytes)) return static_cast<T*>(::operator new(bytes));
        if (void* p = snap_alloc_pages(bytes)) return static_cast<T*>(p);
        return allocate_fallback(bytes);
    }
    void deallocate(T* p, size_t n) noexcept {
        const size_t bytes = n * sizeof(T);
        if (!paged(bytes)) {
            ::operator delete(p);
            return;
        }
        if (is_fallback(p))
            ::operator delete(reinterpret_cast<unsigned char*>(p) - kFallbackOffset, std::align_val_t{kFallbackAlign});
        else snap_free_pages(p, bytes);
    }
    template <class U>
    bool operator==(const SnapAllocator<U>&) const noexcept {
        return true;
    }
    template <class U>
    bool operator!=(const SnapAllocator<U>&) const noexcept {
        return false;
    }
};
using SnapBytes = std::vector<uint8_t, SnapAllocator<uint8_t>>;

struct SnapChunk {
    uint8_t tier = 0;
    uint8_t source = 0;        // 0 = thread's current chunk, 1 = tier FIFO, 2 = tier demotion chunk
    uint64_t owner_track = 0;  // source thread for records without HAS_SRC (tier-0 chunks)
    SnapBytes bytes;           // records (deduplicated), decodable with rec::decode
};

struct CoverageInfo {
    uint64_t src = 0;
    uint8_t tier = 0;
    uint8_t min_level = 0;
    uint64_t t_first = 0;
    uint64_t t_last = 0;
    uint64_t discarded = 0;
};

struct Snapshot {
    std::vector<SnapChunk> chunks;         // emission order (see above)
    std::vector<OpenZoneInfo> open_zones;  // grouped per track, outermost first
    std::vector<CoverageInfo> coverage;
    std::vector<clk::Sample> clocks;  // retained clock log + a fresh sample
    // Fiber metadata (DESIGN 1.8), both sorted by track. fibers_at_start: entries alive before the
    // chunk copies (step 1). fibers: alive and ended-not-yet-reused entries after the copies (step 3b);
    // a fiber referenced by the snapshot is alive iff listed alive here (Busy reads count as alive), or,
    // while untracked_fibers != 0, possibly if its track has no slot. Memory: <= 2 x alive x ~88 B.
    std::vector<FiberMetaRead> fibers_at_start;
    std::vector<FiberMetaRead> fibers;
    uint32_t untracked_fibers = 0;
    uint64_t records = 0;
    uint64_t duplicates = 0;
    uint64_t chunks_missed = 0;  // chunks recycled between listing and pinning (data moved on)
    uint64_t records_aged = 0;   // copied records aged out to keep each tier contiguous (see take_snapshot;
                                 // not the copies dropped as stale, whose records are taken again)
};

// Returns false if the library was never initialized.
bool take_snapshot(Snapshot& out);

// Test hook: when set, take_snapshot() calls it once after all chunks were copied and before the
// fiber table is read (step 3b) and the tier coverage is computed (tests use it to run demotion or
// fiber churn at exactly that point). nullptr normally.
inline std::atomic<void (*)()> g_snapshot_test_hook{nullptr};
// Test hook: called once after the threads' writing chunks were copied and before tier 0's FIFO is
// listed (tests use it to close and recycle a copied writing chunk at exactly that point).
inline std::atomic<void (*)()> g_snapshot_writing_test_hook{nullptr};
// Test hook: called once per tier k after its FIFO was listed (for k >= 1: the cut, see
// take_snapshot), its gap_seq read and (k >= 1) D(k) copied, before the listed chunks are copied
// (tests use it to recycle a listed chunk so that its copy fails).
inline std::atomic<void (*)(uint32_t tier)> g_snapshot_listed_test_hook{nullptr};
// Test hook: called once per tier k >= 1 right before the hold of tiers[k].mu that makes tier k's
// cut, after every copy from tier k-1 (tests use it to move or recycle copied chunks at exactly
// that point).
inline std::atomic<void (*)(uint32_t tier)> g_snapshot_cut_test_hook{nullptr};
// Test hook: called while the tier coverage is computed, for each source thread `src` and tier k >= 1
// whose slot reports discarded records, between the load of that count and the loads of the
// discarded time range (tests use it to reset or update the slot's TierCov at exactly that point).
inline std::atomic<void (*)(uint64_t src, uint32_t tier)> g_snapshot_coverage_test_hook{nullptr};

// ---------------------------------------------------------------------------------------
// Building blocks for live streaming (used by take_snapshot as well)
// ---------------------------------------------------------------------------------------
// A chunk identity: index + generation. The generation changes whenever the chunk is recycled
// (its old content is gone); a chunk moved whole to the next tier keeps idx, generation, bytes
// and owner, only ChunkInfo::tier/close_seq change.
//
// Suggested streaming loop (per connection):
//  * cursor per source thread: last streamed seq (rec::View::src/seq; seq is 40 bits, compare
//    modulo 2^40); per (idx, gen): bytes already streamed.
//  * each pass: list_writing() and copy_chunk(ref, streamed_offset) for the new bytes; for
//    chunks closed since the last pass, list_fifo() of tier 0 (newest at the end, compare
//    ChunkInfo::close_seq) and copy their remaining bytes; records with seq <= cursor are skipped.
//  * a chunk whose generation changed before it was fully streamed was recycled: its demoted
//    records are found in the lower tiers (list_fifo(k >= 1) / demo_chunk()) by
//    (src, seq > cursor); the remaining seq gap is reported with WireEncoder::dropped() using the
//    time range of the neighbouring records.
struct ChunkRef {
    uint32_t idx;
    uint32_t gen;
};
// Current (writing) chunks of all threads.
std::vector<ChunkRef> list_writing(Global& g);
// Pool lock held: slot i's current chunk if it is still that thread's writing chunk (validated
// against the chunk header: state Writing, owner_track == the slot's track), else kNone. *gen gets
// its generation, *owner (if non-null) its owner track.
uint32_t writing_chunk_locked(const Global& g, uint32_t i, uint32_t* gen, uint64_t* owner) noexcept;
// FIFO of `tier`, oldest first (listed in bounded batches; never holds the pool lock long).
// demo (optional) receives the tier's demotion chunk ({kNone, 0} if none) as of the end of the
// listing, read in the same pool-lock hold as its last batch. `urgent`: take the pool lock like an
// application thread instead of the polite bulk path (for callers holding a tier mutex, which the
// service thread may be waiting for; batches stay bounded either way).
std::vector<ChunkRef> list_fifo(Global& g, uint32_t tier, ChunkRef* demo = nullptr, bool urgent = false);
// The open demotion chunk of `tier` (>= 1), if any.
bool demo_chunk(Global& g, uint32_t tier, ChunkRef& out);
// Pins the chunk, copies its bytes [from, committed) into dst (capacity >= chunk_size), unpins.
// Returns the number of bytes copied, or kNone if the chunk was recycled (generation changed).
uint32_t copy_chunk(Global& g, const ChunkRef& ref, uint32_t from, uint8_t* dst, ChunkInfo* info = nullptr);

// Iterates all records of a snapshot in emission order: fn(const rec::View&).
template <class Fn>
void for_each_record(const Snapshot& s, Fn&& fn) {
    rec::View v;
    for (const SnapChunk& c : s.chunks) {
        const uint8_t* p = c.bytes.data();
        const size_t n = c.bytes.size();
        for (size_t off = 0; off < n;) {
            if (!rec::decode(p + off, n - off, c.owner_track, v)) break;
            off += v.size;
            fn(static_cast<const rec::View&>(v));
        }
    }
}

}  // namespace svkt::detail
