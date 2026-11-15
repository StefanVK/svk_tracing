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
// same way, so no tier has a silent hole in the middle of its retained range.
//
// The result is ordered for emission: oldest tier first (FIFO oldest -> newest, then the
// tier's demotion chunk), then tier 0, then the threads' current chunks.
#pragma once

#include "clock.hpp"
#include "core.hpp"

#include <cstdint>
#include <vector>

namespace svkt::detail {

struct SnapChunk {
    uint8_t tier = 0;
    uint8_t source = 0;        // 0 = thread's current chunk, 1 = tier FIFO, 2 = tier demotion chunk
    uint64_t owner_track = 0;  // source thread for records without HAS_SRC (tier-0 chunks)
    std::vector<uint8_t> bytes;  // records (deduplicated), decodable with rec::decode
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
    std::vector<SnapChunk> chunks;          // emission order (see above)
    std::vector<OpenZoneInfo> open_zones;   // grouped per track, outermost first
    std::vector<CoverageInfo> coverage;
    std::vector<clk::Sample> clocks;        // retained clock log + a fresh sample
    uint64_t records = 0;
    uint64_t duplicates = 0;
    uint64_t chunks_missed = 0;  // chunks recycled between listing and pinning (data moved on)
    uint64_t records_aged = 0;   // copied records dropped to keep each tier contiguous (see take_snapshot)
};

// Returns false if the library was never initialized.
bool take_snapshot(Snapshot& out);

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
