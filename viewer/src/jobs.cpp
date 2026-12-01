#include "jobs.hpp"

#include "format.hpp"

#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cctype>

namespace svkt::viewer {

using namespace svkt::reader;

WorkBudget::WorkBudget(double ms) {
    const double ns = ms <= 0 ? 0.0 : ms * 1e6;
    deadline_ns_ = monotonic_ns() + static_cast<uint64_t>(std::min(ns, 1e15));
}

bool WorkBudget::expired() {
    if (expired_) return true;
    if ((++n_ & 511) == 0 && monotonic_ns() >= deadline_ns_) expired_ = true;
    return expired_;
}

// ---------------------------------------------------------------------------------------------------------------
// ZoneScan
// ---------------------------------------------------------------------------------------------------------------
void ZoneScan::reset(const TraceModel& m, const std::vector<uint32_t>& tracks, Range r) {
    tracks_ = tracks;
    if (tracks_.empty()) {
        tracks_.resize(m.tracks().size());
        for (uint32_t i = 0; i < tracks_.size(); ++i) tracks_[i] = i;
    }
    range_ = r;
    ti_ = 0;
    li_ = 0;
    lane_started_ = false;
    resume_begin_ = 0;
    resume_skip_ = 0;
    visited_ = 0;
}

double ZoneScan::progress() const {
    if (tracks_.empty()) return 1.0;
    return std::min(1.0, double(ti_) / double(tracks_.size()));
}

// ---------------------------------------------------------------------------------------------------------------
// StatsJob
// ---------------------------------------------------------------------------------------------------------------
uint64_t stats_data_version(const TraceModel& m) {
    uint64_t v = 1469598103934665603ull;
    auto mix = [&](uint64_t x) {
        v ^= x;
        v *= 1099511628211ull;
    };
    mix(m.total_zones());
    for (const auto& sp : m.streams()) mix(static_cast<uint64_t>(sp->display_offset()));
    return v;
}

void StatsJob::start(const TraceModel& m, const Params& p) {
    params_ = p;
    if (p.tracks.empty() && p.stream < m.streams().size()) {
        const auto& st = m.stream(p.stream).tracks();
        scan_.reset(m, st.empty() ? std::vector<uint32_t>{kNone} : st, ZoneScan::Range{p.t0, p.t1});
    } else {
        scan_.reset(m, p.tracks, ZoneScan::Range{p.t0, p.t1});
    }
    by_id_.clear();
    by_text_.clear();
    zones_ = 0;
    data_version_ = stats_data_version(m);
    started_ns_ = monotonic_ns();
    running_ = true;
}

bool StatsJob::advance(const TraceModel& m, double budget_ms) {
    if (!running_) return false;
    WorkBudget budget(budget_ms);
    const bool fibers = params_.include_fiber_slices;
    const bool clip = params_.clip;
    uint32_t clip_track = ~0u;  // the track l0 / l1 were computed for
    int64_t l0 = 0, l1 = 0;
    auto add = [](Acc& a, int64_t d) {
        ++a.count;
        a.total = sat_add(a.total, d);
        a.mn = std::min(a.mn, d);
        a.mx = std::max(a.mx, d);
        a.hist.add(d);
    };
    const bool finished = scan_.run(m, budget, [&](uint32_t ti, int32_t, const Zone& z) {
        const bool fiber = (z.flags & zflags::FiberSlice) != 0;
        if (fiber && !fibers) return;
        int64_t d = z.duration();
        if (clip) {
            if (ti != clip_track) {  // (the scan visits only zones of streams with local times in the range)
                clip_track = ti;
                if (!m.stream(m.track(ti).stream).local_range(params_.t0, params_.t1, l0, l1)) {
                    l0 = kTimeMax;  // (not reached) clipped to nothing
                    l1 = kTimeMin;
                }
            }
            d = sat_sub(std::min(z.end, l1), std::max(z.begin, l0));
            if (d < 0) d = 0;
        }
        ++zones_;
        if (fiber && !z.name) add(by_text_[std::string(m.zone_name(z))], d);
        else add(by_id_[m.zone_name_id(z)], d);
    });
    if (!finished) return false;
    // Merge by text (placeholder ids resolved later keep distinct ids with equal text).
    std::unordered_map<std::string, Acc> merged;
    auto merge_into = [](Acc& dst, const Acc& a) {
        dst.count += a.count;
        dst.total = sat_add(dst.total, a.total);
        dst.mn = std::min(dst.mn, a.mn);
        dst.mx = std::max(dst.mx, a.mx);
        dst.hist.merge(a.hist);
    };
    for (auto& [id, a] : by_id_) merge_into(merged[std::string(m.str(id))], a);
    for (auto& [name, a] : by_text_) merge_into(merged[name], a);
    results_.clear();
    results_.reserve(merged.size());
    for (auto& [name, a] : merged) {
        StatsRow r;
        r.unnamed = name.empty();
        r.name = r.unnamed ? std::string("<unnamed>") : name;
        r.count = a.count;
        r.total_ns = a.total;
        r.min_ns = a.count ? a.mn : 0;
        r.max_ns = a.mx;
        r.hist = std::move(a.hist);
        results_.push_back(std::move(r));
    }
    std::sort(results_.begin(), results_.end(), [](const StatsRow& a, const StatsRow& b) {
        return a.total_ns != b.total_ns ? a.total_ns > b.total_ns : a.name < b.name;
    });
    by_id_.clear();
    by_text_.clear();
    result_params_ = params_;
    result_zones_ = zones_;
    last_ms_ = double(monotonic_ns() - started_ns_) / 1e6;
    running_ = false;
    has_results_ = true;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// FindJob
// ---------------------------------------------------------------------------------------------------------------
namespace {

// text == needle_lower, ignoring the case of text (as icontains does).
bool iequals(std::string_view text, std::string_view needle_lower) {
    if (text.size() != needle_lower.size()) return false;
    for (size_t i = 0; i < text.size(); ++i)
        if (static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))) != needle_lower[i]) return false;
    return true;
}

}  // namespace

bool arg_matches(const Arg& a, std::string_view needle, bool exact) {
    // Strings are compared in place; only a number is formatted (as the panels show it).
    std::string number;
    std::string_view value = a.s;
    if (a.type != proto::ArgType::StrInline && a.type != proto::ArgType::StrId) {
        number = format_arg_value(a);
        value = number;
    }
    const std::string_view key = a.key;
    if (exact) {
        if (iequals(key, needle) || iequals(value, needle)) return true;
        return needle.size() == key.size() + 1 + value.size() && needle[key.size()] == '=' &&
               iequals(key, needle.substr(0, key.size())) && iequals(value, needle.substr(key.size() + 1));
    }
    if (icontains(key, needle) || icontains(value, needle)) return true;
    // "key=value": the query spans the '=', so its left part ends the key and its right part starts the value. Keys
    // and values may hold a '=' themselves: every '=' of the query is tried.
    for (size_t eq = needle.find('='); eq != std::string_view::npos; eq = needle.find('=', eq + 1)) {
        const std::string_view left = needle.substr(0, eq), right = needle.substr(eq + 1);
        if (left.size() <= key.size() && right.size() <= value.size() &&
            iequals(key.substr(key.size() - left.size()), left) && iequals(value.substr(0, right.size()), right))
            return true;
    }
    return false;
}

void FindJob::clear() {
    running_ = false;
    has_results_ = false;
    hits_.clear();
    total_ = 0;
    by_arg_ = 0;
    query_.clear();
    by_name_ = false;
    min_severity_ = proto::Severity::Info;
    ++generation_;
}

void FindJob::start(const TraceModel& m, const std::string& query, bool exact, bool include_fiber_slices, Keep keep,
                    bool include_args, std::vector<uint32_t> skip_streams, proto::Severity min_severity) {
    query_ = query;
    skip_streams_ = std::move(skip_streams);
    needle_ = to_lower_ascii(query);
    exact_ = exact;
    fibers_ = include_fiber_slices;
    args_ = include_args;
    by_name_ = false;
    keep_ = keep;
    min_severity_ = min_severity;
    begin(m);
}

void FindJob::start_name(const TraceModel& m, const std::string& name, bool include_fiber_slices, Keep keep,
                         std::vector<uint32_t> skip_streams, proto::Severity min_severity) {
    query_ = name;
    skip_streams_ = std::move(skip_streams);
    needle_.clear();
    exact_ = true;
    fibers_ = include_fiber_slices;
    args_ = false;
    by_name_ = true;
    keep_ = keep;
    min_severity_ = min_severity;
    begin(m);
}

void FindJob::restart(const TraceModel& m, Keep keep, std::vector<uint32_t> skip_streams) {
    keep_ = keep;
    skip_streams_ = std::move(skip_streams);
    begin(m);
}

void FindJob::begin(const TraceModel& m) {
    match_.assign(m.strings().size(), int8_t(-1));
    hits_.clear();
    total_ = 0;
    by_arg_ = 0;
    total_ns_ = 0;
    min_ns_ = kTimeMax;
    max_ns_ = 0;
    std::vector<uint32_t> tracks;  // (empty = all)
    const bool by_severity = min_severity_ != proto::Severity::Info;
    if (!skip_streams_.empty() || by_severity) {
        // Skipped processes, and with a severity filter the tracks without such items (O(1) counts per track).
        for (uint32_t ti = 0; ti < m.tracks().size(); ++ti) {
            const Track& t = m.track(ti);
            if (by_severity && t.severity_count(min_severity_) == 0) continue;
            if (!std::binary_search(skip_streams_.begin(), skip_streams_.end(), t.stream)) tracks.push_back(ti);
        }
        if (tracks.empty()) {  // nothing to search
            min_ns_ = 0;
            running_ = false;
            has_results_ = true;
            ++generation_;
            return;
        }
    }
    scan_.reset(m, tracks, ZoneScan::Range{});
    running_ = active();
    has_results_ = !running_;
    if (!running_) min_ns_ = 0;
    ++generation_;
}

bool FindJob::name_matches(const TraceModel& m, uint32_t id) {
    if (id >= match_.size()) match_.resize(std::max<size_t>(id + 1, m.strings().size()), int8_t(-1));
    int8_t& c = match_[id];
    if (c < 0) {
        std::string_view text = m.str(id);
        c = by_name_ ? int8_t(text == query_)
            : exact_ ? int8_t(to_lower_ascii(text) == needle_)
                     : int8_t(icontains(text, needle_));
    }
    return c != 0;
}

bool FindJob::advance(const TraceModel& m, double budget_ms) {
    if (!running_) return false;
    WorkBudget budget(budget_ms);
    // before(a, b): a comes first in the keep order. Once kMaxHits are kept, hits_ is a heap whose front is the
    // last kept hit in that order, and a match that comes before it replaces it.
    const Keep keep = keep_;
    const auto before = [keep](const FindHit& a, const FindHit& b) {
        switch (keep) {
            case Keep::Latest: return a.begin_tl > b.begin_tl;
            case Keep::Shortest: return a.duration < b.duration;
            case Keep::Longest: return a.duration > b.duration;
            default: return a.begin_tl < b.begin_tl;
        }
    };
    const bool any_name = !by_name_ && needle_.empty();  // (a severity filter alone)
    const auto min_sev = uint8_t(min_severity_);
    const bool finished = scan_.run(m, budget, [&](uint32_t ti, int32_t lane, const Zone& z) {
        if (uint8_t(z.severity()) < min_sev) return;
        const bool fiber = (z.flags & zflags::FiberSlice) != 0;
        uint32_t nid = 0;
        bool by_name = false;
        if (fiber) {
            if (!fibers_) return;
            if (z.name) {
                nid = m.strings().canonical(z.name);
                by_name = any_name || name_matches(m, nid);
            } else {
                std::string_view n = m.zone_name(z);
                by_name = any_name || (by_name_ ? n == query_ : exact_ ? iequals(n, needle_) : icontains(n, needle_));
            }
        } else {
            nid = m.zone_name_id(z);
            by_name = any_name || name_matches(m, nid);
        }
        const Track& t = m.track(ti);
        if (!by_name) {
            // Its arguments (most zones have none: payload 0).
            if (!args_ || !z.payload) return;
            bool found = false;
            m.for_each_arg(t.stream, z.payload, [&](const Arg& a) {
                found = viewer::arg_matches(a, needle_, exact_);
                return !found;
            });
            if (!found) return;
            ++by_arg_;
        }
        ++total_;
        const int64_t d = z.duration();
        total_ns_ = sat_add(total_ns_, d);
        min_ns_ = std::min(min_ns_, d);
        max_ns_ = std::max(max_ns_, d);
        const Stream& s = m.stream(t.stream);
        FindHit h;
        h.by_arg = !by_name;
        h.ref = ZoneRef{ti, lane, z.begin};
        h.begin_tl = s.to_timeline(z.begin);
        h.end_tl = s.to_timeline(z.end);
        h.duration = d;
        h.name = nid;
        h.depth = z.depth;
        h.severity = z.severity();
        if (hits_.size() < kMaxHits) {
            hits_.push_back(h);
            if (hits_.size() == kMaxHits) std::make_heap(hits_.begin(), hits_.end(), before);
        } else if (before(h, hits_.front())) {
            std::pop_heap(hits_.begin(), hits_.end(), before);
            hits_.back() = h;
            std::push_heap(hits_.begin(), hits_.end(), before);
        }
    });
    if (!finished) return false;
    std::sort(hits_.begin(), hits_.end(), [](const FindHit& a, const FindHit& b) {
        return a.begin_tl != b.begin_tl ? a.begin_tl < b.begin_tl : a.ref.track < b.ref.track;
    });
    if (total_ == 0) min_ns_ = 0;
    running_ = false;
    has_results_ = true;
    ++generation_;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// MessageIndex
// ---------------------------------------------------------------------------------------------------------------
void MessageIndex::set_filter(const std::string& text, uint8_t min_level, proto::Severity min_severity) {
    std::string f = to_lower_ascii(text);
    if (f == filter_ && min_level == min_level_ && min_severity == min_severity_) return;
    filter_ = std::move(f);
    min_level_ = min_level;
    min_severity_ = min_severity;
    dirty_ = true;
}

uint64_t MessageIndex::signature(const TraceModel& m) const {
    // Changes whenever messages are added or evicted, or alignment/offsets move them on the timeline.
    uint64_t sig = 1469598103934665603ull;
    auto mix = [&](uint64_t v) {
        sig ^= v;
        sig *= 1099511628211ull;
    };
    for (const auto& sp : m.streams()) {
        mix(sp->messages().size());
        mix(sp->messages().evict_generation());
        mix(static_cast<uint64_t>(sp->display_offset()));
    }
    return sig;
}

void MessageIndex::update(const TraceModel& m, double budget_ms, double min_interval_ms) {
    const uint64_t now = monotonic_ns();
    if (!building_) {
        const uint64_t sig = signature(m);
        if (sig == built_sig_ && !dirty_) return;
        // New data alone: throttle full rebuilds.
        if (!dirty_ && double(now - last_build_ns_) < min_interval_ms * 1e6) return;
        building_ = true;
        merging_ = false;
        dirty_ = false;
        pending_sig_ = sig;
        bs_ = 0;
        bi_ = 0;
        per_stream_.assign(m.streams().size(), {});
    }
    WorkBudget budget(budget_ms);
    if (merging_) {
        if (!merge_step(budget)) return;
        finish_build(m);
        return;
    }
    // A stream added mid-build is picked up by the next rebuild (the signature changes).
    while (bs_ < per_stream_.size() && bs_ < m.streams().size()) {
        const Stream& s = m.stream(static_cast<uint32_t>(bs_));
        const auto& msgs = s.messages();
        auto& out = per_stream_[bs_];
        if (bi_ < msgs.size()) {
            auto p = msgs.pos_of(bi_);
            for (; msgs.valid(p); msgs.next(p), ++bi_) {
                if (budget.expired()) return;
                const LogMessage& lm = msgs.at(p);
                if (lm.level < min_level_ || uint8_t(lm.severity()) < uint8_t(min_severity_)) continue;
                if (!filter_.empty() && !icontains(m.message_text(s.index, lm), filter_)) continue;
                out.push_back(MessageRow{s.to_timeline(lm.t), s.index, bi_, lm.t, lm.track, lm.hash});
            }
        }
        ++bs_;
        bi_ = 0;
    }
    // Merge the per-stream lists (each already sorted by time) into one list ordered by timeline time - also within
    // the budget (millions of messages would otherwise stall one frame on every rebuild).
    merging_ = true;
    merge_pos_.assign(per_stream_.size(), 0);
    next_rows_.clear();
    size_t total = 0;
    for (auto& v : per_stream_) total += v.size();
    next_rows_.reserve(total);
    if (!merge_step(budget)) return;
    finish_build(m);
}

bool MessageIndex::merge_step(WorkBudget& budget) {
    // Ties keep stream order, then per-stream order (the order a stable sort of the concatenation gives).
    const size_t k = per_stream_.size();
    for (;;) {
        size_t best = k;
        int64_t bt = 0;
        for (size_t i = 0; i < k; ++i) {
            if (merge_pos_[i] >= per_stream_[i].size()) continue;
            const int64_t t = per_stream_[i][merge_pos_[i]].t_tl;
            if (best == k || t < bt) {
                best = i;
                bt = t;
            }
        }
        if (best == k) return true;
        // Copy the whole run of this stream that precedes every other stream's head.
        int64_t limit = kTimeMax;
        bool limit_inclusive = true;  // equal times: the lower stream index goes first
        for (size_t i = 0; i < k; ++i) {
            if (i == best || merge_pos_[i] >= per_stream_[i].size()) continue;
            const int64_t t = per_stream_[i][merge_pos_[i]].t_tl;
            if (t < limit) {
                limit = t;
                limit_inclusive = i > best;
            } else if (t == limit && i < best) {
                limit_inclusive = false;
            }
        }
        const auto& v = per_stream_[best];
        size_t& p = merge_pos_[best];
        while (p < v.size() && (v[p].t_tl < limit || (limit_inclusive && v[p].t_tl == limit))) {
            next_rows_.push_back(v[p++]);
            if (budget.expired()) return false;
        }
    }
}

void MessageIndex::finish_build(const TraceModel& m) {
    rows_.swap(next_rows_);
    next_rows_.clear();
    next_rows_.shrink_to_fit();
    merging_ = false;
    merge_pos_.clear();
    per_stream_.clear();
    built_sig_ = pending_sig_;
    seen_total_ = 0;
    for (const auto& sp : m.streams()) seen_total_ += sp->messages().size();
    last_build_ns_ = monotonic_ns();
    building_ = false;
}

const LogMessage* MessageIndex::resolve(const TraceModel& m, const MessageRow& r) {
    if (r.stream >= m.streams().size()) return nullptr;
    const auto& msgs = m.stream(r.stream).messages();
    auto same = [&](const LogMessage& lm) { return lm.t == r.t_local && lm.track == r.track && lm.hash == r.hash; };
    if (r.index < msgs.size()) {
        const LogMessage& lm = msgs[r.index];
        if (same(lm)) return &lm;
    }
    // Shifted: messages are sorted by time, so it is among those with its time (normally one or very few).
    int n = 0;
    for (auto p = msgs.lower_bound(r.t_local); msgs.valid(p) && n < 4096; msgs.next(p), ++n) {
        const LogMessage& lm = msgs.at(p);
        if (lm.t != r.t_local) break;
        if (same(lm)) return &lm;
    }
    return nullptr;
}

size_t MessageIndex::row_near(int64_t t_tl) const {
    if (rows_.empty()) return 0;
    auto it =
        std::lower_bound(rows_.begin(), rows_.end(), t_tl, [](const MessageRow& r, int64_t t) { return r.t_tl < t; });
    if (it == rows_.end()) return rows_.size() - 1;
    return static_cast<size_t>(it - rows_.begin());
}

}  // namespace svkt::viewer
