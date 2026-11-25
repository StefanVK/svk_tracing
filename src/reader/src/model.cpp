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

namespace {
void prefetch(const void* p) {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    if (p) _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0);
#elif defined(__GNUC__)
    if (p) __builtin_prefetch(p);
#else
    (void)p;
#endif
}
}  // namespace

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

uint32_t TraceModel::get_track(uint32_t stream, uint64_t track_id) {
    Stream& s = stream_mut(stream);
    auto it = s.track_by_id_.find(track_id);
    if (it != s.track_by_id_.end()) return it->second;
    auto t = std::make_unique<Track>();
    t->index = static_cast<uint32_t>(tracks_.size());
    t->stream = stream;
    t->id = track_id;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "track 0x%" PRIx64, track_id);
    t->name = buf;
    s.track_by_id_.emplace(track_id, t->index);
    s.tracks_.push_back(t->index);
    tracks_.push_back(std::move(t));
    return tracks_.back()->index;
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
uint32_t TraceModel::alloc_payload(Stream& s, const uint8_t* data, size_t n) {
    if (n + 4 > kPageSize) return 0;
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
        if (s.cur_page_ != 0) {
            Stream::Page& old = s.pages_[s.cur_page_];
            if (old.refs == 0 && old.data) {
                old.data.reset();
                s.arena_bytes_ -= old.cap;
                s.free_pages_.push_back(s.cur_page_);
            }
        }
        s.cur_page_ = idx;
        return true;
    };
    if (s.cur_page_ == 0 || s.pages_[s.cur_page_].used + n + 4 > s.pages_[s.cur_page_].cap) {
        if (!open_new_page()) return 0;
    }
    Stream::Page& p = s.pages_[s.cur_page_];
    uint32_t off = p.used;
    uint32_t len = static_cast<uint32_t>(n);
    std::memcpy(p.data.get() + off, &len, 4);
    if (n) std::memcpy(p.data.get() + off + 4, data, n);
    p.used += static_cast<uint32_t>(n + 4);
    p.live += static_cast<uint32_t>(n + 4);
    s.arena_live_ += n + 4;
    ++p.refs;
    return (s.cur_page_ << kPageBits) | off;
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
        if (page != s.cur_page_) {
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
size_t TraceModel::memory_usage() const {
    size_t b = strings_.memory_bytes() + locs_.capacity() * sizeof(LocInfo) + loc_by_key_.size() * 64;
    b += flows_.capacity() * sizeof(FlowPointData) + flow_map_.memory_bytes();
    for (const auto& tp : tracks_) {
        const Track& t = *tp;
        b += sizeof(Track) + t.name.capacity();
        for (const auto& l : t.lanes_) b += sizeof(ZoneLane) + l.memory_bytes();
        for (const auto& l : t.overflow_) b += sizeof(ZoneLane) + l.memory_bytes();
        b += t.instants_.memory_bytes() + t.flow_index_.memory_bytes() + t.slice_index_.memory_bytes();
        b += (t.open_.capacity() + t.overflow_pending_.capacity()) * sizeof(Zone);
        b += t.tiers_.capacity() * sizeof(TierRange) +
             (t.dropped_.capacity() + t.dropped_pending_.capacity()) * sizeof(DroppedRange);
    }
    for (const auto& sp : streams_) {
        const Stream& s = *sp;
        b += sizeof(Stream) + s.arena_bytes_ + s.pages_.capacity() * sizeof(Stream::Page);
        b += s.messages_.memory_bytes();
        for (const auto& f : s.frames_) b += f.marks.memory_bytes();
        for (const auto& c : s.counters_) {
            b += c.samples_.memory_bytes() + c.block_mm_.capacity() * sizeof(CounterSeries::MinMax);
            for (const auto& g : c.group_mm_) b += g.capacity() * sizeof(CounterSeries::MinMax);
        }
        b += s.track_by_id_.size() * 32 + s.clock.memory_bytes();
    }
    return b;
}

void TraceModel::set_memory_budget(uint64_t bytes, uint8_t level_threshold) {
    opt_.memory_budget_bytes = bytes;
    opt_.evict_level_threshold = level_threshold;
}

void TraceModel::enforce_budget() {
    if (opt_.memory_budget_bytes == 0 || !any_live()) return;
    // memory_usage() walks every track, lane and series: not every frame. The interval adapts to its cost so that
    // models with very many tracks spend at most about 5 percent of the time on it.
    const uint64_t t0 = monotonic_ns();
    if (t0 < next_budget_check_ns_) return;
    const size_t usage = memory_usage();
    const uint64_t t1 = monotonic_ns();
    next_budget_check_ns_ = t1 + std::max<uint64_t>(200'000'000ull, (t1 - t0) * 20);
    cached_memory_ = usage;
    if (usage <= opt_.memory_budget_bytes) {
        budget_stuck_usage_ = 0;
        return;
    }
    // Nothing (enough) was evictable last time: retry only after the model grew noticeably.
    if (budget_stuck_usage_ != 0 && usage < budget_stuck_usage_ + budget_stuck_usage_ / 16) return;
    // Hysteresis: evict down to 90% so we do not evict on every check. The last second stays (a live view never
    // goes blank because the budget is too small for the data rate).
    constexpr int64_t kKeepRecentNs = 1'000'000'000;
    evict_to(static_cast<size_t>(opt_.memory_budget_bytes / 10 * 9), kKeepRecentNs);
    {
        const double ms = double(monotonic_ns() - t1) / 1e6;
        ++budget_stats_.calls;
        budget_stats_.last_ms = ms;
        budget_stats_.max_ms = std::max(budget_stats_.max_ms, ms);
        budget_stats_.total_ms += ms;
    }
    const size_t after = cached_memory_;
    if (after > opt_.memory_budget_bytes && evict_unfinished_) {
        next_budget_check_ns_ = 0;  // ran out of steps (wide time span): continue on the next ingest()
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
        if (i == s.cur_page_ || !p.data || p.refs == 0 || size_t(p.live) * 2 >= p.cap) continue;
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
        const uint32_t moved = alloc_payload(s, data, n);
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
    if (usage <= target) return 0;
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
        for (uint32_t ti : s.tracks_) {
            const Track& t = *tracks_[ti];
            // A lane's first zone ends first (overflow rows: about first; a later step catches the rest).
            for (const auto& l : t.lanes_)
                if (!l.empty()) first(l.blocks().front().z.front().end);
            for (const auto& l : t.overflow_)
                if (!l.empty()) first(l.blocks().front().z.front().end);
            if (!t.instants_.empty()) first(t.instants_.front().t);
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
    evict_unfinished_ = false;
    int64_t H = lo, L = lo;  // the horizons (timeline): everything / below the threshold evicted before them
    if (lo <= hi) {
        // Evict what ended before `limit`: without a recent span to keep, everything that ended by hi.
        const int64_t limit = keep_recent_ns > 0 ? sat_sub(hi, keep_recent_ns) : sat_add(hi, 1);
        const uint8_t thr = opt_.evict_level_threshold;
        L = std::min(std::max(low_done, H), std::max(limit, H));

        struct Pace {
            double rate = 0;   // bytes freed per ns by the last step of this kind (0: it freed nothing)
            int64_t step = 0;  // that step's length (0: none yet)
        } pace[2];
        for (int iter = 0; iter < 64 && usage > target && H < limit; ++iter) {
            const int64_t span = sat_sub(limit, H);
            const int64_t mid = sat_add(H, span / 2);
            const double min_step = std::max(1.0, double(span) / 256);
            const bool low = thr > 0 && double(sat_sub(mid, L)) >= min_step;
            Pace& p = pace[low ? 0 : 1];
            const int64_t from = low ? L : H;
            // Between the horizons only the data at or above the threshold is left: the steps of everything stop at
            // the low horizon (only low steps, paced by their own rate, enter the full data beyond it).
            const int64_t stop = low ? mid : (thr > 0 && L > H ? L : limit);
            const double room = double(sat_sub(stop, from));  // >= 1
            const double deficit = double(usage - target);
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
            evict_horizon(to, low ? thr : ZoneLane::kEvictAll);
            if (low) {
                L = to;
            } else {
                H = to;
                L = std::max(L, H);
            }
            evicted_any = true;
            // Pages that only retained payloads hold now are compacted before more data is evicted. The flow points
            // of evicted data go only at the end: compact_flows() rebuilds the flow tables, O(all points) (a call per
            // step made one eviction take over a second with 600K points). When they are a large part of the memory
            // the pacing still has to see what a step frees: `usage` leaves out what their compaction will free.
            for (auto& sp : streams_) compacted += compact_payloads(*sp);
            size_t flow_free = 0;
            if (flows_.capacity() * sizeof(FlowPointData) + flow_map_.memory_bytes() >= usage / 8) {
                flow_free = evicted_flow_bytes();
                prune_slice_index();
            }
            const size_t before = usage;
            usage = memory_usage();
            usage -= std::min(usage, flow_free);
            p.rate = before > usage ? double(before - usage) / double(step) : 0;
            p.step = step;
        }
        // Out of steps, not out of data: enforce_budget retries soon instead of backing off.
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
    compact_flows();
    prune_slice_index();
    const size_t now = memory_usage();
    char buf[200];
    std::snprintf(buf, sizeof(buf), "memory budget: evicted %zu KiB (now %zu MiB, holding the last %.1f s%s)",
                  (start > now ? start - now : 0) / 1024, now >> 20, double(sat_sub(hi, H)) / 1e9,
                  L > H ? ", the older part reduced to higher levels" : "");
    log(buf);
    cached_memory_ = now;
    return start > now ? start - now : 0;
}

void TraceModel::evict_horizon(int64_t h, uint8_t keep_level) {
    const bool all = keep_level == ZoneLane::kEvictAll;
    std::vector<Zone> zones;
    std::vector<Instant> insts;
    std::vector<LogMessage> msgs;
    std::vector<FrameMark> marks;
    for (auto& sp : streams_) {
        Stream& s = *sp;
        const int64_t lh = s.to_local(h);
        for (uint32_t ti : s.tracks_) {
            Track& t = *tracks_[ti];
            zones.clear();
            for (auto& l : t.lanes_) l.evict_before(lh, keep_level, &zones);
            for (auto& l : t.overflow_) l.evict_before(lh, keep_level, &zones);
            for (const Zone& z : zones) {
                release_payload(s, z.payload);
                count_severity(t.index, z.severity(), false);
            }
            t.zone_count_ -= std::min<uint64_t>(t.zone_count_, zones.size());
            s.zones_ -= std::min<uint64_t>(s.zones_, zones.size());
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
                t.evicted_low_level_ = keep_level;
            }
            t.evicted_low_before_ = std::max(t.evicted_low_before_, lh);
        }
        msgs.clear();
        s.messages_.evict_before(lh, [&](const LogMessage& m) { return all || m.level < keep_level; }, &msgs);
        for (const LogMessage& m : msgs) {
            release_payload(s, m.payload);
            count_severity(m.track, m.severity(), false);
        }
        if (all) {
            for (FrameSet& fs : s.frames_) {
                marks.clear();
                fs.marks.evict_before(lh, [](const FrameMark&) { return true; }, &marks);
                for (const FrameMark& fm : marks) count_severity(fm.track, fm.severity(), false);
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
}

// A flow point stays while what it belongs to is still present. Zones that began before a horizon but ended after it
// are kept, and the low horizon keeps zones at or above its level: before the horizons the zone has to be looked up.
bool TraceModel::flow_point_retained(const FlowPointData& f) const {
    const Track& t = *tracks_[f.track];
    if (f.bound == 2) return f.t >= t.instants_evicted_before_;  // bound to an instant
    // Zones that began at or after the horizons all ended after them (a zone-bound point's t is its zone's begin).
    if (f.t >= t.evicted_low_before_) return true;
    if (t.dirty_) return true;                         // unmerged data may still hold its zone
    return find_zone_for_flow(f, nullptr) != nullptr;  // its zone (bound) / a zone to bind to
}

// The points compact_flows() drops: all of them lie before their track's low eviction horizon (a point at or after it
// is retained, and the instant horizon is never ahead of it), and every point is in its track's time index exactly
// once (index entries carry the point number, so the index never merges two). Cost: the entries before the horizons.
template <class F>
void TraceModel::for_each_evicted_flow_point(F&& f) const {
    for (const auto& tp : tracks_) {
        const Track& t = *tp;
        const int64_t lim = t.evicted_low_before_;
        if (lim == kTimeMin) continue;
        auto visit = [&](const FlowIndexEntry& e) {
            if (e.point < flows_.size() && !flow_point_retained(flows_[e.point])) f(e.point);
        };
        for (const auto& blk : t.flow_index_.blocks()) {
            if (blk.empty() || blk.front().t >= lim) break;
            for (const FlowIndexEntry& e : blk) {
                if (e.t >= lim) break;
                visit(e);
            }
        }
        for (const FlowIndexEntry& e : t.flow_index_.pending)
            if (e.t < lim) visit(e);
    }
}

size_t TraceModel::evicted_flow_bytes() const {
    size_t n = 0;
    for_each_evicted_flow_point([&](uint32_t) { ++n; });
    if (n == 0 || flows_.empty()) return 0;
    n = std::min(n, flows_.size());
    // As memory_usage() counts them: the points' vector shrinks to the kept ones (its spare capacity goes too), the id
    // table is rebuilt for the ids estimated to remain, the index entries go one by one.
    const size_t kept = flows_.size() - n;
    const size_t map_after = FlowChainMap::bytes_for(kept_flow_ids_estimate(kept));
    const size_t map_now = flow_map_.memory_bytes();
    return (flows_.capacity() - kept) * sizeof(FlowPointData) + (map_now > map_after ? map_now - map_after : 0) +
           n * sizeof(FlowIndexEntry);
}

// Ids left when `kept` of the points remain: in proportion (the table is sized by ids, not points: a flow with many
// points has one entry). An underestimate only lets the rebuilt table grow once.
size_t TraceModel::kept_flow_ids_estimate(size_t kept) const {
    if (flows_.empty()) return 0;
    return std::min(kept, size_t(double(flow_map_.size()) * double(kept) / double(flows_.size())) + 1);
}

// Drops flow points whose data was evicted and rebuilds the id map / track indices with the kept points renumbered.
void TraceModel::compact_flows() {
    // remap: old point index -> new index; kNone = dropped.
    std::vector<uint32_t> remap;
    size_t dropped = 0;
    for_each_evicted_flow_point([&](uint32_t p) {
        if (remap.empty()) remap.assign(flows_.size(), 0);
        if (remap[p] == kNone) return;
        remap[p] = kNone;
        ++dropped;
        if (flows_[p].bound == 0) count_severity(flows_[p].track, flows_[p].severity(), false);
    });
    if (dropped == 0) return;
    const size_t ids_estimate = kept_flow_ids_estimate(flows_.size() - dropped);
    std::vector<FlowPointData> kept;
    kept.reserve(flows_.size() - dropped);
    for (size_t i = 0; i < flows_.size(); ++i) {
        if (remap[i] == kNone) continue;
        remap[i] = static_cast<uint32_t>(kept.size());
        kept.push_back(flows_[i]);
        kept.back().next = kNone;
    }
    evicted_flow_points_ += dropped;
    ++flow_generation_;
    // Fresh tables: the memory of the evicted points goes back (clear() keeps the capacity).
    flows_ = std::move(kept);
    flow_map_.reset();
    flow_map_.reserve(ids_estimate);
    constexpr size_t kAhead = 16;  // (a slot load is a cache miss: ~1.6x faster with the next ones in flight)
    for (size_t i = 0; i < flows_.size(); ++i) {
        if (i + kAhead < flows_.size()) prefetch(flow_map_.home_slot(flows_[i + kAhead].flow_id));
        const uint32_t idx = static_cast<uint32_t>(i);
        FlowChain& c = flow_map_[flows_[i].flow_id];
        if (c.head == kNone) c.head = idx;
        else flows_[c.tail].next = idx;
        c.tail = idx;
        ++c.count;
    }
    // The track indices keep their order and each entry its ingest epoch (dedupe of re-sent copies).
    for (auto& tp : tracks_) {
        BlockSeries<FlowIndexEntry>& ix = tp->flow_index_;
        if (ix.empty() && ix.pending.empty()) continue;
        BlockSeries<FlowIndexEntry> fresh;
        auto carry = [&](const FlowIndexEntry& e) {
            if (e.point < remap.size() && remap[e.point] != kNone)
                fresh.push(FlowIndexEntry{e.t, remap[e.point], e.epoch});
        };
        for (const auto& blk : ix.blocks())
            for (const FlowIndexEntry& e : blk) carry(e);
        for (const FlowIndexEntry& e : ix.pending) carry(e);
        fresh.flush(0);
        ix = std::move(fresh);
    }
}

// Index entries are not removed with their slice zone: front blocks whose slices are all gone are dropped here. A
// block with one retained slice stays whole (slices of several threads interleave, and threads are evicted at their
// own pace), so an index can hold up to a block of stale entries more than needed; lookups skip them.
void TraceModel::prune_slice_index() {
    for (auto& tp : tracks_) {
        Track& t = *tp;
        auto& ix = t.slice_index_;
        // Retained for sure from the thread's eviction horizon on, and while the thread has unmerged data.
        auto retained = [&](const FiberSliceEntry& e) {
            if (e.thread >= tracks_.size()) return false;
            const Track& th = *tracks_[e.thread];
            return e.t >= th.evicted_before_ || th.dirty_ || fiber_slice_ref(t.index, e).valid();
        };
        while (!ix.blocks().empty() && std::none_of(ix.blocks().front().begin(), ix.blocks().front().end(), retained))
            ix.pop_front_block();
    }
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
    for (const auto& t : tracks_) n += t->warnings_;
    return n;
}

uint64_t TraceModel::total_errors() const {
    uint64_t n = 0;
    for (const auto& t : tracks_) n += t->errors_;
    return n;
}

}  // namespace svkt::reader
