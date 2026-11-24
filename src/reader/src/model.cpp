#include "model_internal.hpp"

#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <queue>
#include <utility>

namespace svkt::reader {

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
    flow_map_.clear();
    dirty_tracks_.clear();
    strings_ = StringTable();
    locs_.resize(1);
    loc_by_key_.clear();
    log_.clear();
    next_budget_check_ns_ = 0;
    budget_stuck_usage_ = 0;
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
    b += flows_.capacity() * sizeof(FlowPointData) + flow_map_.size() * 48;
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
    // Hysteresis: evict down to 90% so we do not evict on every check.
    evict_to(static_cast<size_t>(opt_.memory_budget_bytes / 10 * 9));
    const size_t after = cached_memory_;
    if (after > opt_.memory_budget_bytes) {
        if (budget_stuck_usage_ == 0) {
            size_t arena = 0, arena_live = 0;
            for (const auto& sp : streams_) {
                arena += sp->arena_bytes_;
                arena_live += sp->arena_live_;
            }
            char buf[300];
            std::snprintf(buf, sizeof(buf),
                          "memory budget: %zu MiB are held by data that cannot be evicted (newest blocks of live "
                          "tracks, track / flow / string tables; payload arena %zu MiB, %zu MiB of it in use)",
                          after >> 20, arena >> 20, arena_live >> 20);
            log(buf);
        }
        budget_stuck_usage_ = after;
    } else {
        budget_stuck_usage_ = 0;
    }
}

// A payload page is freed only once nothing on it is referenced, and the pages of a stream are shared by all its
// tracks. Eviction keeps the newest block of every live lane / series, so a slow track (a zone with args now and then)
// leaves one retained payload on almost every page that a fast track filled meanwhile: evicting the fast track's
// blocks then frees next to no arena memory (seen: 10.7 GiB held under a 1 GiB budget). This moves the payloads still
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

size_t TraceModel::evict_to(size_t target) {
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
    // Candidates: the oldest block of every lane / series. The newest block of a lane / series is kept while its
    // track (stream) is alive - it is being appended to; tracks that ended (TrackEnd: finished threads, fibers /
    // tasks) can be evicted completely. Priority: blocks below the level threshold first (mirrors producer tiers),
    // then oldest end time on the timeline.
    enum Kind : uint8_t { LaneK, OverflowK, InstantK, MessageK, FrameK, CounterK };
    struct Cand {
        int cls;
        int64_t end;  // timeline
        Kind kind;
        uint32_t owner;  // track or stream index
        uint32_t idx;    // lane / frame set / counter index
        bool operator>(const Cand& o) const { return cls != o.cls ? cls > o.cls : end > o.end; }
    };
    auto min_blocks = [](const Track& t) -> size_t { return t.ended || t.t_end != kTimeMax ? 1 : 2; };
    std::priority_queue<Cand, std::vector<Cand>, std::greater<Cand>> pq;
    auto push_lane = [&](const Track& t, uint32_t li, bool overflow) {
        const ZoneLane& l = overflow ? t.overflow_[li] : t.lanes_[li];
        if (l.blocks().empty() || l.blocks().size() < min_blocks(t)) return;
        const auto& b = l.blocks().front();
        int cls = b.max_level >= opt_.evict_level_threshold ? 1 : 0;
        pq.push(Cand{cls, streams_[t.stream]->to_timeline(b.max_end), overflow ? OverflowK : LaneK, t.index, li});
    };
    auto push_series_cand = [&](Kind k, uint32_t owner, uint32_t idx, int64_t end_local, uint32_t stream) {
        pq.push(Cand{1, streams_[stream]->to_timeline(end_local), k, owner, idx});
    };
    auto push_track_series = [&](const Track& t) {
        const auto& blocks = t.instants_.blocks();
        if (blocks.empty() || blocks.size() < min_blocks(t) || blocks.front().empty()) return;
        // Same level policy as zone blocks: a block holding an instant at or above the threshold goes last.
        uint8_t lvl = 0;
        for (const Instant& i : blocks.front()) lvl = std::max(lvl, i.level);
        const int cls = lvl >= opt_.evict_level_threshold ? 1 : 0;
        pq.push(Cand{cls, streams_[t.stream]->to_timeline(blocks.front().back().t), InstantK, t.index, 0});
    };
    auto push_stream_series = [&](const Stream& s) {
        if (s.messages_.blocks().size() >= 2)
            push_series_cand(MessageK, s.index, 0, s.messages_.blocks().front().back().t, s.index);
        for (uint32_t i = 0; i < s.frames_.size(); ++i)
            if (s.frames_[i].marks.blocks().size() >= 2)
                push_series_cand(FrameK, s.index, i, s.frames_[i].marks.blocks().front().back().t, s.index);
        for (uint32_t i = 0; i < s.counters_.size(); ++i)
            if (s.counters_[i].samples_.blocks().size() >= 2)
                push_series_cand(CounterK, s.index, i, s.counters_[i].samples_.blocks().front().back().t, s.index);
    };
    for (const auto& tp : tracks_) {
        for (uint32_t i = 0; i < tp->lanes_.size(); ++i) push_lane(*tp, i, false);
        for (uint32_t i = 0; i < tp->overflow_.size(); ++i) push_lane(*tp, i, true);
        push_track_series(*tp);
    }
    for (const auto& sp : streams_) push_stream_series(*sp);

    bool evicted_any = false;
    std::vector<Zone> zones;
    std::vector<Instant> insts;
    std::vector<LogMessage> msgs;
    while (usage > target && !pq.empty()) {
        Cand c = pq.top();
        pq.pop();
        size_t before = 0, after = 0;
        Stream& owner_stream = c.kind == LaneK || c.kind == OverflowK || c.kind == InstantK
                                   ? *streams_[tracks_[c.owner]->stream]
                                   : *streams_[c.owner];
        const size_t arena_before = owner_stream.arena_bytes_;
        if (c.kind == LaneK || c.kind == OverflowK) {
            Track& t = *tracks_[c.owner];
            Stream& s = *streams_[t.stream];
            ZoneLane& l = c.kind == LaneK ? t.lanes_[c.idx] : t.overflow_[c.idx];
            if (l.blocks().empty() || l.blocks().size() < min_blocks(t)) continue;
            before = l.memory_bytes();
            zones.clear();
            int64_t end = l.blocks().front().max_end;
            l.pop_front_block(&zones);
            for (const Zone& z : zones) {
                release_payload(s, z.payload);
                count_severity(t.index, z.severity(), false);
            }
            t.zone_count_ -= std::min<uint64_t>(t.zone_count_, zones.size());
            s.zones_ -= std::min<uint64_t>(s.zones_, zones.size());
            // Before this time the track's data is incomplete (other depths may still be fully present).
            t.evicted_before_ = std::max(t.evicted_before_, end);
            after = l.memory_bytes();
            push_lane(t, c.idx, c.kind == OverflowK);
        } else if (c.kind == InstantK) {
            Track& t = *tracks_[c.owner];
            Stream& s = *streams_[t.stream];
            const auto& blocks = t.instants_.blocks();
            if (blocks.empty() || blocks.size() < min_blocks(t) || blocks.front().empty()) continue;
            before = t.instants_.memory_bytes();
            insts.clear();
            int64_t end = blocks.front().back().t;
            t.instants_.pop_front_block(&insts);
            for (const Instant& i : insts) {
                release_payload(s, i.payload);
                count_severity(t.index, i.severity(), false);
            }
            t.evicted_before_ = std::max(t.evicted_before_, end);
            t.instants_evicted_before_ = std::max(t.instants_evicted_before_, end);
            after = t.instants_.memory_bytes();
            push_track_series(t);
        } else if (c.kind == MessageK) {
            Stream& s = *streams_[c.owner];
            before = s.messages_.memory_bytes();
            msgs.clear();
            s.messages_.pop_front_block(&msgs);
            for (const LogMessage& m : msgs) {
                release_payload(s, m.payload);
                count_severity(m.track, m.severity(), false);
            }
            after = s.messages_.memory_bytes();
            if (s.messages_.blocks().size() >= 2)
                push_series_cand(MessageK, s.index, 0, s.messages_.blocks().front().back().t, s.index);
        } else if (c.kind == FrameK) {
            Stream& s = *streams_[c.owner];
            auto& fs = s.frames_[c.idx].marks;
            before = fs.memory_bytes();
            for (const FrameMark& fm : fs.blocks().front()) count_severity(fm.track, fm.severity(), false);
            fs.pop_front_block();
            after = fs.memory_bytes();
            if (fs.blocks().size() >= 2)
                push_series_cand(FrameK, s.index, c.idx, fs.blocks().front().back().t, s.index);
        } else {
            Stream& s = *streams_[c.owner];
            CounterSeries& cs = s.counters_[c.idx];
            before = cs.samples_.memory_bytes();
            // The summaries drop their front entry in step with the block; pop_front_block() shifts the dirty mark
            // likewise, so blocks that received samples since the last update_summary() (inside a history) are
            // still recomputed. min_value() / max_value() keep the evicted samples (their summary may be stale).
            for (const CounterSample& smp : cs.samples_.blocks().front()) {
                cs.fold_minmax(smp.v, smp.v);
                count_severity(smp.track, smp.severity(), false);
            }
            cs.samples_.pop_front_block();
            if (!cs.block_mm_.empty()) cs.block_mm_.erase(cs.block_mm_.begin());
            if (!cs.group_mm_.empty()) cs.group_mm_.erase(cs.group_mm_.begin());
            after = cs.samples_.memory_bytes();
            if (cs.samples_.blocks().size() >= 2)
                push_series_cand(CounterK, s.index, c.idx, cs.samples_.blocks().front().back().t, s.index);
        }
        evicted_any = true;
        // Pages that only retained payloads hold now are compacted before more data is evicted. The estimate counts
        // the arena pages freed (by the eviction or the compaction) exactly; the rest is re-measured when it says
        // the target is reached.
        compacted += compact_payloads(owner_stream);
        const size_t arena_after = owner_stream.arena_bytes_;
        usage -= std::min(usage, (before > after ? before - after : 0) +
                                     (arena_before > arena_after ? arena_before - arena_after : 0));
        if (usage <= target) usage = memory_usage();
    }
    if (!evicted_any && compacted != 0) {
        ++data_generation_;
        cached_memory_ = usage;
        char buf[160];
        std::snprintf(buf, sizeof(buf), "memory budget: compacted the payload arena by %zu KiB (now %zu MiB)",
                      compacted / 1024, usage >> 20);
        log(buf);
        return start > usage ? start - usage : 0;
    }
    if (evicted_any) {
        ++data_generation_;
        compact_flows();
        prune_slice_index();
        char buf[160];
        size_t now = memory_usage();
        std::snprintf(buf, sizeof(buf), "memory budget: evicted %zu KiB (now %zu MiB)",
                      (start > now ? start - now : 0) / 1024, now >> 20);
        log(buf);
        cached_memory_ = now;
        return start > now ? start - now : 0;
    }
    return 0;
}

// A flow point stays while what it belongs to is still present. Lanes are evicted block by block, so a sparse deep
// lane can reach far beyond the data still held at shallower depths: the track's horizon alone is not enough.
bool TraceModel::flow_point_retained(const FlowPointData& f) const {
    const Track& t = *tracks_[f.track];
    if (f.t >= t.evicted_before_) return true;
    if (f.bound == 2) return f.t >= t.instants_evicted_before_;  // bound to an instant
    if (t.dirty_) return true;                                   // unmerged data may still hold its zone
    return find_zone_for_flow(f, nullptr) != nullptr;            // its zone (bound) / a zone to bind to
}

// Drops flow points whose data was evicted and rebuilds the id map / track indices.
void TraceModel::compact_flows() {
    std::vector<uint8_t> keep(flows_.size(), 1);
    size_t dropped = 0;
    for (size_t i = 0; i < flows_.size(); ++i) {
        if (flow_point_retained(flows_[i])) continue;
        keep[i] = 0;
        ++dropped;
        if (flows_[i].bound == 0) count_severity(flows_[i].track, flows_[i].severity(), false);
    }
    if (dropped == 0) return;
    // The ingest epoch of every point lives in its track's index entry (dedupe of re-sent copies): carry it over.
    std::vector<uint32_t> epoch_of(flows_.size(), 0);
    for (auto& tp : tracks_) {
        const auto& ix = tp->flow_index_;
        for (const auto& blk : ix.blocks())
            for (const FlowIndexEntry& e : blk)
                if (e.point < epoch_of.size()) epoch_of[e.point] = e.epoch;
        for (const FlowIndexEntry& e : ix.pending)
            if (e.point < epoch_of.size()) epoch_of[e.point] = e.epoch;
    }
    std::vector<FlowPointData> kept;
    std::vector<uint32_t> kept_epoch;
    kept.reserve(flows_.size() - dropped);
    kept_epoch.reserve(flows_.size() - dropped);
    for (size_t i = 0; i < flows_.size(); ++i)
        if (keep[i]) {
            kept.push_back(flows_[i]);
            kept_epoch.push_back(epoch_of[i]);
        }
    evicted_flow_points_ += dropped;
    ++flow_generation_;
    flows_.clear();
    flow_map_.clear();
    for (auto& tp : tracks_) tp->flow_index_.clear();
    for (size_t k = 0; k < kept.size(); ++k) {
        FlowPointData& f = kept[k];
        f.next = kNone;
        uint32_t idx = static_cast<uint32_t>(flows_.size());
        flows_.push_back(f);
        FlowChain& c = flow_map_[f.flow_id];
        if (c.head == kNone) c.head = idx;
        else flows_[c.tail].next = idx;
        c.tail = idx;
        ++c.count;
        tracks_[f.track]->flow_index_.push(FlowIndexEntry{f.t, idx, kept_epoch[k]});
    }
    for (auto& tp : tracks_) tp->flow_index_.flush(0);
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
