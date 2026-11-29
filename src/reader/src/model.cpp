#include "model_internal.hpp"

#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <queue>
#include <utility>
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <xmmintrin.h>
#endif

namespace svkt::reader {

// ---------------------------------------------------------------------------------------------------------------
// FlowChainMap / FlowPointStore
// ---------------------------------------------------------------------------------------------------------------
// Rehashes the shard into the smallest power of two >= min_slots (also to shrink it).
void FlowChainMap::grow(Shard& s, size_t min_slots) {
    size_t n = 4;  // (1024 shards: a small trace spreads its few ids over all of them)
    while (n < min_slots) n *= 2;
    std::vector<Slot> old = std::move(s.slots);
    s.slots.assign(n, Slot{});
    for (const Slot& sl : old)
        if (sl.used) s.slots[probe(s, sl.key, hash(sl.key))] = sl;
    bytes_ = bytes_ - std::min(bytes_, old.capacity() * sizeof(Slot)) + s.slots.capacity() * sizeof(Slot);
}

bool FlowChainMap::erase(uint64_t id) {
    if (shards_.empty()) return false;
    const uint64_t h = hash(id);
    Shard& s = shards_[h >> (64 - kShardBits)];
    if (s.slots.empty()) return false;
    const size_t mask = s.slots.size() - 1;
    size_t i = probe(s, id, h);
    if (!s.slots[i].used) return false;
    // Backward-shift deletion: move later members of the probe run into the hole unless their home lies in the
    // cyclic range (hole, their position], so that every remaining key stays reachable from its home slot.
    for (size_t j = (i + 1) & mask; s.slots[j].used; j = (j + 1) & mask) {
        const size_t k = size_t(hash(s.slots[j].key)) & mask;
        const bool stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
        if (stays) continue;
        s.slots[i] = s.slots[j];
        i = j;
    }
    s.slots[i] = Slot{};
    --s.size;
    --size_;
    // A shard under an eighth full halves (a lowered budget must not keep the table of the peak).
    if (s.slots.size() > 4 && s.size * 8 < s.slots.size()) grow(s, s.slots.size() / 2);
    return true;
}

uint32_t FlowPointStore::add(const FlowPointData& fp) {
    // Freed slots first (memory stays at the most points held at once), then the block being filled.
    while (!open_.empty()) {
        const uint32_t b = open_.back();
        Block& blk = blocks_[b];
        if (!blk.p || blk.free_head == kNone) {
            blk.listed = false;
            open_.pop_back();
            continue;
        }
        const uint32_t slot = blk.free_head;
        blk.free_head = blk.p[slot].next;
        blk.p[slot] = fp;
        blk.p[slot].dead = 0;
        ++blk.live;
        ++live_;
        return b << kSlotBits | slot;
    }
    if (tail_ == kNone || blocks_[tail_].used == kBlockPoints) {
        uint32_t b;
        if (!empty_.empty()) {
            b = empty_.back();
            empty_.pop_back();
        } else {
            if (blocks_.size() >= kMaxBlocks) return kNone;
            b = static_cast<uint32_t>(blocks_.size());
            blocks_.emplace_back();
        }
        Block& blk = blocks_[b];
        blk.p.reset();
        blk.cap = 0;
        blk.used = 0;
        blk.live = 0;
        blk.free_head = kNone;
        tail_ = b;
    }
    Block& blk = blocks_[tail_];
    if (blk.used == blk.cap) {
        // The block being filled grows geometrically (a small trace must not hold 1 MiB of points it cannot free:
        // a block is released only when all its points are gone). Handles are indices: nothing refers to the array.
        const uint32_t cap = std::min(kBlockPoints, std::max<uint32_t>(64, blk.cap * 2));
        std::unique_ptr<FlowPointData[]> p(new FlowPointData[cap]);
        for (uint32_t i = 0; i < blk.used; ++i) p[i] = blk.p[i];
        blk.p = std::move(p);
        allocated_ += cap - blk.cap;
        blk.cap = cap;
    }
    const uint32_t slot = blk.used++;
    blk.p[slot] = fp;
    blk.p[slot].dead = 0;
    ++blk.live;
    ++live_;
    return tail_ << kSlotBits | slot;
}

void FlowPointStore::free(uint32_t h) {
    const uint32_t b = h >> kSlotBits, slot = h & kSlotMask;
    Block& blk = blocks_[b];
    FlowPointData& p = blk.p[slot];
    p.dead = 1;
    p.next = blk.free_head;
    blk.free_head = slot;
    --blk.live;
    --live_;
    if (blk.live == 0) {  // release the block (its stale open_ entry is skipped by add)
        blk.p.reset();
        allocated_ -= blk.cap;
        blk.cap = 0;
        blk.used = 0;
        blk.free_head = kNone;
        if (tail_ == b) tail_ = kNone;
        empty_.push_back(b);
    } else if (!blk.listed) {
        blk.listed = true;
        open_.push_back(b);
    }
}

uint64_t fnv1a(const void* p, size_t n, uint64_t h) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}

// ---------------------------------------------------------------------------------------------------------------
// StringTable
// ---------------------------------------------------------------------------------------------------------------
StringTable::StringTable() {
    texts_.emplace_back();  // id 0 = ""
    canon_.push_back(0);
    placeholder_.push_back(0);
    map_.emplace(std::string_view(texts_.front()), 0u);
}

uint32_t StringTable::intern(std::string_view s) {
    auto it = map_.find(s);
    if (it != map_.end()) return it->second;
    uint32_t id = static_cast<uint32_t>(texts_.size());
    texts_.emplace_back(s);
    canon_.push_back(id);
    placeholder_.push_back(0);
    map_.emplace(std::string_view(texts_.back()), id);
    bytes_ += s.size() + sizeof(std::string) + 48;
    return id;
}

uint32_t StringTable::add_placeholder(std::string_view s) {
    uint32_t id = static_cast<uint32_t>(texts_.size());
    texts_.emplace_back(s);
    canon_.push_back(id);
    placeholder_.push_back(1);
    bytes_ += s.size() + sizeof(std::string) + 8;
    return id;
}

uint32_t StringTable::defined_empty() {
    if (empty_id_ == 0) {
        empty_id_ = static_cast<uint32_t>(texts_.size());
        texts_.emplace_back();
        canon_.push_back(0);  // aggregates with every other empty name
        placeholder_.push_back(0);
        bytes_ += sizeof(std::string) + 8;
    }
    return empty_id_;
}

void StringTable::redefine(uint32_t id, std::string_view s) {
    if (id >= texts_.size() || !placeholder_[id]) return;  // only placeholders may change (never mapped ones)
    texts_[id].assign(s.data(), s.size());
    placeholder_[id] = 0;
    auto it = map_.find(std::string_view(texts_[id]));
    if (it != map_.end()) {
        canon_[id] = it->second;
    } else {
        map_.emplace(std::string_view(texts_[id]), id);
        canon_[id] = id;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Misc helpers
// ---------------------------------------------------------------------------------------------------------------
std::string Stream::display_name() const {
    char buf[64];
    std::snprintf(buf, sizeof(buf), " (%u)", info.pid);
    std::string n = info.process_name.empty() ? std::string("<unknown process>") : info.process_name;
    return n + buf;
}

std::string format_arg_value(const Arg& a) {
    char buf[64];
    switch (a.type) {
        case proto::ArgType::I64: std::snprintf(buf, sizeof(buf), "%" PRId64, a.i); return buf;
        case proto::ArgType::U64: std::snprintf(buf, sizeof(buf), "%" PRIu64, a.u); return buf;
        case proto::ArgType::F64: std::snprintf(buf, sizeof(buf), "%.17g", a.f); return buf;
        case proto::ArgType::Bool: return a.b ? "true" : "false";
        case proto::ArgType::StrInline:
        case proto::ArgType::StrId: return std::string(a.s);
    }
    return {};
}

// ---------------------------------------------------------------------------------------------------------------
// TraceModel basics
// ---------------------------------------------------------------------------------------------------------------
TraceModel::TraceModel(ModelOptions opt) : opt_(opt) {
    if (opt_.dedupe_tolerance_ns < 0) opt_.dedupe_tolerance_ns = 0;
    if (opt_.max_depth == 0) opt_.max_depth = 1;
    if (opt_.max_depth > 4096) opt_.max_depth = 4096;
    if (opt_.max_overflow_lanes == 0) opt_.max_overflow_lanes = 1;
    LocInfo none;
    none.defined = true;
    locs_.push_back(none);  // loc index 0 = "no location"
}

TraceModel::~TraceModel() {
    for (auto& s : sources_)
        if (s->conn) s->conn->stop(true);
}

void TraceModel::clear() {
    for (auto& s : sources_)
        if (s->conn) s->conn->stop(true);
    sources_.clear();
    sources_info_.clear();
    streams_.clear();
    stream_by_instance_.clear();
    tracks_.clear();
    flows_.clear();
    flow_map_.reset();
    dirty_tracks_.clear();
    strings_ = StringTable();
    locs_.resize(1);
    loc_by_key_.clear();
    log_.clear();
    next_budget_check_ns_ = 0;
    budget_stuck_usage_ = 0;
    evict_unfinished_ = false;
    cached_memory_ = 0;
    track_mem_.clear();
    track_mem_sum_ = 0;
    mem_stale_list_.clear();
    mem_check_next_ = 0;
    tracks_retired_ = 0;
    ++track_reuse_gen_;
    retired_any_ = false;
    lanes_total_ = 0;
    lane_zones_ = 0;
    ++flow_generation_;  // flow point indices are invalid now
    ++data_generation_;
}

void TraceModel::log(std::string line) {
    if (log_.size() > 2000) log_.erase(log_.begin(), log_.begin() + 1000);
    log_.push_back(std::move(line));
}

std::vector<std::string> TraceModel::take_log() { return std::exchange(log_, {}); }

uint32_t TraceModel::new_stream() {
    auto s = std::make_unique<Stream>();
    s->index = static_cast<uint32_t>(streams_.size());
    s->pages_.resize(1);  // page 0 reserved: payload ref 0 = none
    streams_.push_back(std::move(s));
    return streams_.back()->index;
}

uint32_t TraceModel::get_track(uint32_t stream, uint64_t track_id, int kind_hint) {
    Stream& s = stream_mut(stream);
    auto it = s.track_by_id_.find(track_id);
    if (it != s.track_by_id_.end()) {
        touch(*tracks_[it->second]);
        return it->second;
    }
    std::vector<uint32_t>* free = kind_hint == static_cast<int>(proto::TrackKind::Fiber)   ? &s.free_fibers_
                                  : kind_hint == static_cast<int>(proto::TrackKind::Async) ? &s.free_async_
                                                                                           : nullptr;
    uint32_t index;
    if (free && !free->empty()) {
        // A retired fiber's slot (same stream, same kind): its index keeps its place in the stream's list.
        index = free->back();
        free->pop_back();
        *tracks_[index] = Track();
        ++track_reuse_gen_;
    } else {
        index = static_cast<uint32_t>(tracks_.size());
        tracks_.push_back(std::make_unique<Track>());
        track_mem_.push_back(0);
        s.tracks_.push_back(index);
    }
    Track& t = *tracks_[index];
    t.index = index;
    t.stream = stream;
    t.id = track_id;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "track 0x%" PRIx64, track_id);
    t.name = buf;
    s.track_by_id_.emplace(track_id, index);
    touch(t);
    return index;
}

bool TraceModel::retirable(const Track& t) {
    return t.is_fiber() && t.ended && !t.retired_ && t.series_refs_ == 0 && holds_nothing(t);
}

int64_t TraceModel::retire_time(const Track& t) {
    if (t.t_end != kTimeMax) return t.t_end;
    if (t.last_ != kTimeMin) return t.last_;
    if (t.t_create != kTimeMin) return t.t_create;
    return kTimeMax;
}

void TraceModel::retire(Track& t) {
    Stream& s = *streams_[t.stream];
    if (auto it = s.track_by_id_.find(t.id); it != s.track_by_id_.end() && it->second == t.index)
        s.track_by_id_.erase(it);
    t.lanes_ = {};
    t.overflow_ = {};
    t.open_ = {};
    t.open_raw_ = {};
    t.instants_ = {};
    t.flow_index_ = {};
    t.slice_index_ = {};
    t.tiers_ = {};
    t.dropped_ = {};
    t.dropped_pending_ = {};
    t.overflow_pending_ = {};
    t.retired_ = true;
    (t.is_async() ? s.free_async_ : s.free_fibers_).push_back(t.index);
    mark_mem_stale(t);
    ++tracks_retired_;
    retired_any_ = true;
}

size_t TraceModel::retired_slots() const {
    size_t n = 0;
    for (const auto& sp : streams_) n += sp->free_fibers_.size() + sp->free_async_.size();
    return n;
}

const Track* TraceModel::find_track(uint32_t stream, uint64_t track_id) const {
    if (stream >= streams_.size()) return nullptr;
    const Stream& s = *streams_[stream];
    auto it = s.track_by_id_.find(track_id);
    return it == s.track_by_id_.end() ? nullptr : tracks_[it->second].get();
}

uint32_t TraceModel::intern_loc(const LocInfo& li) {
    char key[32];
    uint32_t parts[5] = {strings_.canonical(li.name), strings_.canonical(li.function), strings_.canonical(li.file),
                         li.line, li.color};
    std::memcpy(key, parts, sizeof(parts));
    key[20] = static_cast<char>(li.level);
    std::string k(key, 21);
    auto it = loc_by_key_.find(k);
    if (it != loc_by_key_.end()) return it->second;
    uint32_t idx = static_cast<uint32_t>(locs_.size());
    locs_.push_back(li);
    loc_by_key_.emplace(std::move(k), idx);
    return idx;
}

// ---------------------------------------------------------------------------------------------------------------
// Payload arena (per stream, refcounted pages so evicted data frees its payload memory)
// ---------------------------------------------------------------------------------------------------------------
uint32_t TraceModel::alloc_payload(Stream& s, const uint8_t* data, size_t n, bool survives) {
    if (n + 4 > kPageSize) return 0;
    // Two pages are filled at a time: one for payloads that low eviction steps keep (instants, zones and messages at
    // or above the level threshold) and one for the rest. Each class then dies roughly in time order, at its own
    // horizon; mixed on one page, a few survivors kept almost every page alive (compact_payloads had to move them,
    // a pass over every payload of the stream).
    uint32_t& cur = survives ? s.cur_page_keep_ : s.cur_page_;
    // Pages grow geometrically from kFirstPageSize to kPageSize: a stream with a handful of payloads (a short
    // capture, or one of very many streams a hostile source opens with Hellos) must not commit 256 KiB each.
    constexpr uint32_t kFirstPageSize = 1024;
    auto open_new_page = [&]() -> bool {
        uint32_t idx;
        if (!s.free_pages_.empty()) {
            idx = s.free_pages_.back();
            s.free_pages_.pop_back();
        } else {
            if (s.pages_.size() > kMaxPages) return false;
            idx = static_cast<uint32_t>(s.pages_.size());
            s.pages_.emplace_back();
        }
        uint32_t cap = s.next_page_cap_ ? s.next_page_cap_ : kFirstPageSize;
        while (cap < n + 4) cap *= 2;  // n + 4 <= kPageSize, a power of two
        s.next_page_cap_ = std::min(kPageSize, cap * 2);
        Stream::Page& p = s.pages_[idx];
        p.data.reset(new uint8_t[cap]);
        p.cap = cap;
        p.used = 0;
        p.refs = 0;
        p.live = 0;
        s.arena_bytes_ += cap;
        // The previous current page may already be unreferenced (everything on it was evicted/dropped).
        if (cur != 0) {
            Stream::Page& old = s.pages_[cur];
            if (old.refs == 0 && old.data) {
                old.data.reset();
                s.arena_bytes_ -= old.cap;
                s.free_pages_.push_back(cur);
            }
        }
        cur = idx;
        return true;
    };
    if (cur == 0 || s.pages_[cur].used + n + 4 > s.pages_[cur].cap) {
        if (!open_new_page()) {
            if (!compacting_) {  // (a move of compact_payloads that finds no page drops nothing)
                if (!s.arena_full_logged_) {
                    s.arena_full_logged_ = true;
                    log("memory: the payload arena of a stream is full (" + std::to_string(kMaxPages) +
                        " pages); args, flows and message text of new data are dropped");
                }
                ++s.payloads_dropped_;
            }
            return 0;
        }
    }
    Stream::Page& p = s.pages_[cur];
    uint32_t off = p.used;
    uint32_t len = static_cast<uint32_t>(n);
    std::memcpy(p.data.get() + off, &len, 4);
    if (n) std::memcpy(p.data.get() + off + 4, data, n);
    p.used += static_cast<uint32_t>(n + 4);
    p.live += static_cast<uint32_t>(n + 4);
    s.arena_live_ += n + 4;
    ++p.refs;
    return (cur << kPageBits) | off;
}

void TraceModel::release_payload(Stream& s, uint32_t ref) {
    if (ref == 0) return;
    uint32_t page = ref >> kPageBits, off = ref & (kPageSize - 1);
    if (page == 0 || page >= s.pages_.size()) return;
    Stream::Page& p = s.pages_[page];
    if (!p.data || p.refs == 0) return;
    uint32_t n = 0;
    if (off + 4 <= p.used) std::memcpy(&n, p.data.get() + off, 4);
    const uint32_t bytes = std::min(p.live, n + 4);
    p.live -= bytes;
    s.arena_live_ -= std::min<size_t>(s.arena_live_, bytes);
    if (--p.refs == 0) {
        s.arena_live_ -= std::min<size_t>(s.arena_live_, p.live);  // 0 unless a ref was released twice
        p.live = 0;
        if (page != s.cur_page_ && page != s.cur_page_keep_) {
            p.data.reset();
            s.arena_bytes_ -= p.cap;
            s.free_pages_.push_back(page);
        }
    }
}

const uint8_t* TraceModel::payload_ptr(const Stream& s, uint32_t ref, size_t* len) const {
    if (ref == 0) return nullptr;
    uint32_t page = ref >> kPageBits, off = ref & (kPageSize - 1);
    if (page == 0 || page >= s.pages_.size()) return nullptr;
    const Stream::Page& p = s.pages_[page];
    if (!p.data || off + 4 > p.used) return nullptr;
    uint32_t n = 0;
    std::memcpy(&n, p.data.get() + off, 4);
    if (off + 4 + n > p.used) return nullptr;
    *len = n;
    return p.data.get() + off + 4;
}

Payload TraceModel::payload(uint32_t stream, uint32_t ref) const {
    Payload out;
    if (stream >= streams_.size()) return out;
    size_t n = 0;
    const uint8_t* p = payload_ptr(*streams_[stream], ref, &n);
    if (!p) return out;
    proto::Reader r(p, n);
    uint8_t nf = r.u8();
    for (unsigned i = 0; i < nf && r.ok(); ++i) {
        uint8_t ph = r.u8();
        uint64_t id = r.u64();
        if (r.ok()) out.flows.emplace_back(ph, id);
    }
    for_each_arg(stream, ref, [&](const Arg& a) {
        out.args.push_back(a);
        return true;
    });
    return out;
}

std::string_view TraceModel::message_text(uint32_t stream, const LogMessage& m) const {
    if (stream >= streams_.size()) return {};
    size_t n = 0;
    const uint8_t* p = payload_ptr(*streams_[stream], m.payload, &n);
    if (!p) return {};
    return std::string_view(reinterpret_cast<const char*>(p), n);
}

std::string_view TraceModel::zone_name(const Zone& z) const {
    if (z.flags & zflags::FiberSlice) {
        if (z.name) return strings_.text(z.name);
        return z.loc < tracks_.size() ? std::string_view(tracks_[z.loc]->name) : std::string_view("fiber");
    }
    if (z.name) return strings_.text(z.name);
    return strings_.text(loc(z.loc).name);
}

uint32_t TraceModel::zone_name_id(const Zone& z) const {
    if (z.name) return strings_.canonical(z.name);
    if (z.flags & zflags::FiberSlice) return 0;
    return strings_.canonical(loc(z.loc).name);
}

uint32_t TraceModel::zone_color(const Zone& z) const {
    if (!(z.flags & zflags::FiberSlice) && z.loc < locs_.size() && locs_[z.loc].color)
        return locs_[z.loc].color & 0xFFFFFF;
    std::string_view n = zone_name(z);
    // Drawing asks for every visible zone's colour each frame and names can be 64 KiB long: hash a bounded prefix
    // (and the length) of long names.
    constexpr size_t kMaxHashed = 256;
    uint64_t h = fnv1a(n.data(), std::min(n.size(), kMaxHashed));
    if (n.size() > kMaxHashed) {
        const uint64_t len = n.size();
        h = fnv1a(&len, sizeof(len), h);
    }
    // Map the hash to a pleasant, reasonably saturated colour (HSV with fixed s/v).
    double hue = double(h % 360);
    double s = 0.55 + double((h >> 16) % 20) / 100.0, v = 0.80 + double((h >> 24) % 15) / 100.0;
    double c = v * s, hp = hue / 60.0;
    double x = c * (1 - std::abs(std::fmod(hp, 2.0) - 1));
    double r = 0, g = 0, b = 0;
    if (hp < 1) r = c, g = x;
    else if (hp < 2) r = x, g = c;
    else if (hp < 3) g = c, b = x;
    else if (hp < 4) g = x, b = c;
    else if (hp < 5) r = x, b = c;
    else r = c, b = x;
    double m = v - c;
    auto to8 = [](double f) { return static_cast<uint32_t>(std::clamp(f, 0.0, 1.0) * 255.0 + 0.5); };
    return (to8(r + m) << 16) | (to8(g + m) << 8) | to8(b + m);
}

// ---------------------------------------------------------------------------------------------------------------
// Sources
// ---------------------------------------------------------------------------------------------------------------
SourceId TraceModel::add_connection(std::shared_ptr<Connection> c) {
    auto s = std::make_unique<Source>();
    s->id = static_cast<SourceId>(sources_.size());
    s->kind = SourceKind::Live;
    s->conn = std::move(c);
    SourceInfo info;
    info.id = s->id;
    info.kind = SourceKind::Live;
    info.name = s->conn->endpoint();
    info.connection = s->conn;
    sources_.push_back(std::move(s));
    sources_info_.push_back(std::move(info));
    return sources_.back()->id;
}

SourceId TraceModel::add_file(const std::string& path, std::string* error) {
    auto fr = std::make_unique<FileReader>();
    if (!fr->open(path)) {
        if (error) *error = fr->error();
        return kNone;
    }
    auto s = std::make_unique<Source>();
    s->id = static_cast<SourceId>(sources_.size());
    s->kind = SourceKind::File;
    SourceInfo info;
    info.id = s->id;
    info.kind = SourceKind::File;
    info.name = path;
    info.total_bytes = fr->file_size();
    s->file = std::move(fr);
    sources_.push_back(std::move(s));
    sources_info_.push_back(std::move(info));
    return sources_.back()->id;
}

SourceId TraceModel::add_file_image(std::vector<uint8_t> bytes, const std::string& name, std::string* error) {
    auto fr = std::make_unique<FileReader>();
    if (!fr->open_memory(bytes)) {
        if (error) *error = fr->error();
        return kNone;
    }
    auto s = std::make_unique<Source>();
    s->id = static_cast<SourceId>(sources_.size());
    s->kind = SourceKind::File;
    SourceInfo info;
    info.id = s->id;
    info.kind = SourceKind::File;
    info.name = name;
    info.total_bytes = fr->file_size();
    s->file = std::move(fr);
    sources_.push_back(std::move(s));
    sources_info_.push_back(std::move(info));
    return sources_.back()->id;
}

bool TraceModel::load_file(const std::string& path, std::string* error) {
    SourceId id = add_file(path, error);
    if (id == kNone) return false;
    while (!sources_[id]->done) ingest(IngestBudget{1e9, ~0ull});
    ingest(IngestBudget{1e9, ~0ull});  // final merge / alignment pass
    const SourceInfo& si = sources_info_[id];
    if (!si.error.empty() && error) *error = si.error;
    return true;
}

SourceId TraceModel::add_manual_source(const std::string& name) {
    auto s = std::make_unique<Source>();
    s->id = static_cast<SourceId>(sources_.size());
    s->kind = SourceKind::Manual;
    SourceInfo info;
    info.id = s->id;
    info.kind = SourceKind::Manual;
    info.name = name;
    sources_.push_back(std::move(s));
    sources_info_.push_back(std::move(info));
    return sources_.back()->id;
}

void TraceModel::feed(SourceId src, uint32_t stream_id, const uint8_t* data, size_t n) {
    if (src >= sources_.size() || sources_[src]->kind != SourceKind::Manual || n == 0) return;
    sources_[src]->manual.emplace_back(stream_id, std::vector<uint8_t>(data, data + n));
}

void TraceModel::end_manual_source(SourceId src) {
    if (src < sources_.size() && sources_[src]->kind == SourceKind::Manual) sources_[src]->manual_ended = true;
}

void TraceModel::close_source(SourceId src) {
    if (src >= sources_.size()) return;
    Source& s = *sources_[src];
    if (s.conn) s.conn->stop(true);  // remaining queued batches are still ingested
    if (s.file) {
        s.file->close();
        if (!s.done) finish_source(s);
    }
    if (s.kind == SourceKind::Manual) s.manual_ended = true;
}

void TraceModel::finish_source(Source& src, IngestStats* st) {
    if (src.done) return;
    IngestStats drain_stats;
    for (auto& [sid, sess] : src.sessions) {
        sess->st = st ? st : &drain_stats;
        sess->drain_deferred(true);  // nothing more will cover them: map by extrapolation
        sess->st = nullptr;
        if (sess->in_history) sess->end_history();
        sess->close_live_span();
        if (sess->stream != kNone) stream_mut(sess->stream).live = false;
    }
    src.done = true;
    SourceInfo& si = sources_info_[src.id];
    si.done = true;
    if (src.file) {
        if (src.file->truncated()) si.error = "file truncated (partial last record ignored)";
        else if (!src.file->error().empty()) si.error = src.file->error();
        // Nothing reads a done source again: release the handle (Windows opens it deny-write, so a later save to
        // the same path or a delete would fail while the model lives) and the read buffer. close() keeps the
        // error, truncation flag and byte count.
        src.file->close();
    }
    if (src.conn) {
        ConnectionStatus cs = src.conn->status();
        if (cs.state == ConnState::Failed) si.error = cs.error;
    }
    // The staged data is merged by the next ingest() call(s), within their time budget. The deferred tail mapped
    // above may have been appended in order (no staged merge follows) and can bind earlier flow points lazily, and
    // the end of a history / live span changes what the stream reports: results cached on data_generation() are
    // stale, also when this runs outside ingest() (close_source).
    ++data_generation_;
}

// Processes framed messages from `src` until the budget is exhausted. Returns false if the budget ran out.
bool TraceModel::ingest_source(Source& src, const IngestBudget& b, IngestStats& st, uint64_t t_start) {
    const uint64_t max_ns = b.max_ms >= 1e9 ? ~0ull : static_cast<uint64_t>(b.max_ms * 1e6);
    auto over_budget = [&]() { return st.bytes >= b.max_bytes || monotonic_ns() - t_start >= max_ns; };
    // The clock is read every 256 messages, or sooner once 64 KiB were processed since the last check: Events
    // messages can be up to 256 KiB each, so a message-count-only check could overrun the time budget by tens of ms.
    uint64_t bytes_at_check = st.bytes;
    uint32_t n = 0;
    auto check_budget = [&]() {
        if ((++n & 255) != 0 && st.bytes - bytes_at_check < (64u << 10)) return false;
        bytes_at_check = st.bytes;
        return over_budget();
    };
    SourceInfo& si = sources_info_[src.id];
    // First continue deferred Events (model_internal.hpp) that a ClockSync made ingestible but the budget cut
    // short; on live sources also those that waited longer than Session::kMaxDeferNs (a producer that samples its
    // clock rarely: mapped by extrapolation so live views never lag more than that).
    {
        const uint64_t now = monotonic_ns();
        const uint64_t force_before =
            src.kind != SourceKind::File && now > Session::kMaxDeferNs ? now - Session::kMaxDeferNs : 0;
        for (auto& [sid, sess] : src.sessions) {
            if (sess->deferred.empty()) continue;
            sess->st = &st;
            if (!sess->drain_deferred(false, force_before, ingest_deadline_ns_)) return false;
        }
    }
    if (src.kind == SourceKind::File) {
        FileMessage fm;
        for (;;) {
            if (check_budget()) return false;
            if (!src.file || !src.file->next(fm)) {
                finish_source(src, &st);
                return true;
            }
            process_message(src, fm.stream_id, fm.type, fm.payload.data(), fm.payload.size(), st);
            st.bytes += fm.raw.size() + 4;
            si.bytes = src.file->bytes_read();
        }
    }
    for (;;) {
        if (src.batch_pos >= src.batch.size()) {
            src.batch.clear();
            src.batch_pos = 0;
            if (src.kind == SourceKind::Live) {
                Batch bt;
                if (!src.conn->pop(bt)) {
                    if (src.conn->finished()) finish_source(src, &st);
                    return true;
                }
                src.batch = std::move(bt.data);
                src.batch_stream = 0;
            } else {
                if (src.manual.empty()) {
                    if (src.manual_ended) finish_source(src, &st);
                    return true;
                }
                src.batch = std::move(src.manual.front().second);
                src.batch_stream = src.manual.front().first;
                src.manual.pop_front();
            }
        }
        // Batches hold complete framed messages; parse defensively anyway.
        while (src.batch.size() - src.batch_pos >= 5) {
            if (check_budget()) return false;
            uint32_t size = 0;
            std::memcpy(&size, src.batch.data() + src.batch_pos, 4);
            if (size == 0 || size > proto::kMaxMessageSize || src.batch.size() - src.batch_pos - 4 < size) {
                si.error = "corrupt batch";
                src.batch_pos = src.batch.size();
                break;
            }
            const uint8_t* p = src.batch.data() + src.batch_pos + 4;
            process_message(src, src.batch_stream, p[0], p + 1, size - 1, st);
            src.batch_pos += size_t(size) + 4;
            st.bytes += size_t(size) + 4;
            si.bytes += size_t(size) + 4;
        }
        if (src.batch.size() - src.batch_pos < 5) src.batch_pos = src.batch.size();
    }
}

IngestStats TraceModel::ingest(const IngestBudget& budget) {
    IngestStats st;
    const uint64_t t0 = monotonic_ns();
    ingest_deadline_ns_ = budget.max_ms >= 1e9 ? ~0ull : t0 + static_cast<uint64_t>(budget.max_ms * 1e6);
    bool exhausted = false;
    const size_t n = sources_.size();
    for (size_t k = 0; k < n; ++k) {
        Source& s = *sources_[(rr_next_ + k) % n];
        if (s.done) continue;
        if (!ingest_source(s, budget, st, t0)) {
            exhausted = true;
            rr_next_ = (rr_next_ + k + 1) % n;  // continue with the next source next time
            break;
        }
    }
    const uint64_t max_ns = budget.max_ms >= 1e9 ? ~0ull : static_cast<uint64_t>(budget.max_ms * 1e6);
    if (st.bytes != 0 || st.events != 0 || !dirty_tracks_.empty()) ++data_generation_;
    const bool merged = flush_all(max_ns == ~0ull ? ~0ull : t0 + max_ns);
    update_alignments();
    for (auto& sp : sources_) {
        if (sp->conn)
            for (auto& l : sp->conn->take_log()) log(std::move(l));
        // Keep the live flag in sync with the connection state.
        if (sp->conn && !sp->done) {
            for (auto& [sid, sess] : sp->sessions)
                if (sess->stream != kNone) stream_mut(sess->stream).live = true;
        }
    }
    enforce_budget();
    st.ms = double(monotonic_ns() - t0) / 1e6;
    st.pending = exhausted || !merged;
    if (!exhausted) {
        for (auto& sp : sources_) {
            if (sp->done) continue;
            if (sp->kind == SourceKind::File || !sp->manual.empty() || sp->batch_pos < sp->batch.size())
                st.pending = true;
            if (sp->conn && sp->conn->status().queue_bytes > 0) st.pending = true;
        }
    }
    return st;
}

void TraceModel::ingest_all() {
    for (;;) {
        IngestStats st = ingest(IngestBudget{1e9, ~0ull});
        bool waiting = false;
        for (auto& sp : sources_)
            if (!sp->done && sp->kind == SourceKind::File) waiting = true;
        if (!st.pending && !waiting) break;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Timeline
// ---------------------------------------------------------------------------------------------------------------
int64_t TraceModel::timeline_first() const {
    int64_t v = kTimeMax;
    for (const auto& s : streams_)
        if (s->first_ <= s->last_) v = std::min(v, s->to_timeline(s->first_));
    return v;
}

int64_t TraceModel::timeline_last() const {
    int64_t v = kTimeMin;
    for (const auto& s : streams_)
        if (s->first_ <= s->last_) v = std::max(v, s->to_timeline(s->last_));
    return v;
}

bool TraceModel::any_live() const {
    for (const auto& s : streams_)
        if (s->live) return true;
    return false;
}

int64_t TraceModel::timeline_now() const {
    if (any_live()) return static_cast<int64_t>(monotonic_ns());
    return timeline_last();
}

int64_t TraceModel::timeline_wall_clock_ns(int64_t timeline, uint32_t* stream) const {
    for (const auto& s : streams_) {
        int64_t w = 0;
        if (s->wall_clock_ns(s->to_local(timeline), w)) {
            if (stream) *stream = s->index;
            return w;
        }
    }
    if (stream) *stream = UINT32_MAX;
    return sat_add(timeline, local_realtime_offset_ns());
}

// ---------------------------------------------------------------------------------------------------------------
// Alignment (PROTOCOL 2.3)
// ---------------------------------------------------------------------------------------------------------------
void TraceModel::set_user_offset(uint32_t stream, int64_t offset_ns) {
    if (stream < streams_.size()) streams_[stream]->user_offset_ns = offset_ns;
}

void TraceModel::set_manual_alignment(uint32_t stream, int64_t offset_ns) {
    if (stream >= streams_.size()) return;
    Alignment a;
    a.method = proto::AlignMethod::Manual;
    a.offset_ns = offset_ns;
    a.approximate = false;
    a.final = true;
    streams_[stream]->alignment = a;
    log(streams_[stream]->display_name() + ": manual alignment " + std::to_string(offset_ns) + " ns");
}

void TraceModel::reset_alignment(uint32_t stream) {
    if (stream >= streams_.size()) return;
    streams_[stream]->alignment = Alignment{};
    update_alignments();
}

bool TraceModel::apply_alignment_refinement(uint32_t stream) {
    if (stream >= streams_.size()) return false;
    for (auto& sp : sources_) {
        if (!sp->conn) continue;
        for (auto& [sid, sess] : sp->sessions) {
            if (sess->stream != stream) continue;
            if (!sp->conn->apply_offset_refinement()) return false;
            Stream& s = *streams_[stream];
            if (s.alignment.method == proto::AlignMethod::Ping) {
                ConnectionStatus cs = sp->conn->status();
                int64_t old = s.alignment.offset_ns;
                s.alignment.offset_ns = cs.offset_ns;
                s.alignment.rtt_ns = cs.rtt_ns;
                log(s.display_name() + ": alignment refined from " + std::to_string(old) + " to " +
                    std::to_string(cs.offset_ns) + " ns");
            }
            return true;
        }
    }
    return false;
}

void TraceModel::update_alignments() {
    if (streams_.empty()) return;
    const int64_t local_rt = local_realtime_offset_ns();
    const std::string& local_domain = local_clock_domain_id();
    // Which streams are still fed by a source (and by which live connection): one pass over all sessions, not one
    // per stream - this runs on every ingest() and a source can carry thousands of streams.
    struct Feed {
        Connection* conn = nullptr;
        bool active = false;
    };
    std::vector<Feed> feed(streams_.size());
    bool any_open = false;
    for (const auto& sp : streams_)
        if (!sp->alignment.final) any_open = true;
    if (!any_open) return;
    for (auto& src : sources_) {
        if (src->done) continue;
        for (auto& [sid, sess] : src->sessions) {
            if (sess->stream >= feed.size()) continue;
            Feed& f = feed[sess->stream];
            f.active = true;
            if (src->conn) f.conn = src->conn.get();
        }
    }
    for (auto& sp : streams_) {
        Stream& s = *sp;
        if (s.alignment.final) continue;
        Connection* conn = feed[s.index].conn;
        const bool source_active = feed[s.index].active;
        Alignment a;
        const bool have_clock = !s.clock.empty();
        const int64_t rt = s.clock.realtime_offset_ns();
        if (have_clock && same_clock_domain(s.info.clock_domain_id, rt, local_domain, local_rt)) {
            a.method = proto::AlignMethod::SameDomain;
            a.offset_ns = 0;
            a.approximate = false;
            a.final = true;
        } else {
            bool done = false;
            if (conn) {
                ConnectionStatus cs = conn->status();
                if (cs.offset_valid) {
                    a.method = proto::AlignMethod::Ping;
                    a.offset_ns = cs.offset_ns;
                    a.rtt_ns = cs.rtt_ns;
                    a.approximate = !cs.offset_frozen;
                    a.final = cs.offset_frozen;
                    done = true;
                }
            }
            if (!done && s.alignment.method == proto::AlignMethod::Ping) {
                // The live source ended before the Ping estimate froze (or a reconnect has no estimate yet): keep
                // the min-RTT estimate the stream was placed with. Falling back to the realtime clocks now would
                // move the stream by the hosts' wall-clock difference after the fact. Once no source feeds the
                // stream any more this settles it (as `svkt capture` does).
                a = s.alignment;
                a.final = !source_active;
                done = true;
            }
            if (!done && have_clock) {
                // Same domain as another, already placed stream (e.g. several processes of one foreign host).
                for (auto& op : streams_) {
                    const Stream& o = *op;
                    if (o.index == s.index || o.clock.empty()) continue;
                    if (!(o.index < s.index || o.alignment.final)) continue;
                    if (o.alignment.method == proto::AlignMethod::Manual) continue;
                    if (!same_clock_domain(o.info.clock_domain_id, o.clock.realtime_offset_ns(), s.info.clock_domain_id,
                                           rt))
                        continue;
                    a = o.alignment;
                    a.method = o.alignment.method == proto::AlignMethod::Realtime ? proto::AlignMethod::SameDomain
                                                                                  : o.alignment.method;
                    a.from_file = false;
                    a.final = o.alignment.final && !source_active;
                    if (!conn && !source_active) a.final = true;
                    done = true;
                    break;
                }
            }
            if (!done) {
                a.method = proto::AlignMethod::Realtime;
                a.offset_ns = have_clock ? realtime_alignment_offset(rt, local_rt) : 0;
                a.approximate = true;
                // Files: settle once fully read. Live: keep waiting for a Ping estimate.
                a.final = have_clock && !conn && !source_active;
            }
        }
        bool changed = a.method != s.alignment.method || a.offset_ns != s.alignment.offset_ns;
        s.alignment = a;
        if (changed || (a.final && !s.alignment_logged_)) {
            if (a.final) s.alignment_logged_ = true;
            char buf[200];
            std::snprintf(buf, sizeof(buf), "%s: alignment %s offset %lld ns%s%s", s.display_name().c_str(),
                          align_method_name(a.method), static_cast<long long>(a.offset_ns),
                          a.approximate ? " (approximate)" : "", a.final ? "" : " (provisional)");
            log(buf);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Memory accounting and eviction
// ---------------------------------------------------------------------------------------------------------------
size_t TraceModel::track_bytes(const Track& t) const {
    size_t b = sizeof(Track) + t.name.capacity();
    for (const auto& l : t.lanes_) b += sizeof(ZoneLane) + l.memory_bytes();
    for (const auto& l : t.overflow_) b += sizeof(ZoneLane) + l.memory_bytes();
    b += t.instants_.memory_bytes() + t.flow_index_.memory_bytes() + t.slice_index_.memory_bytes();
    b += (t.open_.capacity() + t.overflow_pending_.capacity()) * sizeof(Zone);
    b += t.tiers_.capacity() * sizeof(TierRange) +
         (t.dropped_.capacity() + t.dropped_pending_.capacity()) * sizeof(DroppedRange);
    return b;
}

size_t TraceModel::memory_fixed_bytes() const {
    size_t b = strings_.memory_bytes() + locs_.capacity() * sizeof(LocInfo) + loc_by_key_.size() * 64;
    b += flows_.memory_bytes() + flow_map_.memory_bytes() + recent_flows_.capacity() * sizeof(uint32_t);
    b += tracks_.capacity() * sizeof(std::unique_ptr<Track>) + track_mem_.capacity() * sizeof(size_t);
    for (const auto& sp : streams_) {
        const Stream& s = *sp;
        b += sizeof(Stream) + s.arena_bytes_ + s.pages_.capacity() * sizeof(Stream::Page);
        b += s.messages_.memory_bytes();
        for (const auto& f : s.frames_) b += f.marks.memory_bytes();
        for (const auto& c : s.counters_) {
            b += c.samples_.memory_bytes() + c.block_mm_.capacity() * sizeof(CounterSeries::MinMax);
            for (const auto& g : c.group_mm_) b += g.capacity() * sizeof(CounterSeries::MinMax);
        }
        b += s.track_by_id_.size() * 32 + s.clock.memory_bytes() + s.tracks_.capacity() * sizeof(uint32_t) +
             s.held_.capacity() * sizeof(Stream::HeldTrack) +
             (s.free_fibers_.capacity() + s.free_async_.capacity()) * sizeof(uint32_t);
    }
    // Producer id maps of the sessions (a file may hold thousands of them).
    for (const auto& src : sources_)
        for (const auto& [sid, sess] : src->sessions)
            b += sizeof(Session) + sess->str_ids.memory_bytes() + sess->loc_ids.memory_bytes() +
                 (sess->str_placeholders.size() + sess->loc_placeholders.size()) * 32;
    return b;
}

size_t TraceModel::memory_usage() const {
    // Re-measure the tracks whose data changed, then a few others in turn: a mutation that missed touch() is
    // corrected within a cycle instead of never.
    auto measure = [&](uint32_t i) {
        if (i >= tracks_.size() || !tracks_[i]) return;
        Track& t = *tracks_[i];
        t.mem_stale_ = false;
        const size_t now = track_bytes(t);
        track_mem_sum_ += now - track_mem_[i];  // (modular: also when it shrank)
        track_mem_[i] = now;
    };
    for (uint32_t i : mem_stale_list_) measure(i);
    mem_stale_list_.clear();
    constexpr size_t kCheckPerCall = 1024;
    for (size_t n = 0; n < kCheckPerCall && n < tracks_.size(); ++n) {
        if (mem_check_next_ >= tracks_.size()) mem_check_next_ = 0;
        measure(static_cast<uint32_t>(mem_check_next_++));
    }
    return memory_fixed_bytes() + track_mem_sum_;
}

size_t TraceModel::memory_usage_walk() const {
    size_t b = memory_fixed_bytes();
    for (const auto& tp : tracks_)
        if (tp) b += track_bytes(*tp);
    return b;
}

void TraceModel::touch(Track& t) {
    mark_mem_stale(t);
    Stream& s = *streams_[t.stream];
    if (t.held_pos_ == Track::kNoHeld) {
        t.held_pos_ = static_cast<uint32_t>(s.held_.size());
        s.held_.push_back(Stream::HeldTrack{kTimeMin, kTimeMin, kTimeMin, t.index});
    } else {
        Stream::HeldTrack& e = s.held_[t.held_pos_];
        e.key_all = e.key_low = e.key_base = kTimeMin;
        e.retire_wait = false;
    }
}

void TraceModel::drop_held(Stream& s, uint32_t pos) {
    tracks_[s.held_[pos].track]->held_pos_ = Track::kNoHeld;
    if (pos + 1 != s.held_.size()) {
        s.held_[pos] = s.held_.back();
        tracks_[s.held_[pos].track]->held_pos_ = pos;
    }
    s.held_.pop_back();
}

int64_t TraceModel::first_data_end(const Track& t) {
    int64_t k = kTimeMax;
    // A lane's first zone ends first (overflow rows: about first; a later step catches the rest).
    for (const auto& l : t.lanes_)
        if (!l.empty()) k = std::min(k, l.blocks().front().z.front().end);
    for (const auto& l : t.overflow_)
        if (!l.empty()) k = std::min(k, l.blocks().front().z.front().end);
    if (!t.instants_.empty()) k = std::min(k, t.instants_.front().t);
    return k;
}

int64_t TraceModel::evict_key(const Track& t) const {
    if (t.dirty_) return kTimeMin;
    int64_t k = first_data_end(t);
    if (!t.flow_index_.empty()) k = std::min(k, t.flow_index_.front().t);
    if (!t.slice_index_.empty()) k = std::min(k, t.slice_index_.front().end);
    return k;
}

int64_t TraceModel::evict_key_low(const Track& t) const {
    if (t.dirty_) return kTimeMin;
    const int64_t x = evicted_low_before(t);
    int64_t k = kTimeMax;
    for (const auto& l : t.lanes_) {
        const ZoneLane::Pos p = l.first_visible(x);  // non-overlapping: the first zone with end >= x
        if (l.valid(p)) k = std::min(k, l.at(p).end);
    }
    for (const auto& l : t.overflow_) {
        const ZoneLane::Pos p = l.first_visible(x);  // (the overlapping row: may end before x - visited next step)
        if (l.valid(p)) k = std::min(k, std::max(l.at(p).end, x));
    }
    return k;
}

bool TraceModel::holds_nothing(const Track& t) {
    if (t.dirty_ || !t.open_.empty() || !t.overflow_pending_.empty() || !t.instants_.empty() ||
        !t.flow_index_.empty() || !t.slice_index_.empty() || !t.instants_.pending.empty() ||
        !t.flow_index_.pending.empty() || !t.slice_index_.pending.empty())
        return false;
    for (const auto& l : t.lanes_)
        if (!l.empty() || !l.pending.empty()) return false;
    for (const auto& l : t.overflow_)
        if (!l.empty() || !l.pending.empty()) return false;
    return true;
}

void TraceModel::set_memory_budget(uint64_t bytes, uint8_t level_threshold) {
    opt_.memory_budget_bytes = bytes;
    if (level_threshold != opt_.evict_level_threshold) {
        // The reduced range is evicted anew by the new level: the low keys (taken by the old one) are unknown now.
        for (auto& sp : streams_)
            for (Stream::HeldTrack& e : sp->held_) e.key_low = kTimeMin;
    }
    opt_.evict_level_threshold = level_threshold;
}

void TraceModel::enforce_budget() {
    if (opt_.memory_budget_bytes == 0 || (!any_live() && !opt_.budget_without_live)) return;
    // memory_usage() re-measures the tracks changed since its last call (and walks every stream's series): not every
    // frame. The interval adapts to its cost so that it stays at about 5 percent of the time at most.
    const uint64_t t0 = monotonic_ns();
    if (t0 < next_budget_check_ns_) return;
    const size_t usage = memory_usage();
    const uint64_t t1 = monotonic_ns();
    next_budget_check_ns_ = t1 + std::max<uint64_t>(200'000'000ull, (t1 - t0) * 20);
    cached_memory_ = usage;
    // Hysteresis: evict down to a band below the budget so we do not evict on every check. The band is small at a
    // large budget (10 % of 10 GiB in one pass took seconds): min(10 %, max(16 MiB, budget / 64)).
    const size_t budget = static_cast<size_t>(std::min<uint64_t>(opt_.memory_budget_bytes, SIZE_MAX));
    const size_t band = std::min(budget / 10, std::max(size_t(16) << 20, budget / 64));
    const size_t target = budget - band;
    // A pass in progress continues down to the target; a new one starts above the budget.
    if (usage <= budget && !(evict_unfinished_ && usage > target)) {
        budget_stuck_usage_ = 0;
        evict_unfinished_ = false;
        return;
    }
    // Nothing (enough) was evictable last time: retry only after the model grew noticeably.
    if (budget_stuck_usage_ != 0 && usage < budget_stuck_usage_ + budget_stuck_usage_ / 16) return;
    // The pass runs in slices: steps of at most a few MiB each until ~4 ms are used, then the next ingest() goes on
    // (evict_unfinished_). The last second stays (a live view never goes blank because the budget is too small for
    // the data rate).
    constexpr int64_t kKeepRecentNs = 1'000'000'000;
    constexpr uint64_t kSliceNs = 4'000'000;
    evict_slice_ = true;
    // Falling behind the data rate (more than a band over the budget): longer slices and larger steps until it
    // catches up (fixed costs per step, e.g. very many tracks, would otherwise keep the steps too small).
    evict_catch_up_ = usage > budget + band;
    evict_deadline_ns_ = t1 + (evict_catch_up_ ? 3 * kSliceNs : kSliceNs);
    evict_to(target, kKeepRecentNs);
    evict_slice_ = false;
    {
        const double ms = double(monotonic_ns() - t1) / 1e6;
        ++budget_stats_.calls;
        budget_stats_.last_ms = ms;
        budget_stats_.max_ms = std::max(budget_stats_.max_ms, ms);
        budget_stats_.total_ms += ms;
    }
    const size_t after = cached_memory_;
    if (evict_unfinished_) {
        // Out of time or steps: continue on the next ingest(), unless the fixed cost of a slice (memory_usage(), about
        // as much again for the horizons' time base) is large (very many tracks): then at most ~5 % of the time.
        next_budget_check_ns_ = t1 + (t1 - t0) * 20;
        budget_stuck_usage_ = 0;
    } else if (after > opt_.memory_budget_bytes) {
        if (budget_stuck_usage_ == 0) {
            size_t arena = 0, arena_live = 0;
            for (const auto& sp : streams_) {
                arena += sp->arena_bytes_;
                arena_live += sp->arena_live_;
            }
            char buf[300];
            std::snprintf(buf, sizeof(buf),
                          "memory budget: %zu MiB are held by data that cannot be evicted (the last second, zones "
                          "still open, track / flow / string tables; payload arena %zu MiB, %zu MiB of it in use)",
                          after >> 20, arena >> 20, arena_live >> 20);
            log(buf);
        }
        budget_stuck_usage_ = after;
    } else {
        budget_stuck_usage_ = 0;
    }
}

// A payload page is freed only once nothing on it is referenced, and the pages of a stream are shared by all its
// tracks. A slow track whose zones outlive a fast track's (Important zones between the eviction horizons, a zone now
// and then with args) leaves one retained payload on almost every page that the fast track filled meanwhile: evicting
// the fast track then frees next to no arena memory (seen: 10.7 GiB held under a 1 GiB budget, when eviction still
// kept the newest block of every live lane). This moves the payloads still
// on mostly dead pages to fresh pages, which frees the old ones. A stream is compacted only when that recovers at
// least a quarter of its arena (and 1 MiB), so the pass over its items is paid for by the memory it returns.
// Payload references change: every holder is updated here (each reference has exactly one holder, as the release on
// eviction already assumes); copies of zones taken outside the model must be re-read.
size_t TraceModel::compact_payloads(Stream& s) {
    constexpr size_t kMinGain = size_t(1) << 20;
    const size_t dead = s.arena_bytes_ - std::min(s.arena_bytes_, s.arena_live_);
    const size_t want = std::max(kMinGain, s.arena_bytes_ / 4);
    if (dead < want) return 0;
    // No page index left to move payloads to: every pass would fail at its first move (until eviction frees a page).
    if (s.free_pages_.empty() && s.pages_.size() > kMaxPages) return 0;
    std::vector<uint8_t> sparse(s.pages_.size(), 0);
    size_t gain = 0;
    for (uint32_t i = 1; i < s.pages_.size(); ++i) {
        const Stream::Page& p = s.pages_[i];
        if (i == s.cur_page_ || i == s.cur_page_keep_ || !p.data || p.refs == 0 || size_t(p.live) * 2 >= p.cap)
            continue;
        sparse[i] = 1;
        gain += p.cap - p.live;
    }
    if (gain < want) return 0;
    const size_t before = s.arena_bytes_;
    bool full = false;
    auto move = [&](uint32_t& ref) {
        const uint32_t page = ref >> kPageBits;
        if (full || ref == 0 || page >= sparse.size() || !sparse[page]) return;
        size_t n = 0;
        const uint8_t* data = payload_ptr(s, ref, &n);
        if (!data) return;
        // The source page is neither the current page nor freed by opening a new one (it still has refs), and page
        // data does not move when pages_ grows.
        compacting_ = true;
        const uint32_t moved = alloc_payload(s, data, n, true);  // (what is left on sparse pages mostly survives)
        compacting_ = false;
        if (moved == 0) {  // no page index left: the rest stays where it is
            full = true;
            return;
        }
        release_payload(s, ref);
        ref = moved;
        // A page freed above can be reopened as the destination: it is not sparse any more.
        if ((moved >> kPageBits) < sparse.size()) sparse[moved >> kPageBits] = 0;
    };
    for (uint32_t ti : s.tracks_) {
        Track& t = *tracks_[ti];
        for (auto& l : t.lanes_) l.for_each_payload(move);
        for (auto& l : t.overflow_) l.for_each_payload(move);
        for (Zone& z : t.open_) move(z.payload);
        for (Zone& z : t.overflow_pending_) move(z.payload);
        t.instants_.for_each_payload(move);
    }
    s.messages_.for_each_payload(move);
    return before > s.arena_bytes_ ? before - s.arena_bytes_ : 0;
}

// Memory budget eviction by a common time horizon. Each step moves a horizon forward and removes, on every track and
// stream, what ended before it, so all tracks keep the same span of time. (Evicting the oldest block of each lane,
// as before, kept the newest block of every live lane: a slow thread kept 16K zones over hundreds of seconds while
// a busy fiber kept a few seconds; and every block below the level threshold went before any other, however recent.)
// Two horizons: the zones and messages below the level threshold go up to L, which runs ahead of H (everything) by
// at most half of the span still held, so the older half of the retained time may be reduced to the threshold level
// and above, like the producer's tiers. Both are derived from the data on every call (Stream::evicted_*_before_ in
// local time are the record; the timeline moves under them). A step's length comes from the bytes freed per ns by
// the previous step of the same kind (the first one assumes the data is spread evenly in time); each step
// re-measures.
size_t TraceModel::evict_to(size_t target, int64_t keep_recent_ns) {
    size_t usage = memory_usage();
    cached_memory_ = usage;
    if (usage <= target) {
        evict_unfinished_ = false;
        return 0;
    }
    const size_t start = usage;
    // Dead arena space goes first: compacting it loses no data.
    size_t compacted = 0;
    for (auto& sp : streams_) compacted += compact_payloads(*sp);
    if (compacted != 0) {
        usage = memory_usage();
        cached_memory_ = usage;
    }
    // Time base, derived anew on every call (offsets and alignments move streams on the timeline between calls):
    // lo = the earliest end of anything still evictable (everything before it is gone already), hi = the latest data.
    // Stream::first_ / last_ are not used for lo: they never shrink, and first_ includes the begin of open zones.
    int64_t lo = kTimeMax, hi = kTimeMin, low_done = kTimeMax;
    for (const auto& sp : streams_) {
        const Stream& s = *sp;
        if (s.first_ > s.last_) continue;
        hi = std::max(hi, s.to_timeline(s.last_));
        // The low horizon reached on every stream so far (data below the threshold is gone before it).
        low_done =
            std::min(low_done, s.evicted_low_before_ == kTimeMin ? kTimeMin : s.to_timeline(s.evicted_low_before_));
        auto first = [&](int64_t local_end) { lo = std::min(lo, s.to_timeline(local_end)); };
        // Only held tracks can hold anything; their keys are exact unless the track changed since (kTimeMin). A
        // track with unmerged data counts with what it has merged (as before the held lists).
        for (const Stream::HeldTrack& e : s.held_) {
            if (e.retire_wait) continue;
            const int64_t k = e.key_base != kTimeMin ? e.key_base : first_data_end(*tracks_[e.track]);
            if (k != kTimeMax) first(k);
        }
        if (!s.messages_.empty()) first(s.messages_.front().t);
        for (const FrameSet& fs : s.frames_)
            if (!fs.marks.empty()) first(fs.marks.front().t);
        for (const CounterSeries& cs : s.counters_)
            if (cs.samples_.blocks().size() >= 2) first(cs.samples_.blocks().front().back().t);
    }
    // While live, a timestamp far in the future (a bad producer clock) must not move the end: the "last second" would
    // then lie beyond all real data. Data up to 10 s ahead of now is taken as it is (alignment still settling).
    if (any_live()) hi = std::min(hi, sat_add(timeline_now(), 10'000'000'000));
    bool evicted_any = false;
    // A slice of a pass in progress (enforce_budget) goes on with the pace its earlier slices measured.
    if (!(evict_slice_ && evict_unfinished_)) pace_[0] = pace_[1] = EvictPace{};
    EvictPace* pace = pace_;
    evict_unfinished_ = false;
    // In slices, a step frees about this much (it bounds the frame time of one step), and the slice ends at its
    // deadline after at least one step.
    // The bytes are chosen by time: about kStepNs at the cost per byte the earlier steps measured (cold memory makes a
    // byte cost more at a large budget: ~1.5 ms per MB at 10 GiB, mostly cache misses), 4 MiB before any step.
    constexpr double kStepNs = 3e6;
    const double quantum = !evict_slice_ ? 0.0
                           : evict_ns_per_byte_ > 0
                               ? std::clamp(kStepNs / evict_ns_per_byte_ * (evict_catch_up_ ? 4 : 1),
                                            double(size_t(256) << 10), double(size_t(16) << 20))
                               : double(size_t(4) << 20);
    int64_t H = lo, L = lo;  // the horizons (timeline): everything / below the threshold evicted before them
    if (lo <= hi) {
        // Evict what ended before `limit`: without a recent span to keep, everything that ended by hi.
        const int64_t limit = keep_recent_ns > 0 ? sat_sub(hi, keep_recent_ns) : sat_add(hi, 1);
        const uint8_t thr = opt_.evict_level_threshold;
        L = std::min(std::max(low_done, H), std::max(limit, H));

        for (int iter = 0; iter < 64 && usage > target && H < limit; ++iter) {
            if (evict_slice_ && iter > 0 && monotonic_ns() >= evict_deadline_ns_) break;
            const int64_t span = sat_sub(limit, H);
            const int64_t mid = sat_add(H, span / 2);
            // (At most 64 steps per call: an explicit evict_to() keeps steps of at least 1/256 of the span; slices
            // are bounded by time instead, and their steps by the quantum: 1/256 of 100 s of data is ~40 MB.)
            const double min_step = std::max(1.0, double(span) / (quantum > 0 ? 65536 : 256));
            const bool low = thr > 0 && double(sat_sub(mid, L)) >= min_step;
            EvictPace& p = pace[low ? 0 : 1];
            const int64_t from = low ? L : H;
            // Between the horizons only the data at or above the threshold is left: the steps of everything stop at
            // the low horizon (only low steps, paced by their own rate, enter the full data beyond it).
            const int64_t stop = low ? mid : (thr > 0 && L > H ? L : limit);
            const double room = double(sat_sub(stop, from));  // >= 1
            const double deficit = quantum > 0 ? std::min(double(usage - target), quantum) : double(usage - target);
            const double even = double(span) * std::min(1.0, deficit / double(usage));  // data spread evenly
            // Once the low horizon is at the middle, moving everything's horizon by d lets it follow by d / 2: what
            // frees the memory then is mostly the low step after this one.
            const double rate = !low && thr > 0 && pace[0].rate > 0 ? p.rate + pace[0].rate / 2 : p.rate;
            // (A step that freed nothing: twice as far.)
            double d = rate > 0 ? deficit / rate * 1.25 : p.step > 0 ? double(p.step) * 2 : even;
            // A rate measured over sparse data (a quiet period) would extrapolate far into a dense one: grow by at
            // most twice the previous step beyond the even estimate.
            if (p.step > 0) d = std::min(d, std::max(even, double(p.step) * 2));
            d = std::min(std::min(std::max(d, min_step), room), 9.0e18);  // (room may round up to 2^63)
            const int64_t step = std::max<int64_t>(1, int64_t(d));
            const int64_t to = sat_add(from, step);
            const uint64_t step_t0 = monotonic_ns();
            evict_horizon(to, low ? thr : ZoneLane::kEvictAll);
            if (low) {
                L = to;
            } else {
                H = to;
                L = std::max(L, H);
            }
            evicted_any = true;
            // Pages that only retained payloads hold now are compacted before more data is evicted. (The step dropped
            // the flow points of what it evicted itself: evict_horizon / sweep_flows.)
            for (auto& sp : streams_) compacted += compact_payloads(*sp);
            const size_t before = usage;
            usage = memory_usage();
            p.rate = before > usage ? double(before - usage) / double(step) : 0;
            p.step = step;
            // Cost per byte freed (steps that freed at least 64 KiB; smoothed): sizes the next steps in slices.
            if (before > usage + (size_t(64) << 10)) {
                const double c = double(monotonic_ns() - step_t0) / double(before - usage);
                evict_ns_per_byte_ = evict_ns_per_byte_ > 0 ? 0.7 * evict_ns_per_byte_ + 0.3 * c : c;
            }
        }
        // Out of time or steps, not out of data: enforce_budget goes on with the next ingest() instead of backing off.
        evict_unfinished_ = usage > target && H < limit;
        cached_memory_ = usage;
    }
    if (!evicted_any) {
        if (compacted == 0) return 0;
        ++data_generation_;
        char buf[160];
        std::snprintf(buf, sizeof(buf), "memory budget: compacted the payload arena by %zu KiB (now %zu MiB)",
                      compacted / 1024, usage >> 20);
        log(buf);
        return start > usage ? start - usage : 0;
    }
    ++data_generation_;
    const size_t now = memory_usage();
    cached_memory_ = now;
    // One line per pass; sliced passes (several per second at a small band) at most every 5 s, with what all the
    // slices since the last line evicted.
    bool line = true;
    size_t freed = start > now ? start - now : 0;
    if (evict_slice_) {
        evict_log_bytes_ += freed;
        const uint64_t t = monotonic_ns();
        line = !evict_unfinished_ && t >= evict_log_ns_ + 5'000'000'000ull;
        if (line) {
            freed = std::exchange(evict_log_bytes_, 0);
            evict_log_ns_ = t;
        }
    }
    if (line) {
        char buf[200];
        std::snprintf(buf, sizeof(buf), "memory budget: evicted %zu KiB (now %zu MiB, holding the last %.1f s%s)",
                      freed / 1024, now >> 20, double(sat_sub(hi, H)) / 1e9,
                      L > H ? ", the older part reduced to higher levels" : "");
        log(buf);
    }
    return start > now ? start - now : 0;
}

void TraceModel::evict_horizon(int64_t h, uint8_t keep_level) {
    const bool all = keep_level == ZoneLane::kEvictAll;
    std::vector<Instant> insts;
    std::vector<LogMessage> msgs;
    std::vector<FrameMark> marks;
    for (auto& sp : streams_) {
        Stream& s = *sp;
        const int64_t lh = s.to_local(h);
        // Only the held tracks with something that ended before the horizon (or changed since their key was taken).
        // The others keep their older horizons: nothing of theirs ended before this one.
        // A dead fiber that ended before this step's horizon (either kind: both stay at least the kept second behind
        // the newest data) is retired once nothing of it is left.
        for (uint32_t pos = 0; pos < s.held_.size();) {
            if ((all ? s.held_[pos].key_all : s.held_[pos].key_low) >= lh) {
                ++pos;
                continue;
            }
            Track& t = *tracks_[s.held_[pos].track];
            mark_mem_stale(t);
            // Each removed zone is handled in place (copying ~1M zones of a step out first was most of its time).
            size_t n_zones = 0;
            int64_t first_begin = kTimeMax;  // earliest begin of a zone evicted now (the flow sweep below)
            auto gone = [&](const Zone& z) {
                release_payload(s, z.payload);
                count_severity(t.index, z.severity(), false);
                first_begin = std::min(first_begin, z.begin);
                ++n_zones;
            };
            for (auto& l : t.lanes_) l.evict_before_each(lh, keep_level, gone);
            for (auto& l : t.overflow_) l.evict_before_each(lh, keep_level, gone);
            t.zone_count_ -= std::min<uint64_t>(t.zone_count_, n_zones);
            s.zones_ -= std::min<uint64_t>(s.zones_, n_zones);
            if (all) {
                // Instants only go with everything else (flow points may be bound to them).
                insts.clear();
                t.instants_.evict_before(lh, [](const Instant&) { return true; }, &insts);
                for (const Instant& i : insts) {
                    release_payload(s, i.payload);
                    count_severity(t.index, i.severity(), false);
                }
                t.evicted_before_ = std::max(t.evicted_before_, lh);
                t.instants_evicted_before_ = std::max(t.instants_evicted_before_, lh);
            } else {
                // A new level threshold evicts the reduced range anew: its points are checked again, and up to where
                // the old threshold reached the zones are looked up (some went by the old level, some stay).
                if (t.evicted_low_level_ != keep_level) {
                    t.flows_swept_before_ = std::min(t.flows_swept_before_, t.evicted_before_);
                    t.flows_level_mixed_before_ = std::max(t.flows_level_mixed_before_, t.evicted_low_before_);
                }
                t.evicted_low_level_ = keep_level;
            }
            t.evicted_low_before_ = std::max(t.evicted_low_before_, lh);
            // The flow points of what is gone now, after this track's zones and instants were evicted. Each entry is
            // checked when the low horizon passes it (the cursor flows_swept_before_). The ones kept then (their zone
            // straddled the horizon or is at / above the threshold, or bound to an instant) are checked again when
            // their zone goes: a zone evicted now that began before the cursor moves the sweep's start back to its
            // begin, and the everything horizon sweeps from the front (what is still there before it: points in zones
            // still open or ending later, entries merged late behind the cursor, instant-bound points). On a track
            // with unmerged data, standalone points are kept (its pending zones may hold them) until the everything
            // horizon's sweep finds the track merged; points of a zone or an instant are decided from the point.
            // (A step of everything evicts zones that ended before lh, so nothing between lh and the cursor can go:
            // the survivors of the reduced range are not swept again.)
            if (!t.flow_index_.empty()) {
                const int64_t c = t.flows_swept_before_, low = t.evicted_low_before_;
                if (all) {
                    sweep_flows(t, kTimeMin, lh);
                    sweep_flows(t, std::max(c, lh), low);
                } else {
                    sweep_flows(t, std::min(c, first_begin), low);
                }
                t.flows_swept_before_ = std::max(c, low);
            }
            if (!t.slice_index_.empty()) prune_slices(t);
            const int64_t key = evict_key(t);
            Stream::HeldTrack& e = s.held_[pos];
            e.retire_wait = false;
            if (key == kTimeMax && holds_nothing(t)) {
                // An ended fiber is retired once nothing of it can still arrive (records deferred for their clock
                // samples come within a fraction of the second the budget always keeps).
                const int64_t rt = retirable(t) ? retire_time(t) : kTimeMax;
                if (rt != kTimeMax && rt >= lh) {
                    e.key_all = e.key_low = rt;
                    e.key_base = kTimeMax;
                    e.retire_wait = true;
                    ++pos;
                    continue;
                }
                drop_held(s, pos);  // (the last entry moved to pos: looked at next)
                if (rt != kTimeMax) retire(t);
                continue;
            }
            e.key_all = key;
            e.key_low = evict_key_low(t);
            e.key_base = first_data_end(t);
            ++pos;
        }
        msgs.clear();
        s.messages_.evict_before(lh, [&](const LogMessage& m) { return all || m.level < keep_level; }, &msgs);
        for (const LogMessage& m : msgs) {
            release_payload(s, m.payload);
            count_severity(m.track, m.severity(), false);
            series_ref(m.track, false);
        }
        if (all) {
            for (FrameSet& fs : s.frames_) {
                marks.clear();
                fs.marks.evict_before(lh, [](const FrameMark&) { return true; }, &marks);
                for (const FrameMark& fm : marks) {
                    count_severity(fm.track, fm.severity(), false);
                    series_ref(fm.track, false);
                }
            }
            // Counter series keep their per-block summaries: whole blocks only, and always the newest one (a plot
            // draws from the last sample before its left edge).
            for (CounterSeries& cs : s.counters_) {
                while (cs.samples_.blocks().size() >= 2 && cs.samples_.blocks().front().back().t < lh) {
                    // pop_front_block() shifts the dirty mark in step, so blocks that received samples since the
                    // last update_summary() (inside a history) are still recomputed. min_value() / max_value() keep
                    // the evicted samples.
                    for (const CounterSample& smp : cs.samples_.blocks().front()) {
                        cs.fold_minmax(smp.v, smp.v);
                        count_severity(smp.track, smp.severity(), false);
                        series_ref(smp.track, false);
                    }
                    cs.samples_.pop_front_block();
                    if (!cs.block_mm_.empty()) cs.block_mm_.erase(cs.block_mm_.begin());
                    if (!cs.group_mm_.empty()) cs.group_mm_.erase(cs.group_mm_.begin());
                }
            }
            s.evicted_before_ = std::max(s.evicted_before_, lh);
        } else {
            s.evicted_low_level_ = keep_level;
        }
        s.evicted_low_before_ = std::max(s.evicted_low_before_, lh);
    }
    if (retired_any_) {
        // A session's last looked-up track may be retired now: its producer id must find a new track.
        for (auto& src : sources_)
            for (auto& [id, sess] : src->sessions) sess->last_track = kNone;
        retired_any_ = false;
    }
}

// A flow point stays while what it belongs to is still present. Zones that began before a horizon but ended after it
// are kept, and the low horizon keeps zones at or above its level: before the horizons the zone has to be looked up.
bool TraceModel::flow_point_retained(const FlowPointData& f) const {
    const Track& t = *tracks_[f.track];
    if (f.bound == 2) return f.t >= t.instants_evicted_before_;  // bound to an instant
    // Zones that began at or after the horizons all ended after them (a zone-bound point's t is its zone's begin).
    if (f.t >= t.evicted_low_before_) return true;
    // A point of a zone's flows block knows its zone's end and level: the eviction rule decides without looking the
    // zone up, also while the track has unmerged data (its zone, merged or not, goes by the same rule). Zones that
    // ended before the everything horizon are gone, and before the low horizon those below its level.
    // (Where a change of the level threshold left zones of either rule, the zone is looked up.)
    if (f.bound == 1 && (f.zone_end >= t.flows_level_mixed_before_ || f.zone_end < t.evicted_before_))
        return f.zone_end >= t.evicted_before_ &&
               !(f.zone_end < t.evicted_low_before_ && f.zone_level < t.evicted_low_level_);
    if (t.dirty_) return true;                         // unmerged zones may still take the point
    return find_zone_for_flow(f, nullptr) != nullptr;  // a zone to bind to
}

// Every point is in its track's time index exactly once (entries carry the handle, so the index never merges two),
// and index entries are removed together with their point: no entry names a freed slot. Pending (unmerged) entries
// are not visited, so their points stay until a later sweep after the merge.
size_t TraceModel::sweep_flows(Track& t, int64_t from, int64_t to) {
    if (from >= to) return 0;
    sweep_dropped_.clear();
    t.flow_index_.remove_in(from, to, [&](const FlowIndexEntry& e) {
        const FlowPointData* fp = flows_.get(e.point);
        if (!fp) return true;  // (no live point: never expected)
        if (flow_point_retained(*fp)) return false;
        sweep_dropped_.push_back(e.point);
        return true;
    });
    // The index entries are gone: now unlink and free (a freed slot reuses `next` for the free list).
    for (uint32_t h : sweep_dropped_) drop_flow_point(h);
    return sweep_dropped_.size();
}

bool TraceModel::check_flows(std::string* why) const {
    auto fail = [&](std::string s) {
        if (why) *why = std::move(s);
        return false;
    };
    // Index: every entry names a live point of its track and time, and every live point has exactly one entry.
    std::unordered_map<uint32_t, uint32_t> indexed;
    for (const auto& tp : tracks_) {
        const Track& t = *tp;
        auto visit = [&](const FlowIndexEntry& e) {
            const FlowPointData* p = flows_.get(e.point);
            if (!p) return fail("index entry of track " + std::to_string(t.index) + " names no live point");
            if (p->track != t.index || p->t != e.t) return fail("index entry does not match its point");
            if (++indexed[e.point] != 1) return fail("point indexed twice");
            return true;
        };
        for (const auto& blk : t.flow_index_.blocks())
            for (const FlowIndexEntry& e : blk)
                if (!visit(e)) return false;
        for (const FlowIndexEntry& e : t.flow_index_.pending)
            if (!visit(e)) return false;
    }
    if (indexed.size() != flows_.size()) return fail("live points without an index entry");
    // Chains: walk each id's chain both ways.
    std::unordered_map<uint64_t, size_t> ids;
    flows_.for_each([&](uint32_t, const FlowPointData& p) { ++ids[p.flow_id]; });
    size_t chained = 0;
    for (const auto& [id, n] : ids) {
        const FlowChain* c = flow_map_.find(id);
        if (!c) return fail("flow id without a chain");
        if (c->count != n) return fail("chain count differs from its points");
        uint32_t prev = kNone;
        size_t k = 0;
        for (uint32_t i = c->head; i != kNone; i = flows_[i].next) {
            const FlowPointData* p = flows_.get(i);
            if (!p) return fail("chain links a freed slot");
            if (p->flow_id != id) return fail("chain holds another id");
            if (p->prev != prev) return fail("prev link broken");
            prev = i;
            if (++k > n) return fail("chain longer than its count (cycle?)");
        }
        if (k != n || c->tail != prev) return fail("chain length / tail wrong");
        chained += k;
    }
    if (chained != flows_.size() || flow_map_.size() != ids.size()) return fail("ids or chains left over");
    // Nothing that should be gone before the everything horizon (where every check has run).
    // (With the zone looked up, not from the point's own fields as the sweeps decide: that shortcut must agree.)
    std::string left;
    flows_.for_each([&](uint32_t, const FlowPointData& p) {
        const Track& t = *tracks_[p.track];
        if (!left.empty() || t.dirty_ || p.t >= t.evicted_low_before_) return;
        const bool exact = p.bound == 2 ? p.t >= t.instants_evicted_before_ : find_zone_for_flow(p, nullptr) != nullptr;
        if (exact != flow_point_retained(p))
            left = "the eviction rule and the zone lookup disagree on a point (track " + std::to_string(p.track) +
                   ", t " + std::to_string(p.t) + ", bound " + std::to_string(p.bound) + ")";
        else if (p.t < t.evicted_before_ && !exact)
            left = "a point that is not retained is left before the eviction horizon (track " +
                   std::to_string(p.track) + ", t " + std::to_string(p.t) + ", bound " + std::to_string(p.bound) +
                   ", horizon " + std::to_string(t.evicted_before_) + ", swept to " +
                   std::to_string(t.flows_swept_before_) + ")";
    });
    if (!left.empty()) return fail(left);
    return true;
}

void TraceModel::drop_flow_point(uint32_t h) {
    FlowPointData& p = flows_[h];
    if (p.bound == 0) {  // bound points are Info
        count_severity(p.track, p.severity(), false);
        if (p.severity() != proto::Severity::Info && p.track < tracks_.size() && tracks_[p.track]->flow_problems_ > 0)
            --tracks_[p.track]->flow_problems_;
    }
    // The chain is looked up per point: an erase moves other entries of the table.
    if (FlowChain* c = flow_map_.find(p.flow_id)) {
        if (p.prev != kNone) flows_[p.prev].next = p.next;
        else c->head = p.next;
        if (p.next != kNone) flows_[p.next].prev = p.prev;
        else c->tail = p.prev;
        if (c->count > 0) --c->count;
        if (c->count == 0) flow_map_.erase(p.flow_id);
    }
    flows_.free(h);
    ++evicted_flow_points_;
}

// Index entries are not removed with their slice zone: front blocks whose slices are all gone are dropped here. A
// block with one retained slice stays whole (slices of several threads interleave, and threads are evicted at their
// own pace), so an index can hold up to a block of stale entries more than needed; lookups skip them.
void TraceModel::prune_slices(Track& t) {
    auto& ix = t.slice_index_;
    // Retained for sure when the slice ends at or after the thread's low horizon (nothing that ends there was
    // evicted; the horizon in effect: a thread a step did not visit had nothing that ended before it), and while the
    // thread has unmerged data; otherwise its zone is looked up (low steps evict slices below the level threshold,
    // so a slice after the horizon of everything may be gone too: its fiber must not wait for that horizon).
    auto retained = [&](const FiberSliceEntry& e) {
        if (e.thread >= tracks_.size()) return false;
        const Track& th = *tracks_[e.thread];
        return e.end >= evicted_low_before(th) || th.dirty_ || fiber_slice_ref(t.index, e).valid();
    };
    // (The newest entry of a front block is the likeliest to be retained: test it first.)
    while (!ix.blocks().empty() && !retained(ix.blocks().front().back()) &&
           std::none_of(ix.blocks().front().begin(), ix.blocks().front().end(), retained))
        ix.pop_front_block();
}

uint64_t TraceModel::total_zones() const {
    // Streams keep the sum of their tracks' counts: O(streams), not O(tracks) (the viewer asks every frame).
    uint64_t n = 0;
    for (const auto& s : streams_) n += s->zones_;
    return n;
}

uint64_t TraceModel::total_events() const {
    uint64_t n = 0;
    for (const auto& s : streams_) n += s->events_;
    return n;
}

uint64_t TraceModel::total_warnings() const {
    uint64_t n = 0;
    for (const auto& s : streams_) n += s->warnings_;
    return n;
}

uint64_t TraceModel::total_errors() const {
    uint64_t n = 0;
    for (const auto& s : streams_) n += s->errors_;
    return n;
}

}  // namespace svkt::reader
