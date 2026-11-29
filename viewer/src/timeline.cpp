// Timeline: layout, view control, input handling. Drawing lives in timeline_draw.cpp.
#include "timeline.hpp"

#include "timeline_util.hpp"

#include <svkt/reader/platform.hpp>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <functional>

namespace svkt::viewer {

using namespace svkt::reader;

namespace {
constexpr double kMinNsPerPx = 0.002;  // ~500 px per ns
// Large enough that "fit all" can show any timeline range (the whole int64 range, 1.8e19 ns, fits in 50 px): a
// single outlier timestamp must not leave the fitted view showing only empty padding.
constexpr double kMaxNsPerPx = 4e17;
constexpr int kMaxAnimationFrames = 600;  // safety net: an animation always ends
constexpr double kZoomToRate = 14.0;      // zoom_to: 95% of the way in ~210 ms
constexpr double kWheelZoomRate = 24.0;   // wheel: 95% in ~125 ms, short enough not to feel laggy
constexpr double kWheelZoomStep = 0.85;   // view span factor per wheel notch (zoom in)
}  // namespace

Timeline::Timeline(TraceModel& model) : m_(model) {}

int64_t Timeline::view_end() const { return add_ns(start_, double(area_w_) * npp_); }

float Timeline::x_of(int64_t t) const {
    double d = span_ns(start_, t) / npp_;
    d = std::clamp(d, -1.0e7, 1.0e7);
    return area_x0_ + static_cast<float>(d);
}

int64_t Timeline::t_of(float x) const { return add_ns(start_, double(x - area_x0_) * npp_); }

std::string_view Timeline::fit_text(std::string_view s, float max_w) const {
    if (!(max_w > 0)) return s.substr(0, 0);
    const double chars = std::min(1e6, double(max_w) / double(min_glyph_w_)) + 2;
    return one_line(s.substr(0, utf8_prefix_bytes(s, static_cast<size_t>(chars))));
}

uint32_t Timeline::stream_color(uint32_t s) const {
    if (s >= m_.streams().size()) return 0x808080;
    return hash_color(m_.stream(s).info.instance_id ^ 0x5bd1e995ull, 0.55, 0.85);
}

std::string Timeline::track_label(uint32_t ti) const {
    if (ti >= m_.tracks().size()) return "?";
    const Track& t = m_.track(ti);
    const std::string_view name = t.is_fiber() ? fiber_full_name(t) : std::string_view(t.name);
    if (!name.empty()) {
        if (name.size() <= kMaxLabelBytes) return std::string(name);
        size_t n = kMaxLabelBytes;  // cut at a UTF-8 character boundary
        while (n > 0 && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) --n;
        return std::string(name.substr(0, n)) + "...";
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s 0x%llx", t.is_fiber() ? "fiber" : "track",
                  static_cast<unsigned long long>(t.id));
    return buf;
}

std::string_view Timeline::fiber_full_name(const Track& t) const {
    // Producers cut fiber names to 47 bytes at a UTF-8 character boundary: a shorter non-empty name is complete.
    constexpr size_t kMinCutName = 44;
    if (!t.name.empty() && t.name.size() < kMinCutName) return t.name;
    const Zone* z0 = nullptr;
    if (!t.lanes().empty() && !t.lanes()[0].empty()) z0 = &t.lanes()[0].at(ZoneLane::Pos{0, 0});
    else if (!t.open_zones().empty() && t.open_zones().front().depth == 0) z0 = &t.open_zones().front();
    if (!z0 || (z0->flags & zflags::FiberSlice)) return t.name;
    const std::string_view zn = m_.zone_name(*z0);
    if (zn.size() > t.name.size() && zn.substr(0, t.name.size()) == t.name) return zn;
    return t.name;
}

std::string Timeline::fiber_label(uint32_t ti) const {
    if (ti >= m_.tracks().size()) return "?";
    const Track& t = m_.track(ti);
    if (t.stream < groups_.size()) {
        const auto& life = groups_[t.stream].fiber_life;
        auto it = life.find(ti);
        if (it != life.end() && !it->second.label.empty()) return it->second.label;
    }
    if (t.name.empty() && fiber_full_name(t).empty()) return track_label(ti);
    return fiber_short_name(fiber_full_name(t));
}

bool Timeline::expand_fiber_group_of(uint32_t ti) {
    if (ti >= m_.tracks().size() || m_.track(ti).stream >= groups_.size()) return false;
    if (is_arranged(ti)) return false;  // laid out in the arranged section
    GroupState& g = groups_[m_.track(ti).stream];
    auto it = g.fiber_life.find(ti);
    if (it == g.fiber_life.end() || it->second.group >= g.fiber_groups.size()) {
        // Not packed yet (re-packing is rate-limited while data arrives): re-pack at the next layout. Not for a fiber
        // that packing leaves out (retired, nothing to show, or no known lifetime: a message on a fiber without
        // zones): a re-pack would not show it either, and the reveal asks every frame while it animates.
        Interval life;
        if (g.pack_sig == ~0ull || !fiber_packable(m_.track(ti), m_.stream(m_.track(ti).stream), life)) return false;
        g.pack_sig = ~0ull;
        layout_dirty_ = true;
        return true;
    }
    const GroupState::FiberGroup& fg = g.fiber_groups[it->second.group];
    if (g.band_gen == layout_gen_ && fg.layout_band) {  // in the pinned band: only the group itself opens
        if (fiber_group_open(g, fg)) return false;
        g.fiber_group_open[fg.key] = true;
        layout_dirty_ = true;
        return true;
    }
    if (!g.fibers_collapsed && fiber_group_open(g, fg)) return false;
    g.fibers_collapsed = false;
    g.fiber_group_open[fg.key] = true;
    layout_dirty_ = true;
    return true;
}

bool Timeline::fiber_group_open(const GroupState& g, const GroupState::FiberGroup& fg) const {
    auto it = g.fiber_group_open.find(fg.key);
    if (it != g.fiber_group_open.end()) return it->second;
    return fg.peak <= settings.fiber_group_auto_open;
}

// ---- Thread groups ----
std::vector<Timeline::ThreadGroupInfo> Timeline::thread_groups(uint32_t si) const {
    std::vector<ThreadGroupInfo> out;
    if (si >= groups_.size()) return out;
    const GroupState& g = groups_[si];
    const bool current = g.layout_gen == layout_gen_;
    for (const GroupState::ThreadGroup& tg : g.thread_groups)
        out.push_back(ThreadGroupInfo{tg.name, static_cast<uint32_t>(tg.members.size()), current ? tg.shown : 0,
                                      thread_group_open(si, tg.name), current && tg.laid_out, tg.y});
    return out;
}

bool Timeline::thread_group_open(uint32_t si, std::string_view name) const {
    return si >= groups_.size() || !groups_[si].thread_group_closed.contains(name);
}

void Timeline::set_thread_group_open(uint32_t si, std::string_view name, bool open) {
    if (si >= groups_.size()) return;
    auto& closed = groups_[si].thread_group_closed;
    if (open) {
        if (auto it = closed.find(name); it != closed.end()) closed.erase(it);
    } else {
        closed.emplace(name);
    }
    layout_dirty_ = true;
}

void Timeline::set_thread_groups_open(uint32_t si, bool open) {
    if (si >= groups_.size()) return;
    for (const GroupState::ThreadGroup& tg : groups_[si].thread_groups) set_thread_group_open(si, tg.name, open);
}

bool Timeline::expand_thread_group_of(uint32_t ti) {
    if (ti >= m_.tracks().size() || is_arranged(ti) || (ti < track_band_.size() && track_band_[ti])) return false;
    const Track& t = m_.track(ti);
    if (t.is_fiber() || t.stream >= groups_.size()) return false;
    auto& closed = groups_[t.stream].thread_group_closed;
    auto it = closed.find(std::string_view(t.name));
    if (it == closed.end()) return false;
    closed.erase(it);
    layout_dirty_ = true;
    return true;
}
// ---- end thread groups ----

// ---------------------------------------------------------------------------------------------------------------
// Track filter
// ---------------------------------------------------------------------------------------------------------------
static bool track_has_data(const Track& t) {
    return t.zone_count() > 0 || !t.instants().empty() || !t.open_zones().empty() || !t.flow_points().empty();
}

std::string Timeline::filter_key(uint32_t ti) const {
    if (ti >= m_.tracks().size()) return {};
    const Track& t = m_.track(ti);
    if (!t.is_fiber()) return track_label(ti);
    // The group the fiber is shown in (its key can differ from a fresh computation until the next re-pack).
    if (t.stream < groups_.size()) {
        const GroupState& g = groups_[t.stream];
        auto it = g.fiber_life.find(ti);
        if (it != g.fiber_life.end() && it->second.group < g.fiber_groups.size())
            return g.fiber_groups[it->second.group].key;
    }
    const std::string_view full = fiber_full_name(t);
    return full.empty() ? std::string("(unnamed)") : fiber_group_key(full);
}

bool Timeline::name_hidden(bool fiber, std::string_view name) const {
    const auto& set = fiber ? hidden_fibers_ : hidden_threads_;
    return !set.empty() && set.find(name) != set.end();
}

void Timeline::set_name_hidden(bool fiber, std::string_view name, bool hidden) {
    auto& set = fiber ? hidden_fibers_ : hidden_threads_;
    if (hidden) {
        if (!set.emplace(name).second) return;
    } else {
        auto it = set.find(name);
        if (it == set.end()) return;
        set.erase(it);
    }
    ++filter_serial_;
    layout_dirty_ = true;
}

namespace {

bool list_has(const std::vector<std::string>& v, std::string_view name) {
    return std::find(v.begin(), v.end(), name) != v.end();
}

// Adds or removes a name; true if the list changed.
bool list_set(std::vector<std::string>& v, std::string_view name, bool in) {
    const auto it = std::find(v.begin(), v.end(), name);
    if (in == (it != v.end())) return false;
    if (in) v.emplace_back(name);
    else v.erase(it);
    return true;
}

}  // namespace

// ---- pinned band ----

std::string Timeline::pin_text(PinKind kind, std::string_view name) {
    const char* prefix = kind == PinKind::Counter ? "counter:" : kind == PinKind::Thread ? "thread:" : "fibers:";
    return prefix + std::string(name);
}

bool Timeline::parse_pin_text(std::string_view text, PinKind& kind, std::string& name) {
    for (const PinKind k : {PinKind::Counter, PinKind::Thread, PinKind::Fibers}) {
        const std::string prefix = pin_text(k, {});
        if (text.size() > prefix.size() && text.substr(0, prefix.size()) == prefix) {
            kind = k;
            name = std::string(text.substr(prefix.size()));
            return true;
        }
    }
    return false;
}

size_t Timeline::find_pin(const Pin& p) const {
    for (size_t i = 0; i < pins_.size(); ++i)
        if (pins_[i] == p) return i;
    return SIZE_MAX;
}

size_t Timeline::find_thread_pin(uint32_t track) const {
    for (size_t i = 0; i < pins_.size(); ++i)
        if (pins_[i].kind == PinKind::Thread && pins_[i].track == track && pins_[i].stream != kNone) return i;
    return SIZE_MAX;
}

void Timeline::refresh_thread_pins() {
    // A pinned thread renamed since (a later TrackDef: set_thread_name, or the placeholder "track 0x..." of a track
    // seen through its events first) is still that thread (stream, track); its name follows, so that it matches by
    // name as any pin does. Pinned by its new name in all processes, the name's pin stands for it.
    bool changed = false;
    for (Pin& p : pins_) {
        if (p.kind != PinKind::Thread || p.stream == kNone || p.track >= m_.tracks().size()) continue;
        std::string label = track_label(p.track);
        if (label == p.name) continue;
        p.name = std::move(label);
        changed = true;
    }
    if (changed) {
        std::erase_if(pins_, [&](const Pin& p) {
            return p.kind == PinKind::Thread && p.stream != kNone && thread_name_pinned(p.name);
        });
        ++pin_serial_;
        layout_dirty_ = true;
    }
}

void Timeline::sync_pins() {
    refresh_thread_pins();
    if (settings.pinned == pinned_seen_) return;
    // settings.pinned changed from outside (loaded preferences): the pins in all processes follow it, in its order,
    // in the places such pins had among the pins in one process (more of them at the end). Pins in one process of a
    // name now pinned in all processes go, as when pinning it here.
    std::vector<Pin> want;
    for (const std::string& s : settings.pinned) {
        Pin p;
        if (!parse_pin_text(s, p.kind, p.name) || std::find(want.begin(), want.end(), p) != want.end()) continue;
        want.push_back(std::move(p));
    }
    std::vector<Pin> out;
    size_t k = 0;
    for (Pin& p : pins_) {
        if (p.stream != kNone) out.push_back(std::move(p));
        else if (k < want.size()) out.push_back(want[k++]);
    }
    for (; k < want.size(); ++k) out.push_back(want[k]);
    pins_ = std::move(out);
    std::erase_if(pins_, [&](const Pin& p) {
        return p.stream != kNone && std::find_if(want.begin(), want.end(), [&](const Pin& w) {
                                        return w.kind == p.kind && w.name == p.name;
                                    }) != want.end();
    });
    pinned_seen_ = settings.pinned;
    ++pin_serial_;
    layout_dirty_ = true;
}

void Timeline::pins_changed() {
    settings.pinned.clear();
    for (const Pin& p : pins_)
        if (p.stream == kNone) settings.pinned.push_back(pin_text(p.kind, p.name));
    pinned_seen_ = settings.pinned;
    ++pin_serial_;
    layout_dirty_ = true;
}

void Timeline::move_pin(size_t from, size_t to) {
    if (from >= pins_.size() || to >= pins_.size() || from == to) return;
    Pin p = std::move(pins_[from]);
    pins_.erase(pins_.begin() + std::ptrdiff_t(from));
    pins_.insert(pins_.begin() + std::ptrdiff_t(to), std::move(p));
    pins_changed();
}

void Timeline::remove_pin(size_t index) {
    if (index >= pins_.size()) return;
    pins_.erase(pins_.begin() + std::ptrdiff_t(index));
    pins_changed();
}

bool Timeline::item_in(PinKind kind, uint32_t stream, std::string_view name) const {
    if (stream >= m_.streams().size()) return false;
    switch (kind) {
        case PinKind::Counter: return counter_index(stream, name) != UINT32_MAX;
        case PinKind::Fibers:
            if (stream < groups_.size())
                for (const GroupState::FiberGroup& fg : groups_[stream].fiber_groups)
                    if (fg.key == name) return true;
            return false;
        case PinKind::Thread:
            for (uint32_t ti : m_.stream(stream).tracks())
                if (!m_.track(ti).is_fiber() && track_label(ti) == name) return true;
            return false;
    }
    return false;
}

void Timeline::show_pinned_name(PinKind kind, std::string_view name) {
    if (kind == PinKind::Counter) {
        if (list_set(settings.hidden_counters, name, false)) layout_dirty_ = true;
    } else {
        set_name_hidden(kind == PinKind::Fibers, name, false);
    }
}

void Timeline::set_pinned_all(PinKind kind, std::string_view name, bool pinned) {
    sync_pins();
    auto in_one = [&](const Pin& p) { return p.kind == kind && p.stream != kNone && p.name == name; };
    const Pin all{kind, kNone, kNone, std::string(name)};
    bool changed = false;
    if (const size_t at = find_pin(all); pinned && at == SIZE_MAX) {
        // In the place of its first pin in one process, if it has one.
        const auto first = std::find_if(pins_.begin(), pins_.end(), in_one);
        pins_.insert(first, all);
        changed = true;
    } else if (!pinned && at != SIZE_MAX) {
        pins_.erase(pins_.begin() + std::ptrdiff_t(at));
        changed = true;
    }
    // (Pinned in all processes or in none: either way its pins in one process go.)
    changed = std::erase_if(pins_, in_one) != 0 || changed;
    if (pinned) show_pinned_name(kind, name);
    if (changed) pins_changed();
}

void Timeline::set_pinned_in(PinKind kind, uint32_t stream, std::string_view name, bool pinned) {
    sync_pins();
    const Pin one{kind, stream, kNone, std::string(name)};
    bool changed = false;
    if (size_t at = find_pin(Pin{kind, kNone, kNone, std::string(name)}); at != SIZE_MAX) {
        // From all processes to pins in one process, in its place: this one only, or each other process that has it.
        pins_.erase(pins_.begin() + std::ptrdiff_t(at));
        if (pinned) {
            pins_.insert(pins_.begin() + std::ptrdiff_t(at), one);
        } else {
            for (uint32_t si : order_)
                if (si != stream && item_in(kind, si, name))
                    pins_.insert(pins_.begin() + std::ptrdiff_t(at++), Pin{kind, si, kNone, std::string(name)});
        }
        changed = true;
    } else if (at = find_pin(one); pinned && at == SIZE_MAX) {
        pins_.push_back(one);
        changed = true;
    } else if (!pinned && at != SIZE_MAX) {
        pins_.erase(pins_.begin() + std::ptrdiff_t(at));
        changed = true;
    }
    if (pinned) show_pinned_name(kind, name);
    if (changed) pins_changed();
}

bool Timeline::counter_pinned(std::string_view name) const {
    return list_has(settings.pinned, pin_text(PinKind::Counter, name));
}

bool Timeline::counter_hidden(std::string_view name) const { return list_has(settings.hidden_counters, name); }

bool Timeline::counter_pinned_in(uint32_t stream, std::string_view name) const {
    return counter_pinned(name) || has_pin(Pin{PinKind::Counter, stream, kNone, std::string(name)});
}

uint32_t Timeline::counter_index(uint32_t stream, std::string_view name) const {
    if (stream >= m_.streams().size()) return UINT32_MAX;
    const auto& cs = m_.stream(stream).counters();
    for (uint32_t i = 0; i < cs.size(); ++i)
        if (m_.str(cs[i].name) == name) return i;
    return UINT32_MAX;
}

void Timeline::set_counter_pinned(std::string_view name, bool pinned) {
    set_pinned_all(PinKind::Counter, name, pinned);
}

void Timeline::set_counter_pinned_in(uint32_t stream, std::string_view name, bool pinned) {
    set_pinned_in(PinKind::Counter, stream, name, pinned);
}

void Timeline::set_counter_hidden(std::string_view name, bool hidden) {
    sync_pins();
    if (list_set(settings.hidden_counters, name, hidden)) layout_dirty_ = true;
    if (hidden && std::erase_if(pins_, [&](const Pin& p) { return p.kind == PinKind::Counter && p.name == name; }))
        pins_changed();
}

bool Timeline::fibers_pinned(std::string_view key) const {
    return list_has(settings.pinned, pin_text(PinKind::Fibers, key));
}

bool Timeline::fibers_pinned_in(uint32_t stream, std::string_view key) const {
    return fibers_pinned(key) || has_pin(Pin{PinKind::Fibers, stream, kNone, std::string(key)});
}

void Timeline::set_fibers_pinned(std::string_view key, bool pinned) { set_pinned_all(PinKind::Fibers, key, pinned); }

void Timeline::set_fibers_pinned_in(uint32_t stream, std::string_view key, bool pinned) {
    set_pinned_in(PinKind::Fibers, stream, key, pinned);
}

bool Timeline::thread_name_pinned(std::string_view name) const {
    return list_has(settings.pinned, pin_text(PinKind::Thread, name));
}

bool Timeline::thread_pinned(uint32_t track) const {
    if (track >= m_.tracks().size()) return false;
    // (A thread's own pin by its track: its name may be older, until refresh_thread_pins.)
    return thread_name_pinned(track_label(track)) || find_thread_pin(track) != SIZE_MAX;
}

void Timeline::set_thread_name_pinned(std::string_view name, bool pinned) {
    set_pinned_all(PinKind::Thread, name, pinned);
}

void Timeline::set_thread_pinned(uint32_t track, bool pinned) {
    if (track >= m_.tracks().size() || m_.track(track).is_fiber()) return;
    sync_pins();
    const Pin one{PinKind::Thread, m_.track(track).stream, track, track_label(track)};
    bool changed = false;
    if (size_t at = find_pin(Pin{PinKind::Thread, kNone, kNone, one.name}); at != SIZE_MAX) {
        // Pinned by its name: from the name to its threads one by one, in its place (this one, or every other one).
        pins_.erase(pins_.begin() + std::ptrdiff_t(at));
        for (uint32_t si : order_) {
            if (si >= m_.streams().size()) continue;
            for (uint32_t ti : m_.stream(si).tracks()) {
                if (m_.track(ti).is_fiber() || (ti == track) != pinned || track_label(ti) != one.name) continue;
                pins_.insert(pins_.begin() + std::ptrdiff_t(at++), Pin{PinKind::Thread, si, ti, one.name});
            }
        }
        changed = true;
    } else if (at = find_thread_pin(track); pinned && at == SIZE_MAX) {
        pins_.push_back(one);
        changed = true;
    } else if (!pinned && at != SIZE_MAX) {
        pins_.erase(pins_.begin() + std::ptrdiff_t(at));
        changed = true;
    }
    if (pinned) show_pinned_name(PinKind::Thread, one.name);
    if (changed) pins_changed();
}

bool Timeline::track_in_band(uint32_t ti) const {
    if (ti >= m_.tracks().size()) return false;
    if (ti < track_band_.size() && track_band_[ti]) return true;
    const Track& t = m_.track(ti);
    if (!t.is_fiber() || t.stream >= groups_.size() || is_arranged(ti)) return false;
    const GroupState& g = groups_[t.stream];
    if (g.band_gen != layout_gen_) return false;
    const auto it = g.fiber_life.find(ti);
    return it != g.fiber_life.end() && it->second.group < g.fiber_groups.size() &&
           g.fiber_groups[it->second.group].layout_band;
}

std::string Timeline::pin_title(size_t pin) const {
    if (pin >= pins_.size()) return {};
    const Pin& p = pins_[pin];
    std::string s = p.kind == PinKind::Counter ? "counter " : p.kind == PinKind::Fibers ? "fiber group " : "thread ";
    if (p.kind == PinKind::Thread && p.stream == kNone) s = "threads named ";
    s += fit_text(p.name, ImGui::GetFontSize() * 30);
    if (p.stream == kNone) s += ", all processes";
    else if (p.stream < m_.streams().size()) s += ", " + m_.stream(p.stream).display_name();
    return s;
}

void Timeline::show_all_names() {
    if (hidden_threads_.empty() && hidden_fibers_.empty()) return;
    hidden_threads_.clear();
    hidden_fibers_.clear();
    ++filter_serial_;
    layout_dirty_ = true;
}

bool Timeline::unhide_track(uint32_t ti) {
    if (ti >= m_.tracks().size()) return false;
    const bool fiber = m_.track(ti).is_fiber();
    const std::string key = filter_key(ti);
    if (!name_hidden(fiber, key)) return false;
    set_name_hidden(fiber, key, false);
    return true;
}

std::vector<Timeline::NameTarget> Timeline::name_targets(bool fiber, std::string_view name) const {
    std::vector<NameTarget> out;
    auto group_of = [&](uint32_t si, uint32_t gi) -> const GroupState::FiberGroup* {
        if (si >= groups_.size() || gi >= groups_[si].fiber_groups.size()) return nullptr;
        return &groups_[si].fiber_groups[gi];
    };
    // Pinned: the band's items, in band order (at the top of the view).
    for (size_t k = 0; k < band_items_.size(); ++k) {
        const BandItem& it = band_items_[k];
        if (it.counter) continue;
        NameTarget t;
        t.stream = it.stream;
        t.band = int(k);
        if (!fiber && it.track < m_.tracks().size() && track_label(it.track) == name) {
            t.type = RowType::TrackHeader;
            t.id = it.track;
        } else if (const GroupState::FiberGroup* fg = group_of(it.stream, it.group); fiber && fg && fg->key == name) {
            t.type = RowType::FiberGroup;
            t.id = it.group;
        } else {
            continue;
        }
        out.push_back(t);
    }
    // Collapsed: a process or its fibers section holding the name (not in the band; a thread not in the arranged
    // section).
    auto collapsed_has = [&](uint32_t si, bool fibers_section) {
        const GroupState& g = groups_[si];
        if (fiber) {
            for (const GroupState::FiberGroup& fg : g.fiber_groups)
                if (fg.key == name && !(g.band_gen == layout_gen_ && fg.layout_band) &&
                    (!fibers_section || (!fg.layout_hidden && !fg.layout_idle)))
                    return true;
            return false;
        }
        for (uint32_t ti : g.thread_tracks)
            if (!m_.track(ti).is_fiber() && !is_arranged(ti) && !(ti < track_band_.size() && track_band_[ti]) &&
                track_label(ti) == name)
                return true;
        return false;
    };
    // The scrolled rows, from the top (the arranged section first).
    for (const Row& r : rows_) {
        NameTarget t;
        t.type = r.type;
        t.stream = r.stream;
        t.y = r.y + r.h * 0.5f;
        const bool own_layout = r.stream < groups_.size() && groups_[r.stream].layout_gen == layout_gen_;
        switch (r.type) {
            case RowType::TrackHeader:
                if (r.track >= m_.tracks().size() || m_.track(r.track).is_fiber() != fiber ||
                    filter_key(r.track) != name)
                    continue;
                t.id = r.track;
                break;
            case RowType::FiberGroup: {
                const GroupState::FiberGroup* fg = group_of(r.stream, r.track);
                if (!fiber || !fg || fg->key != name) continue;
                t.id = r.track;
                break;
            }
            case RowType::ProcHeader:
                if (!own_layout || !groups_[r.stream].layout_collapsed || !collapsed_has(r.stream, false)) continue;
                break;
            case RowType::FiberHeader:
                if (!fiber || !own_layout || !groups_[r.stream].layout_fibers_collapsed ||
                    !collapsed_has(r.stream, true))
                    continue;
                break;
            default: continue;
        }
        out.push_back(t);
    }
    return out;
}

void Timeline::update_track_filter() {
    if (hidden_threads_.empty() && hidden_fibers_.empty()) {
        track_hidden_.clear();
        return;
    }
    const size_t n = m_.tracks().size();
    track_hidden_.assign(n, 0);
    for (uint32_t ti = 0; ti < n; ++ti)
        if (!(m_.track(ti).is_fiber() ? hidden_fibers_ : hidden_threads_).empty())
            track_hidden_[ti] = name_hidden(m_.track(ti).is_fiber(), filter_key(ti)) ? 1 : 0;
}

const std::vector<Timeline::FilterEntry>& Timeline::filter_entries() {
    ensure_groups();
    const uint64_t now = monotonic_ns();
    const size_t ntracks = m_.tracks().size();
    // Rebuilt when tracks or data changed (live: names, late fiber names, data on empty tracks): at once while that
    // is cheap (< 1 ms, as the layout), else at most every max(500 ms, 20 x its cost); at once when the model shrank
    // (cleared).
    const uint64_t sig = m_.data_generation() * 2 + (settings.show_empty_tracks ? 1 : 0);
    const bool changed = filter_entries_ns_ == 0 || ntracks != filter_entries_tracks_ || sig != filter_entries_sig_;
    const uint64_t gap =
        filter_entries_cost_ns_ < 1000000ull ? 0 : std::max<uint64_t>(500000000ull, filter_entries_cost_ns_ * 20);
    if (changed && (filter_entries_ns_ == 0 || ntracks < filter_entries_tracks_ || now - filter_entries_ns_ >= gap)) {
        filter_entries_tracks_ = ntracks;
        filter_entries_sig_ = sig;
        std::unordered_map<std::string, uint32_t> index[2];  // thread names, fiber groups
        std::vector<uint32_t> last_stream;
        std::vector<FilterEntry> found;
        filter_entry_of_track_.assign(ntracks, kNone);
        for (uint32_t si = 0; si < m_.streams().size(); ++si) {
            for (uint32_t ti : m_.stream(si).tracks()) {
                const Track& t = m_.track(ti);
                if (ti >= ntracks || t.retired() || (!settings.show_empty_tracks && !track_has_data(t))) continue;
                const bool fiber = t.is_fiber();
                auto [it, added] = index[fiber].try_emplace(filter_key(ti), uint32_t(found.size()));
                if (added) {
                    found.push_back(FilterEntry{it->first, fiber, false, false, 0, 0});
                    last_stream.push_back(kNone);
                }
                filter_entry_of_track_[ti] = it->second;
                FilterEntry& e = found[it->second];
                e.async = e.async || t.is_async();
                ++e.tracks;
                if (last_stream[it->second] != si) {
                    last_stream[it->second] = si;
                    ++e.processes;
                }
            }
        }
        // Sorted through a permutation, so that the per-track entry indices can follow.
        std::vector<uint32_t> order(found.size());
        for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return found[a].fiber != found[b].fiber ? found[b].fiber : found[a].name < found[b].name;
        });
        std::vector<uint32_t> pos(found.size());
        filter_entries_.clear();
        filter_entries_.reserve(found.size());
        for (uint32_t k = 0; k < order.size(); ++k) {
            pos[order[k]] = k;
            filter_entries_.push_back(std::move(found[order[k]]));
        }
        for (uint32_t& e : filter_entry_of_track_)
            if (e != kNone) e = pos[e];
        filter_entries_serial_ = ~0ull;
        filter_entries_ns_ = monotonic_ns();
        filter_entries_cost_ns_ = filter_entries_ns_ - now;
    }
    if (filter_entries_serial_ != filter_serial_) {
        for (FilterEntry& e : filter_entries_) e.hidden = name_hidden(e.fiber, e.name);
        filter_entries_serial_ = filter_serial_;
    }
    return filter_entries_;
}

const std::vector<uint8_t>& Timeline::filter_relevance() {
    const std::vector<FilterEntry>& entries = filter_entries();
    if (filter_rel_.size() == entries.size() && filter_rel_layout_gen_ == layout_gen_ &&
        filter_rel_entries_ns_ == filter_entries_ns_)
        return filter_rel_;
    filter_rel_layout_gen_ = layout_gen_;
    filter_rel_entries_ns_ = filter_entries_ns_;
    std::vector<uint8_t> rel(entries.size(), 0);
    if (layout_gen_ == 0) {
        rel.assign(entries.size(), 1);  // nothing laid out yet
    } else {
        // Thread tracks and arranged tracks: recorded per track by build_layout (tracks it has not seen yet count).
        for (size_t ti = 0; ti < filter_entry_of_track_.size(); ++ti) {
            const uint32_t e = filter_entry_of_track_[ti];
            if (e < rel.size() && (ti >= track_relevant_.size() || track_relevant_[ti])) rel[e] = 1;
        }
        // Fibers in the process rows: by fiber group, for the processes laid out in the last layout (none while
        // only the arranged section is shown). A collapsed process counts as a whole.
        for (const GroupState& g : groups_) {
            if (!g.visible || g.layout_gen != layout_gen_) continue;
            for (const GroupState::FiberGroup& fg : g.fiber_groups) {
                if (!g.layout_collapsed && fg.layout_idle) continue;
                auto it = std::lower_bound(
                    entries.begin(), entries.end(), fg.key,
                    [](const FilterEntry& x, const std::string& key) { return !x.fiber || x.name < key; });
                if (it != entries.end() && it->fiber && it->name == fg.key) rel[size_t(it - entries.begin())] = 1;
            }
        }
    }
    if (rel != filter_rel_) {
        filter_rel_ = std::move(rel);
        ++filter_rel_version_;
    }
    return filter_rel_;
}

// ---------------------------------------------------------------------------------------------------------------
// View control
// ---------------------------------------------------------------------------------------------------------------
void Timeline::set_view(int64_t start, double ns_per_px) {
    start_ = start;
    npp_ = std::clamp(ns_per_px, kMinNsPerPx, kMaxNsPerPx);
    have_view_ = true;
    animating_ = false;
    linger_reset_ = true;  // (a jump: the rows of the new view at once)
}

void Timeline::zoom_to(int64_t t0, int64_t t1, bool animate) {
    if (t1 < t0) std::swap(t0, t1);
    linger_reset_ = true;  // (a jump; nothing lingers during its animation either: build_layout)
    // At least 10 ns, and no narrower than the finest zoom (the view could not reach the target otherwise).
    const double w = std::max(1.0f, area_w_);
    const int64_t min_span = std::max<int64_t>(10, static_cast<int64_t>(std::ceil(kMinNsPerPx * w)) + 1);
    if (sat_sub(t1, t0) < min_span) {
        const int64_t c = mid_point(t0, t1);
        t0 = sat_sub(c, min_span / 2);
        t1 = sat_add(t0, min_span);
    }
    if (!animate || !have_view_) {
        set_view(t0, span_ns(t0, t1) / w);  // the span can exceed INT64_MAX
        return;
    }
    anim_t0_ = t0;
    anim_t1_ = t1;
    anim_frames_ = 0;
    anim_rate_ = kZoomToRate;
    animating_ = true;
}

void Timeline::zoom_to_range() {
    if (!range_valid_) return;
    // A user action: auto-fit (until the user navigates) and follow-live would otherwise move the view away again
    // as soon as the animation ends.
    user_navigated_ = true;
    follow_live = false;
    zoom_to(range_t0_, range_t1_, true);
}

void Timeline::fit_all(bool animate) {
    int64_t t0 = m_.timeline_first(), t1 = m_.timeline_last();
    if (t0 > t1) return;
    if (m_.any_live()) t1 = std::max(t1, m_.timeline_now());
    const int64_t pad = std::max<int64_t>(1000, sat_sub(t1, t0) / 50);
    zoom_to(sat_sub(t0, pad), sat_add(t1, pad), animate);
}

void Timeline::zoom_to_zone(const ZoneRef& ref, bool animate) {
    const Zone* z = m_.resolve(ref);
    if (!z || ref.track >= m_.tracks().size()) return;
    const Stream& s = m_.stream(m_.track(ref.track).stream);
    const int64_t b = s.to_timeline(z->begin);
    const int64_t e = z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end);
    const int64_t pad = std::max<int64_t>(20, sat_sub(e, b) / 8);
    user_navigated_ = true;
    follow_live = false;
    zoom_to(sat_sub(b, pad), sat_add(e, pad), animate);
    reveal_also_ = {};
    reveal_ = ref;  // (draw() scrolls its row into view)
}

void Timeline::center_on(int64_t t, bool animate) {
    const int64_t half = sat_llround(double(area_w_) * npp_ / 2);
    user_navigated_ = true;
    follow_live = false;
    zoom_to(sat_sub(t, half), sat_add(t, half), animate);
}

void Timeline::zoom_at(double factor, float x) {
    const int64_t t = t_of(area_x0_ + x);
    npp_ = std::clamp(npp_ * factor, kMinNsPerPx, kMaxNsPerPx);
    start_ = sat_sub(t, sat_llround(double(x) * npp_));
    user_navigated_ = true;
    animating_ = false;
}

void Timeline::wheel_zoom(float wheel, float x) {
    const double factor = std::pow(kWheelZoomStep, double(wheel));
    const double w = std::max(1.0f, area_w_);
    // The zoom level compounds onto a running animation's target, so that fast scrolling loses no notches.
    const double base = animating_ ? span_ns(anim_t0_, anim_t1_) / w : npp_;
    const double npp = std::clamp(base * factor, kMinNsPerPx, kMaxNsPerPx);
    // Immediate while following live (that moves the view every frame) and for spans beyond the int64 range.
    if (!have_view_ || follow_live || npp * w >= 9e18) {
        zoom_at(factor, x);
        return;
    }
    // Both edges approach the target at the same rate, so the time under the cursor now stays under it throughout.
    const int64_t t = t_of(area_x0_ + x);
    anim_t0_ = sat_sub(t, sat_llround(double(x) * npp));
    anim_t1_ = sat_add(anim_t0_, sat_llround(npp * w));
    anim_frames_ = 0;
    anim_rate_ = kWheelZoomRate;
    animating_ = true;
    user_navigated_ = true;
}

void Timeline::pan_px(double dx) {
    if (dx == 0) return;
    start_ = sat_sub(start_, sat_llround(dx * npp_));
    user_navigated_ = true;
    follow_live = false;
    animating_ = false;
}

void Timeline::step_animation() {
    if (!animating_) return;
    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.1f);
    const double k = 1.0 - std::exp(-double(dt) * anim_rate_);
    const double w = std::max(1.0f, area_w_);
    const double target_span = span_ns(anim_t0_, anim_t1_);  // can exceed INT64_MAX
    // Exponential approach of both view edges, computed on the exact int64 distance to the target (absolute times
    // near 1e18 have a double ulp of 128 ns and more), moving at least 1 ns per frame so that rounding cannot stall
    // it short of the target.
    auto approach = [k](int64_t cur, int64_t target) {
        const int64_t err = sat_sub(target, cur);
        if (err == 0) return cur;
        int64_t step = sat_llround(double(err) * k);
        if (step == 0) step = err > 0 ? 1 : -1;
        return sat_add(cur, step);
    };
    const int64_t n0 = approach(start_, anim_t0_), n1 = approach(view_end(), anim_t1_);
    // Done once both edges are within half a pixel of the target (or, as a safety net, after a bounded number of
    // frames): the view then snaps exactly onto the target.
    const double tol = target_span / w * 0.5;
    const bool close = std::fabs(span_ns(anim_t0_, n0)) <= tol && std::fabs(span_ns(anim_t1_, n1)) <= tol;
    if (close || ++anim_frames_ >= kMaxAnimationFrames) {
        set_view(anim_t0_, target_span / w);
        return;
    }
    start_ = n0;
    npp_ = std::clamp(std::max(1.0, span_ns(n0, n1)) / w, kMinNsPerPx, kMaxNsPerPx);
}

void Timeline::select(const ZoneRef& ref, bool reveal) {
    if (!(ref == selected_)) sel_pulse_until_ns_ = monotonic_ns() + kSelPulseNs;
    selected_ = ref;
    selection_changed_ = true;
    if (ref.valid()) record_history({ref, {}});
    if (reveal) this->reveal(ref);
}

bool Timeline::same_entry(const HistoryEntry& a, const HistoryEntry& b) {
    if (a.zone.valid() || b.zone.valid()) return a.zone == b.zone;
    // (Items at the same time differ in their index; it shifts when older data is evicted, which at worst makes the
    // same item two entries.)
    return a.item.kind == b.item.kind && a.item.track == b.item.track && a.item.t_local == b.item.t_local &&
           a.item.series == b.item.series && a.item.index == b.item.index && a.item.flow_point == b.item.flow_point;
}

void Timeline::record_history(const HistoryEntry& entry) {
    if (history_replay_) return;
    if (!history_.empty()) {
        if (same_entry(history_[history_pos_], entry)) return;
        history_.resize(history_pos_ + 1);  // a new selection after going back drops the entries ahead
    }
    HistoryEntry e = entry;
    const uint32_t ti = e.zone.valid() ? e.zone.track : e.item.track;
    if (ti < m_.tracks().size()) e.track_id = m_.track(ti).id;
    history_.push_back(e);
    if (history_.size() > kHistoryMax) history_.erase(history_.begin());
    history_pos_ = history_.size() - 1;
}

bool Timeline::history_usable(const HistoryEntry& e) const {
    if (e.zone.valid()) return e.zone.track < m_.tracks().size() && m_.resolve(e.zone) != nullptr;
    if (!e.item.valid() || e.item.track >= m_.tracks().size() || e.item.stream >= m_.streams().size()) return false;
    // Not on a retired fiber slot, nor on the other fiber that reuses it (going there would show, expand and
    // un-hide that fiber).
    const Track& t = m_.track(e.item.track);
    return !t.retired() && t.id == e.track_id && t.stream == e.item.stream;
}

size_t Timeline::history_target(bool forward) const {
    if (history_.empty()) return kNoEntry;
    if (forward) {
        for (size_t i = history_pos_ + 1; i < history_.size(); ++i)
            if (history_usable(history_[i])) return i;
        return kNoEntry;
    }
    // From the entry itself while it is no longer the selection (cleared since): back returns to it.
    const HistoryEntry& cur = history_[history_pos_];
    const SeverityItem cp = current_problem();
    const bool at_entry =
        cur.zone.valid() ? selected_ == cur.zone : cp.valid() && cp.kind != ItemKind::Zone && same_entry(cur, {{}, cp});
    for (size_t i = at_entry ? history_pos_ : history_pos_ + 1; i-- > 0;)
        if (history_usable(history_[i])) return i;
    return kNoEntry;
}

bool Timeline::history_step(bool forward) {
    const size_t i = history_target(forward);
    if (i == kNoEntry) return false;
    history_pos_ = i;
    const HistoryEntry e = history_[i];
    history_replay_ = true;
    if (e.zone.valid()) select(e.zone, true);
    else show_problem_item(e.item);
    history_replay_ = false;
    return true;
}

void Timeline::reveal(const ZoneRef& ref, const ZoneRef& toward) {
    if (!ref.valid() || ref.track >= m_.tracks().size()) return;
    reveal_also_ = toward;
    reveal_ = ref;  // (draw() shows its process / name, expands its fiber group and scrolls to its row)
    const Zone* z = m_.resolve(ref);
    if (!z) return;
    flash_ref_ = ref;
    flash_ref_until_ns_ = monotonic_ns() + kRevealFlashNs;
    const Stream& s = m_.stream(m_.track(ref.track).stream);
    const int64_t b = s.to_timeline(z->begin);
    const int64_t e = z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end);
    const int64_t v0 = start_, v1 = view_end();
    const int64_t span = sat_sub(v1, v0);
    if (sat_sub(e, b) > span) zoom_to_zone(ref, true);
    else if (b < v0 || e > v1) center_on(mid_point(b, e), true);
}

void Timeline::reveal_flow(uint64_t id) {
    const std::vector<ResolvedFlowPoint> chain = m_.flow_chain(id, kMaxChainPoints);
    if (chain.empty()) return;
    int64_t t0 = chain.front().t_timeline, t1 = t0;
    ZoneRef first, last;
    for (const ResolvedFlowPoint& p : chain) {
        t0 = std::min(t0, p.t_timeline);
        t1 = std::max(t1, p.t_timeline);
        if (p.bound) {
            if (!first.valid()) first = p.zone;
            last = p.zone;
        }
    }
    // Time: all points in view, with a margin; zoomed out only as far as needed, else just moved.
    const int64_t pad = std::max<int64_t>(20, sat_sub(t1, t0) / 8);
    const int64_t a = sat_sub(t0, pad), b = sat_add(t1, pad);
    if (sat_sub(b, a) > sat_sub(view_end(), start_)) {
        user_navigated_ = true;
        follow_live = false;
        zoom_to(a, b, true);
    } else if (a < start_ || b > view_end()) {
        center_on(mid_point(t0, t1), true);
    }
    // Rows: the first and the last bound zone (draw() scrolls to show both when they fit, else the first).
    reveal_ = first.valid() ? first : last;
    reveal_also_ = last == first ? ZoneRef{} : last;
    flash_flow_ = id;
    flash_flow_until_ns_ = monotonic_ns() + kRevealFlashNs;
}

// ---------------------------------------------------------------------------------------------------------------
// Warnings and errors
// ---------------------------------------------------------------------------------------------------------------
SeverityItem Timeline::current_problem() const {
    if (!problem_.valid()) return {};
    if (problem_.kind == ItemKind::Zone) return problem_.zone == selected_ ? problem_ : SeverityItem{};
    return selected_.valid() ? SeverityItem{} : problem_;
}

bool Timeline::goto_problem(bool forward) {
    // From the current problem item, else the selected zone, else the edge of the view.
    SeverityItem from = current_problem();
    if (!from.valid() && selected_.valid()) from = severity_item_of(m_, selected_);
    const uint32_t track = settings.problems_this_track && from.valid() ? from.track : kNone;
    if (!from.valid()) from = severity_time_cursor(forward ? start_ : view_end());
    const SeverityItem it = step_severity(m_, from, forward, problem_min_severity(), track);
    if (!it.valid()) return false;
    problem_ = it;
    const int64_t span = sat_sub(view_end(), start_);
    if (it.kind == ItemKind::Zone) {
        select(it.zone, false);
        const Zone* z = m_.zone_of(it);
        if (!z) return true;
        const Stream& s = m_.stream(m_.track(it.zone.track).stream);
        const int64_t b = s.to_timeline(z->begin);
        const int64_t e = z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end);
        if (sat_sub(e, b) > span) zoom_to_zone(it.zone, true);  // (also scrolls to its row)
        else center_on(mid_point(b, e), true);
        reveal_ = it.zone;  // (draw() shows its process and name and scrolls to its row)
        reveal_also_ = {};
        flash_ref_ = it.zone;
        flash_ref_until_ns_ = monotonic_ns() + kRevealFlashNs;
        return true;
    }
    show_problem_item(it);
    return true;
}

void Timeline::show_problem_item(const SeverityItem& item) {
    // No zone selection; its time is centred and marked, its track scrolled into view (a reference that names no
    // zone: draw() then scrolls to the track's header).
    SeverityItem it = item;
    it.t_timeline = m_.stream(it.stream).to_timeline(it.t_local);  // (the process's offset may have changed since)
    problem_ = it;
    record_history({{}, it});
    selected_ = {};
    sel_pulse_until_ns_ = monotonic_ns() + kSelPulseNs;
    center_on(it.t_timeline, true);
    flash_time(it.t_timeline);
    reveal_ = ZoneRef{it.track, INT32_MIN, it.t_local};
    reveal_also_ = {};
}

void Timeline::update_problem_counts() {
    // O(streams): the model keeps the sums per stream (Stream::warning_count / error_count).
    stream_problems_.assign(m_.streams().size(), ProblemCounts{});
    all_problems_ = {};
    for (size_t i = 0; i < m_.streams().size(); ++i) {
        const reader::Stream& st = *m_.streams()[i];
        stream_problems_[i] = {st.warning_count(), st.error_count()};
        all_problems_.warnings += st.warning_count();
        all_problems_.errors += st.error_count();
    }
}

Timeline::ProblemCounts Timeline::problem_counts() {
    update_problem_counts();
    return all_problems_;
}

Timeline::ProblemCounts Timeline::problem_counts(uint32_t stream) {
    update_problem_counts();
    return stream < stream_problems_.size() ? stream_problems_[stream] : ProblemCounts{};
}

std::vector<SeverityItem> Timeline::problem_list(uint32_t stream, uint32_t track, proto::Severity sev,
                                                 size_t max) const {
    std::vector<SeverityItem> out;
    if (max == 0 || !is_problem(sev)) return out;
    // Errors among the warnings stepped over per track, at most this many (a track with thousands of errors before
    // its first warning lists fewer warnings than it has).
    constexpr size_t kSkip = 256;
    auto collect = [&](uint32_t ti) {
        const Track& t = m_.track(ti);
        if ((sev == proto::Severity::Error ? t.error_count() : t.warning_count()) == 0) return;
        size_t found = 0, steps = 0;
        for (SeverityItem it = m_.find_next_severity(kTimeMin, sev, ti); it.valid() && found < max;
             it = m_.find_next_severity(it, sev, ti)) {
            if (it.severity == sev) {
                out.push_back(it);
                ++found;
            } else if (++steps > kSkip) {
                break;
            }
        }
    };
    if (track != kNone) {
        if (track < m_.tracks().size()) collect(track);
    } else if (stream != kNone) {
        if (stream < m_.streams().size())
            for (uint32_t ti : m_.stream(stream).tracks()) collect(ti);
    } else {
        for (uint32_t ti = 0; ti < m_.tracks().size(); ++ti) collect(ti);
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const SeverityItem& a, const SeverityItem& b) { return a.t_timeline < b.t_timeline; });
    if (out.size() > max) out.resize(max);
    return out;
}

std::string Timeline::problem_item_text(const SeverityItem& it) const {
    if (it.stream >= m_.streams().size() || it.track >= m_.tracks().size()) return "(no longer available)";
    const Stream& s = m_.stream(it.stream);
    // Positions hold until the model changes: an item is used only when it still has its time there.
    auto at = [](const auto& series, uint64_t i, int64_t t) -> decltype(&series[0]) {
        return i < series.size() && series[i].t == t ? &series[i] : nullptr;
    };
    std::string text;
    switch (it.kind) {
        case ItemKind::Zone:
            if (const Zone* z = m_.zone_of(it)) text = m_.zone_name(*z);
            break;
        case ItemKind::Instant:
            if (const Instant* i = at(m_.track(it.track).instants(), it.index, it.t_local)) text = instant_name(m_, *i);
            break;
        case ItemKind::Message:
            if (const LogMessage* lm = at(s.messages(), it.index, it.t_local)) text = m_.message_text(it.stream, *lm);
            break;
        case ItemKind::Counter:
            if (it.series < s.counters().size()) {
                const CounterSeries& c = s.counters()[it.series];
                text = m_.str(c.name);
                if (const CounterSample* cs = at(c.samples(), it.index, it.t_local))
                    text += " = " + format_value(cs->v);
            }
            break;
        case ItemKind::Frame:
            if (it.series < s.frame_sets().size())
                text = std::string(m_.str(s.frame_sets()[it.series].name)) + " #" + std::to_string(it.index);
            break;
        case ItemKind::Flow:
            if (const FlowPointData* fpp = m_.flow_point(it.flow_point);
                fpp && fpp->track == it.track && fpp->t == it.t_local) {  // (handles are reused after eviction)
                const FlowPointData& fp = *fpp;
                char id[40];
                std::snprintf(id, sizeof(id), "0x%016" PRIx64, fp.flow_id);
                text = fp.name ? std::string(m_.str(fp.name)) + " (" + id + ")" : std::string(id);
            }
            break;
    }
    if (text.empty()) return "(no longer available)";
    // One line, cut short.
    constexpr size_t kChars = 90;
    const size_t nl = text.find_first_of("\r\n");
    const size_t cut = utf8_prefix_bytes(std::string_view(text).substr(0, nl), kChars);
    if (cut < text.size()) text = text.substr(0, cut) + " ...";
    return text;
}

bool Timeline::screen_pos_of(const ZoneRef& ref, ImVec2& out) const {
    const Zone* z = m_.resolve(ref);
    float y = 0;
    if (!z || !zone_row_y(ref, y)) return false;
    const Stream& s = m_.stream(m_.track(ref.track).stream);
    const int64_t b = s.to_timeline(z->begin);
    const int64_t e = z->end == kTimeMax ? stream_now(s) : s.to_timeline(z->end);
    const float xa = std::max(x_of(b), area_x0_), xb = std::min(x_of(e), area_x0_ + area_w_);
    out = ImVec2((xa + xb) * 0.5f, content_top_screen_ + y);
    return true;
}

bool Timeline::select_fiber_of_slice(const ZoneRef& slice) {
    const Zone* z = m_.resolve(slice);
    if (!z || !(z->flags & zflags::FiberSlice) || z->loc >= m_.tracks().size()) return false;
    const ZoneRef fr =
        m_.track(z->loc).lanes().empty() ? ZoneRef{} : m_.zone_at(z->loc, z->begin + z->duration() / 2, 0);
    if (!fr.valid()) return false;
    select(fr, true);
    return true;
}

bool Timeline::zone_row_y(const ZoneRef& ref, float& y) const {
    const Zone* z = m_.resolve(ref);
    TrackGeom g;
    if (!z || !geom_of(ref.track, g) || g.collapsed) return false;
    int row = ref.lane >= 0 ? ref.lane : int(z->depth);
    if (ref.lane >= 0 && row >= int(g.lanes)) return false;  // a depth row that is not laid out
    if (ref.lane < 0 && ref.lane != ZoneRef::kOpenLane) {
        uint32_t r = 0;
        if (!overflow_row_of(ref.track, g, uint64_t(-1 - int64_t(ref.lane)), r)) return false;
        row = int(r);
    }
    if (ref.lane == ZoneRef::kOpenLane && row >= int(g.lanes)) return false;  // deeper than the rows laid out
    y = g.lanes_y + lane_h_ * (float(row) + 0.5f);
    return true;
}

void Timeline::sync_related() {
    if (selected_ == related_ref_) return;
    related_ref_ = selected_;
    for (RelatedState& s : related_) s.active = s.refreshing = false;
}

uint32_t Timeline::related_rgb(RelatedDirection d) {
    switch (d) {
        case RelatedDirection::Preceding: return 0x50dcff;
        case RelatedDirection::Following: return 0xffa03c;
        default: return 0xbe8cff;
    }
}

void Timeline::request_related(RelatedDirection d, size_t max_zones) {
    sync_related();
    RelatedState& s = related_[int(d)];
    if ((s.active && s.max_zones >= max_zones) || !selected_.valid()) return;
    s.active = true;
    s.refreshing = false;
    s.max_zones = max_zones;
    s.done_ns = 0;
    s.cost_ns = 0;
    ++s.serial;
    s.cur.reset(m_, selected_, d, max_zones);
}

bool Timeline::related_busy() const {
    if (arrange_pending()) return true;
    for (const RelatedState& s : related_)
        if (s.active && (!s.cur.done() || s.refreshing)) return true;
    return false;
}

void Timeline::update_related(double budget_ms) {
    sync_related();
    for (int k = 0; k < 3; ++k)
        if (related_mask_ & (1u << k)) request_related(RelatedDirection(k));
    const uint64_t now = monotonic_ns();
    const uint64_t deadline = now + uint64_t(budget_ms * 1e6);
    for (int k = 0; k < 3; ++k) {
        RelatedState& s = related_[k];
        if (!s.active) continue;
        // Eviction / clear: chains and zones may be gone, start over now.
        if (s.cur.flow_generation() != m_.flow_generation()) {
            s.cur.reset(m_, selected_, RelatedDirection(k), s.max_zones);
            s.refreshing = false;
            s.done_ns = 0;
            s.cost_ns = 0;
            ++s.serial;
        }
        // Live data: late zones bind more flow points. Refresh a finished result in the background, at a rate that
        // backs off with its measured cost (at most ~2% of the time), and swap it in when done.
        if (s.done_ns && !s.refreshing && s.cur.data_generation() != m_.data_generation() &&
            now - s.done_ns >= std::max<uint64_t>(1000000000ull, s.cost_ns * 50)) {
            s.next.reset(m_, selected_, RelatedDirection(k), s.max_zones);
            s.refreshing = true;
            s.next_cost_ns = 0;
        }
        RelatedSearch& w = s.refreshing ? s.next : s.cur;
        uint64_t& cost = s.refreshing ? s.next_cost_ns : s.cost_ns;
        while (!w.done()) {
            const uint64_t t0 = monotonic_ns();
            if (t0 >= deadline) break;
            w.run(m_, 1024);
            cost += monotonic_ns() - t0;
        }
        if (!w.done()) continue;
        if (s.refreshing) {
            std::swap(s.cur, s.next);
            s.cost_ns = s.next_cost_ns;
            s.refreshing = false;
            s.done_ns = monotonic_ns();
            ++s.serial;
        } else if (!s.done_ns) {
            s.done_ns = monotonic_ns();
        }
    }
    apply_arrangement();
}

void Timeline::arrange_related() {
    if (!selected_.valid() || !m_.resolve(selected_)) return;
    if (!(related_mask_ & 7u))
        set_related_mask(1u << int(RelatedDirection::Preceding) | 1u << int(RelatedDirection::Following));
    arrange_ref_ = selected_;
    arrange_mask_ = related_mask_;
    for (int k = 0; k < 3; ++k)
        if (arrange_mask_ & (1u << k)) request_related(RelatedDirection(k));
}

void Timeline::clear_arrangement() {
    arrange_ref_ = {};
    for (uint32_t ti : arranged_)
        if (ti < track_arranged_.size()) track_arranged_[ti] = 0;
    arranged_.clear();
    arranged_ids_.clear();
    arranged_from_ = {};
    ++arrange_serial_;
    layout_dirty_ = true;
}

void Timeline::apply_arrangement() {
    if (!arrange_ref_.valid()) return;
    if (!(selected_ == arrange_ref_)) {  // the selection changed before the searches finished
        arrange_ref_ = {};
        return;
    }
    for (int k = 0; k < 3; ++k) {
        if (!(arrange_mask_ & (1u << k))) continue;
        const RelatedState& s = related_[k];
        if (!s.active || !(s.cur.start() == arrange_ref_) || !s.cur.done()) return;  // not yet
    }
    const ZoneRef sel = arrange_ref_;
    arrange_ref_ = {};
    const auto& tracks = m_.tracks();
    if (sel.track >= tracks.size()) return;
    // Sort key of a track: timeline time of its first related zone or flow point without a zone (a flow that passes
    // a thread outside any zone still needs that track to show its arrows); the selection's own track sits at the
    // selection.
    std::unordered_map<uint32_t, int64_t> first;
    auto note = [&](uint32_t track, int64_t t_local) {
        if (track >= tracks.size() || track == sel.track) return;
        const int64_t t = m_.stream(m_.track(track).stream).to_timeline(t_local);
        auto [it, added] = first.try_emplace(track, t);
        if (!added) it->second = std::min(it->second, t);
    };
    for (int k = 0; k < 3; ++k) {
        if (!(arrange_mask_ & (1u << k))) continue;
        for (const RelatedZone& z : related_[k].cur.zones()) note(z.ref.track, z.ref.begin);
        for (const RelatedPoint& p : related_[k].cur.points()) note(p.track, p.t);
    }
    first[sel.track] = m_.stream(m_.track(sel.track).stream).to_timeline(sel.begin);
    std::vector<std::pair<int64_t, uint32_t>> order;
    order.reserve(first.size());
    for (const auto& [ti, t] : first) order.emplace_back(t, ti);
    std::sort(order.begin(), order.end());
    for (uint32_t ti : arranged_)
        if (ti < track_arranged_.size()) track_arranged_[ti] = 0;
    arranged_.clear();
    arranged_ids_.clear();
    if (track_arranged_.size() < tracks.size()) track_arranged_.resize(tracks.size(), 0);
    for (const auto& [t, ti] : order) {
        arranged_.push_back(ti);
        arranged_ids_.push_back(m_.track(ti).id);
        track_arranged_[ti] = 1;
    }
    arranged_from_ = sel;
    arranged_from_id_ = m_.track(sel.track).id;
    arranged_reuse_gen_ = m_.track_reuse_generation();
    ++arrange_serial_;
    layout_dirty_ = true;
    reveal_also_ = {};
    reveal_ = sel;  // its rows moved: scroll the selection back into view
}

void Timeline::drop_reused_arranged() {
    // The arrangement keeps track indices: a retired fiber slot reused for another fiber (TraceModel::
    // track_reuse_generation) would put that unrelated fiber into the section and take it out of its group. Entries
    // whose track's producer id changed go (one that is retired and not reused yet stays: the track filter hides it).
    const uint64_t gen = m_.track_reuse_generation();
    if (gen == arranged_reuse_gen_) return;
    arranged_reuse_gen_ = gen;
    if (arranged_.empty()) return;
    const size_t ntracks = m_.tracks().size();
    size_t k = 0;
    for (size_t i = 0; i < arranged_.size(); ++i) {
        const uint32_t ti = arranged_[i];
        if (ti < ntracks && i < arranged_ids_.size() && m_.track(ti).id == arranged_ids_[i]) {
            arranged_[k] = ti;
            arranged_ids_[k] = arranged_ids_[i];
            ++k;
        } else if (ti < track_arranged_.size()) {
            track_arranged_[ti] = 0;
        }
    }
    if (arranged_from_.valid() &&
        (arranged_from_.track >= ntracks || m_.track(arranged_from_.track).id != arranged_from_id_))
        arranged_from_ = {};
    if (k == arranged_.size()) return;
    arranged_.resize(k);
    arranged_ids_.resize(k);
    ++arrange_serial_;
    layout_dirty_ = true;
}

const std::vector<uint64_t>& Timeline::flows_of(const ZoneRef& ref) {
    // Live data must not re-run the full zone_flows() scan (every point inside a long zone) every frame: a cached entry
    // is brought up to date by checking just the points added since it was built (TraceModel::
    // for_each_flow_point_since), and refreshed in full now and then while the data changes (a late zone can take
    // over standalone points bound earlier), at most ~1 % of the time even when the scan is expensive. Eviction
    // removes points one by one; only clear() drops them all at once (flow_generation()).
    const uint64_t added = m_.flow_points_added();
    if (m_.flow_generation() != flow_gen_) {
        flow_gen_ = m_.flow_generation();
        for (FlowCacheEntry& c : flow_cache_) c = FlowCacheEntry{};
    }
    const uint64_t now = monotonic_ns();
    FlowCacheEntry* e = nullptr;
    for (FlowCacheEntry& c : flow_cache_)
        if (c.ref == ref && c.built_ns != 0 && c.points_seen <= added) e = &c;
    if (e) e->used = ++flow_cache_tick_;
    const bool refresh = e && (e->points_seen < added || e->data_gen != m_.data_generation()) &&
                         now - e->built_ns >= std::max<uint64_t>(5000000000ull, e->cost_ns * 100);
    auto rebuild = [&] {
        if (!e) {
            // An empty entry, else the least recently used one: the selection, which the Selection panel asks for
            // every frame, stays cached while the mouse moves over other zones (at most two refs per frame: the
            // hovered zone and the selection).
            e = &flow_cache_[0];
            for (FlowCacheEntry& c : flow_cache_) {
                if (c.built_ns == 0) {
                    e = &c;
                    break;
                }
                if (c.used < e->used) e = &c;
            }
            e->used = ++flow_cache_tick_;
        }
        ++flow_full_scans_;
        e->ref = ref;
        e->data_gen = m_.data_generation();
        e->ids = ref.valid() ? m_.zone_flows(ref) : std::vector<uint64_t>{};
        e->points_seen = added;
        e->built_ns = std::max<uint64_t>(1, monotonic_ns());
        e->cost_ns = e->built_ns - now;
    };
    if (!e || refresh) {
        rebuild();
        return e->ids;
    }
    if (e->points_seen < added && ref.valid()) {
        const Zone* z = m_.resolve(ref);
        bool grew = false;
        const bool known = !z || m_.for_each_flow_point_since(e->points_seen, [&](uint32_t h, const FlowPointData& fp) {
            if (fp.track != ref.track || fp.t < z->begin || fp.t > z->end) return;
            const ResolvedFlowPoint rp = m_.resolve_flow_point(h);
            if (!rp.bound || !(rp.zone == ref)) return;
            if (std::find(e->ids.begin(), e->ids.end(), fp.flow_id) == e->ids.end()) {
                e->ids.push_back(fp.flow_id);
                grew = true;
            }
        });
        if (!known) {
            // More points arrived than the model remembers: scan the zone again, at a bounded rate (otherwise the
            // ids stay as they are until the next refresh).
            if (now - e->built_ns >= std::max<uint64_t>(250000000ull, e->cost_ns * 20)) rebuild();
            else e->points_seen = added;
            return e->ids;
        }
        if (grew) std::sort(e->ids.begin(), e->ids.end());
    }
    e->points_seen = added;
    return e->ids;
}

void Timeline::set_range(int64_t t0, int64_t t1) {
    if (t1 < t0) std::swap(t0, t1);
    range_t0_ = t0;
    range_t1_ = t1;
    range_valid_ = true;
}

std::string Timeline::format_wall(int64_t wall_ns, int frac_digits, unsigned fields) const {
    const int32_t tz = settings.time_axis == TimeAxis::Utc ? 0 : reader::local_utc_offset_s(wall_ns);
    return reader::format_wall_clock(wall_ns, tz, frac_digits, fields);
}

int64_t Timeline::wall_clock_at(uint32_t stream, int64_t t_timeline, std::string* whose) const {
    int64_t wall = 0;
    const Stream* s = stream < m_.streams().size() ? &m_.stream(stream) : nullptr;
    if (s && s->wall_clock_ns(s->to_local(t_timeline), wall)) {
        if (whose) *whose = "clock of " + (s->info.host_name.empty() ? s->display_name() : s->info.host_name);
        return wall;
    }
    uint32_t other = UINT32_MAX;
    wall = m_.timeline_wall_clock_ns(t_timeline, &other);
    if (whose)
        *whose = other == UINT32_MAX
                     ? std::string("this viewer's clock: no clock samples loaded")
                     : "clock of " + m_.stream(other).display_name() + ": its own process sent no clock samples";
    return wall;
}

std::string Timeline::time_label(uint32_t stream, int64_t t_timeline, int wall_digits) const {
    if (settings.time_axis == TimeAxis::Relative) return format_timestamp(sat_sub(t_timeline, origin_));
    return format_wall(wall_clock_at(stream, t_timeline), wall_digits, reader::kWallTime);
}

std::string Timeline::time_label_tip(uint32_t stream, int64_t t_timeline) const {
    std::string tip = wall_clock_tip(stream, t_timeline, 6);
    if (settings.time_axis != TimeAxis::Relative)
        tip = format_timestamp(sat_sub(t_timeline, origin_)) + " from the origin\n" + tip;
    return tip;
}

std::string Timeline::wall_clock_tip(uint32_t stream, int64_t t_timeline, int frac_digits) const {
    std::string whose;
    const int64_t wall = wall_clock_at(stream, t_timeline, &whose);
    std::string out = "wall clock (approx.)\n  ";
    if (const int32_t tz = local_utc_offset_s(wall); tz != 0) out += format_wall_clock(wall, tz, frac_digits) + "\n  ";
    return out + format_wall_clock(wall, 0, frac_digits) + "\n(" + whose + ")";
}

bool Timeline::flashing() const {
    const uint64_t now = monotonic_ns();
    return flash_until_ns_ > now || flash_ref_until_ns_ > now || sel_pulse_until_ns_ > now ||
           flash_flow_until_ns_ > now || goto_flash_until_ns_ > now;
}

void Timeline::flash_time(int64_t t) {
    flash_t_ = t;
    flash_until_ns_ = monotonic_ns() + 1500000000ull;
}

void Timeline::move_stream(uint32_t stream, int delta) {
    auto it = std::find(order_.begin(), order_.end(), stream);
    if (it == order_.end()) return;
    const ptrdiff_t i = it - order_.begin();
    const ptrdiff_t j = std::clamp<ptrdiff_t>(i + delta, 0, static_cast<ptrdiff_t>(order_.size()) - 1);
    if (i == j) return;
    const uint32_t v = order_[size_t(i)];
    order_.erase(order_.begin() + i);
    order_.insert(order_.begin() + j, v);
}

void Timeline::set_stream_visible(uint32_t s, bool v) {
    ensure_groups();
    if (s < groups_.size()) groups_[s].visible = v;
}

int64_t Timeline::stream_now(const Stream& s) const {
    if (s.live) return m_.timeline_now();
    return s.first_ns() <= s.last_ns() ? s.to_timeline(s.last_ns()) : m_.timeline_last();
}

// ---------------------------------------------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------------------------------------------
void Timeline::ensure_groups() {
    const size_t ns = m_.streams().size();
    if (ns < groups_.size() || (ns == 0 && !order_.empty())) {
        // The model was cleared.
        groups_.clear();
        order_.clear();
        track_collapsed_.clear();
        geom_.clear();
        origin_ = kTimeMax;
        have_view_ = false;
        selected_ = {};
        problem_ = {};
        history_.clear();
        history_pos_ = 0;
        range_valid_ = false;
        user_navigated_ = false;
        auto_fit_ = true;
        layout_dirty_ = true;
        arrange_ref_ = arranged_from_ = {};
        arranged_.clear();
        arranged_ids_.clear();
        track_arranged_.clear();
        ++arrange_serial_;
        // Pins in one process go (by stream and track index); the ones by name stay.
        if (std::erase_if(pins_, [](const Pin& p) { return p.stream != kNone; })) pins_changed();
        track_band_.clear();
    }
    while (groups_.size() < ns) {
        order_.push_back(static_cast<uint32_t>(groups_.size()));
        groups_.emplace_back();
    }
    if (track_collapsed_.size() < m_.tracks().size()) track_collapsed_.resize(m_.tracks().size(), 0);
    if (geom_.size() < m_.tracks().size()) geom_.resize(m_.tracks().size());
}

void Timeline::update_origin() {
    const int64_t f = m_.timeline_first(), l = m_.timeline_last();
    if (f > l) return;
    // The origin only moves earlier (labels must not shift while live data is evicted), unless it is clearly stale
    // (e.g. alignment of the only stream changed by a large amount).
    if (f < origin_ || origin_ == kTimeMax || sat_sub(f, origin_) > (int64_t(1) << 50)) origin_ = f;
}

void Timeline::classify_tracks(uint32_t si, GroupState& g) {
    const auto& all = m_.stream(si).tracks();
    const uint64_t now = monotonic_ns();
    const bool full =
        g.classified > all.size() || now - g.classify_ns >= std::max<uint64_t>(1000000000ull, g.classify_cost_ns * 50);
    if (full) {
        g.thread_tracks.clear();
        g.fiber_tracks.clear();
        g.classified = 0;
        g.classify_ns = now;
    }
    for (; g.classified < all.size(); ++g.classified) {
        const uint32_t ti = all[g.classified];
        (m_.track(ti).is_fiber() ? g.fiber_tracks : g.thread_tracks).push_back(ti);
    }
    if (full) g.classify_cost_ns = monotonic_ns() - now;
}

bool Timeline::geom_of(uint32_t ti, TrackGeom& out) const {
    if (ti >= geom_.size() || ti >= m_.tracks().size() || track_filtered(ti)) return false;
    if (geom_[ti].frame == layout_gen_) {
        out = geom_[ti];
        return true;
    }
    const uint32_t si = m_.track(ti).stream;
    if (si >= groups_.size()) return false;
    const GroupState& g = groups_[si];
    auto it = g.fiber_life.find(ti);
    // A fiber of a group in the pinned band (whether its process is collapsed or laid out at all): where draw() put
    // the band's rows in this frame.
    if (g.band_gen == layout_gen_ && it != g.fiber_life.end() && it->second.group < g.fiber_groups.size() &&
        g.fiber_groups[it->second.group].layout_band) {
        const GroupState::FiberGroup& fg = g.fiber_groups[it->second.group];
        if (!fg.band_shown) return false;
        out = TrackGeom{};
        out.frame = layout_gen_;
        if (!fg.layout_open) {
            out.header_y = out.lanes_y = fg.y + lane_h_ * 0.5f;
            out.collapsed = true;
            return true;
        }
        const uint32_t r = it->second.row;
        if (r >= g.band_row_y.size() || r >= g.row_lanes.size() || g.band_row_y[r] == kNoRowY) return false;
        out.header_y = g.band_row_y[r] + lane_h_ * 0.5f;
        out.lanes_y = g.band_row_y[r];
        out.lanes = g.row_lanes[r];
        return true;
    }
    if (g.layout_gen != layout_gen_) return false;
    out = TrackGeom{};
    out.frame = layout_gen_;
    if (g.layout_collapsed) {
        out.header_y = out.lanes_y = g.collapsed_y;
        out.collapsed = true;
        return true;
    }
    if (it == g.fiber_life.end()) return false;
    if (it->second.group < g.fiber_groups.size() &&
        (g.fiber_groups[it->second.group].layout_hidden || g.fiber_groups[it->second.group].layout_idle))
        return false;
    if (g.layout_fibers_collapsed) {
        out.header_y = out.lanes_y = g.fibers_collapsed_y;
        out.collapsed = true;
        return true;
    }
    if (it->second.group >= g.fiber_groups.size()) return false;
    const GroupState::FiberGroup& fg = g.fiber_groups[it->second.group];
    if (!fg.layout_open) {
        out.header_y = out.lanes_y = fg.y + lane_h_ * 0.5f;
        out.collapsed = true;
        return true;
    }
    const uint32_t r = it->second.row;
    if (r >= g.row_y.size() || r >= g.row_lanes.size() || g.row_y[r] < 0) return false;
    out.header_y = g.row_y[r] + lane_h_ * 0.5f;
    out.lanes_y = g.row_y[r];
    out.lanes = g.row_lanes[r];
    out.collapsed = false;
    return true;
}

bool Timeline::fiber_packable(const Track& t, const Stream& s, Interval& life) const {
    if (!t.is_fiber() || t.retired()) return false;  // (a dead fiber's slot waiting for reuse)
    if (!track_has_data(t) && !settings.show_empty_tracks) return false;
    int64_t b = t.first_ns(), e = t.last_ns();
    if (t.t_create != kTimeMin) b = std::min(b, t.t_create);
    if (t.t_end != kTimeMax) e = std::max(e, t.t_end);
    if (!t.open_zones().empty()) e = std::max(e, s.last_ns());
    if (b > e) {
        if (t.t_create == kTimeMin) return false;  // nothing known about its lifetime
        e = b;
    }
    life = Interval{b, e};
    return true;
}

void Timeline::pack_fibers(uint32_t si, GroupState& g) {
    const Stream& s = m_.stream(si);
    // A retired fiber slot reused for a new fiber (TraceModel::track_reuse_generation) counts as a new fiber: the
    // count alone stays the same, and fiber_life's row, group and label of that index are the old fiber's.
    const uint64_t nfib = g.fiber_tracks.size() + m_.track_reuse_generation();
    const uint64_t sig = (nfib << 40) ^ s.zone_count() ^ (settings.show_empty_tracks ? 1ull << 39 : 0);
    if (sig == g.pack_sig) return;
    const uint64_t now = monotonic_ns();
    // New/removed fibers re-pack right away and growing extents (live data) at most twice per second - but a
    // re-pack is O(fibers log fibers), so under fiber churn with very many fibers it is spaced to keep it below
    // ~10 % of the time (new fibers then appear with a short delay instead of the UI stalling every frame).
    const bool count_changed = (g.pack_sig >> 40) != (sig >> 40) || g.pack_sig == ~0ull;
    const uint64_t min_gap =
        count_changed ? g.pack_cost_ns * 10 : std::max<uint64_t>(500000000ull, g.pack_cost_ns * 10);
    if (g.pack_sig != ~0ull && now - g.pack_ns < min_gap) return;
    g.pack_sig = sig;
    g.pack_ns = now;
    ++fiber_packs_;
    struct Fib {
        uint32_t track;
        Interval iv;
        uint32_t key;
        std::string label;
    };
    std::vector<Fib> fibers;
    fibers.reserve(g.fiber_tracks.size());
    std::unordered_map<std::string, uint32_t> key_index;
    std::vector<std::string> keys;
    for (uint32_t ti : g.fiber_tracks) {
        const Track& t = m_.track(ti);
        Interval life;
        if (!fiber_packable(t, s, life)) continue;
        const std::string_view full = fiber_full_name(t);
        std::string key = full.empty() ? std::string("(unnamed)") : fiber_group_key(full);
        auto [it, added] = key_index.try_emplace(std::move(key), uint32_t(keys.size()));
        if (added) keys.push_back(it->first);
        fibers.push_back(Fib{ti, life, it->second, full.empty() ? std::string() : fiber_short_name(full)});
    }
    // Groups in key order (stable while live data arrives); members of each group in begin order.
    std::vector<uint32_t> korder(keys.size()), krank(keys.size());
    for (uint32_t i = 0; i < korder.size(); ++i) korder[i] = i;
    std::sort(korder.begin(), korder.end(), [&](uint32_t a, uint32_t b) { return keys[a] < keys[b]; });
    for (uint32_t r = 0; r < korder.size(); ++r) krank[korder[r]] = r;
    std::vector<std::vector<uint32_t>> members(keys.size());
    {
        std::vector<uint32_t> order(fibers.size());
        for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(),
                         [&](uint32_t a, uint32_t b) { return fibers[a].iv.begin < fibers[b].iv.begin; });
        for (uint32_t k : order) members[krank[fibers[k].key]].push_back(k);
    }
    g.fiber_rows.clear();
    g.row_prefix_end.clear();
    g.row_lanes.clear();
    g.fiber_life.clear();
    g.fiber_groups.assign(keys.size(), {});
    std::vector<Interval> iv;
    std::vector<std::pair<int64_t, int32_t>> ev;
    for (uint32_t gi = 0; gi < members.size(); ++gi) {
        GroupState::FiberGroup& fg = g.fiber_groups[gi];
        const auto& mem = members[gi];
        fg.key = keys[korder[gi]];
        fg.fibers = static_cast<uint32_t>(mem.size());
        iv.clear();
        for (uint32_t k : mem) iv.push_back(fibers[k].iv);
        // As many rows as the group needs: fibers never overlap.
        uint32_t rows = 0;
        const std::vector<uint32_t> row_of = pack_intervals(iv, ~0u, &rows);
        fg.first_row = static_cast<uint32_t>(g.fiber_rows.size());
        fg.rows = rows;
        g.fiber_rows.resize(size_t(fg.first_row) + rows);
        g.row_prefix_end.resize(size_t(fg.first_row) + rows);
        g.row_lanes.resize(size_t(fg.first_row) + rows, 1);
        ev.clear();
        for (size_t m = 0; m < mem.size(); ++m) {  // (begin order: each row stays sorted by begin)
            Fib& f = fibers[mem[m]];
            const uint32_t r = fg.first_row + row_of[m];
            const Track& t = m_.track(f.track);
            fg.async = fg.async || t.is_async();  // (a group mixing both is marked async)
            g.fiber_rows[r].push_back(f.track);
            const int64_t prev = g.row_prefix_end[r].empty() ? kTimeMin : g.row_prefix_end[r].back();
            g.row_prefix_end[r].push_back(std::max(prev, f.iv.end));
            uint32_t lanes = static_cast<uint32_t>(std::min<size_t>(t.lanes().size() + t.overflow_lanes().size(), 32));
            if (!t.open_zones().empty())
                lanes = std::max<uint32_t>(lanes, std::min<uint32_t>(uint32_t(t.open_zones().back().depth) + 1, 32));
            g.row_lanes[r] = std::clamp<uint32_t>(std::max(g.row_lanes[r], lanes), 1, 32);
            g.fiber_life[f.track] = GroupState::FiberLife{f.iv.begin, f.iv.end, r, gi, std::move(f.label)};
            ev.emplace_back(f.iv.begin, 1);
            ev.emplace_back(f.iv.end, -1);
        }
        // Alive count over time. At equal times ends come first (a fiber ending where the next one begins is not
        // an overlap, as in the packing); zero-length lifetimes do not count.
        std::sort(ev.begin(), ev.end());
        int64_t alive = 0;
        for (size_t i = 0; i < ev.size();) {
            const int64_t t = ev[i].first;
            for (; i < ev.size() && ev[i].first == t; ++i) alive += ev[i].second;
            const uint32_t n = static_cast<uint32_t>(std::max<int64_t>(alive, 0));
            if (fg.step_n.empty() ? n == 0 : fg.step_n.back() == n) continue;
            fg.step_t.push_back(t);
            fg.step_n.push_back(n);
            fg.peak = std::max(fg.peak, n);
        }
    }
    g.pack_cost_ns = monotonic_ns() - now;
}

uint32_t Timeline::depth_rows(const Track& t) const {
    size_t nl = t.lanes().size();
    // Open zones are sorted by strictly increasing depth (TraceModel): the last one is the deepest. Their rows are
    // capped like closed zones (deeper ones go to the overflow rows there): a single OpenZone record at depth 65535
    // must not add 65536 rows to the layout.
    if (!t.open_zones().empty())
        nl = std::max<size_t>(nl, std::min<size_t>(size_t(t.open_zones().back().depth) + 1, m_.options().max_depth));
    if (settings.max_depth_shown > 0) nl = std::min<size_t>(nl, settings.max_depth_shown);
    return static_cast<uint32_t>(nl);
}

Timeline::ViewUse Timeline::view_use(const Track& t, int64_t l0, int64_t l1) const {
    ViewUse u;
    // A zone of the row intersects [l0, l1]. Rows without overlaps: the first zone ending at or after l0 decides; the
    // overlapping catch-all row is scanned (bounded: a long scan counts as in use).
    auto lane_has = [&](const ZoneLane& lane) {
        if (lane.empty()) return false;
        ZoneLane::Pos p = lane.first_visible(l0);
        for (int k = 0; lane.valid(p); ++k, lane.next(p)) {
            const Zone& z = lane.at(p);
            if (z.begin > l1) return false;
            if (z.end >= l0) return true;
            if (!lane.may_overlap() || k >= 256) return lane.may_overlap();
        }
        return false;
    };
    const uint32_t cap = depth_rows(t);
    const auto& lanes = t.lanes();
    for (size_t d = std::min<size_t>(lanes.size(), cap); d-- > 0;)
        if (lane_has(lanes[d])) {
            u.depth_rows = static_cast<uint32_t>(d + 1);
            break;
        }
    // Open zones extend to the stream's "now"; they are sorted by depth, so the deepest one in view is found first.
    const auto& oz = t.open_zones();
    if (!oz.empty()) {
        const Stream& s = m_.stream(t.stream);
        if (sat_sub(stream_now(s), s.display_offset()) >= l0) {
            for (size_t i = oz.size(); i-- > 0;) {
                if (oz[i].depth >= cap || oz[i].begin > l1) continue;
                u.depth_rows = std::max<uint32_t>(u.depth_rows, uint32_t(oz[i].depth) + 1);
                break;
            }
        }
    }
    if (settings.max_depth_shown == 0)
        for (const ZoneLane& lane : t.overflow_lanes())
            if (lane_has(lane)) {
                u.overflow = true;
                break;
            }
    const auto p = t.instants().lower_bound(l0);
    u.instants = t.instants().valid(p) && t.instants().at(p).t <= l1;
    return u;
}

Timeline::ViewUse Timeline::linger_use(uint32_t ti, const ViewUse& use) {
    if (!linger_on_ || ti >= linger_.size()) return use;
    // What was laid out stays while its linger time runs; everything laid out being in use again restarts it (so it
    // runs from the last time all of it was needed). Expired, the layout follows the view (and lingers from there).
    Linger& l = linger_[ti];
    ViewUse shown = use;
    if (linger_now_ < l.until) {
        shown.depth_rows = std::max(shown.depth_rows, l.use.depth_rows);
        shown.overflow = shown.overflow || l.use.overflow;
        shown.instants = shown.instants || l.use.instants;
    }
    if (shown.depth_rows == use.depth_rows && shown.overflow == use.overflow && shown.instants == use.instants) {
        l.use = use;
        l.until = use.any() ? linger_now_ + linger_ns_ : 0;
    } else {
        l.use = shown;
    }
    return shown;
}

// ---- Selection row (hide_idle_tracks) ----
// The selection's track is compacted to what is in view like any other, but always keeps the row of the selected
// zone (and the depth rows above it), so that the zone is drawn there when it comes into view and anchors its flow
// arrows (the thread loop keeps the track even when nothing of it is in view). The row follows zone_row_y: a depth
// lane, an open zone at its depth (capped like the open-zone rows), or an overflow row. Also applied in the arranged
// section and the pinned band.
void Timeline::keep_selection_row(uint32_t ti, const Track& t, ViewUse& use) const {
    if (ti != selected_.track) return;
    if (selected_.lane >= 0) {
        use.depth_rows = std::max(use.depth_rows, uint32_t(selected_.lane) + 1);
    } else if (selected_.lane == ZoneRef::kOpenLane) {
        if (const Zone* z = m_.resolve(selected_))
            use.depth_rows = std::max(use.depth_rows, std::min(uint32_t(z->depth) + 1, depth_rows(t)));
    } else {
        use.overflow = true;
    }
}
// ---- end selection row ----

Timeline::ScrollAnchor Timeline::row_anchor(const Row& r) const {
    // A track by its header (its depth rows come and go below it), a fiber row by its group's header row (rows are
    // re-packed), a group by its key (groups are re-numbered), the other rows by their stream and index.
    ScrollAnchor a;
    a.stream = r.stream;
    switch (r.type) {
        case RowType::TrackHeader:
        case RowType::Lanes:
        case RowType::Lane: {
            TrackGeom g;
            if (!geom_of(r.track, g)) return {};
            a.kind = ScrollAnchor::Kind::Track;
            a.id = r.track;
            a.y = g.header_y;
            return a;
        }
        case RowType::ProcHeader:
            a.kind = ScrollAnchor::Kind::Process;
            a.y = r.y;
            return a;
        case RowType::FiberGroup:
        case RowType::FiberRow: {
            if (r.stream >= groups_.size()) return {};
            const GroupState& g = groups_[r.stream];
            const GroupState::FiberGroup* fg = nullptr;
            if (r.type == RowType::FiberGroup) {
                if (r.track < g.fiber_groups.size()) fg = &g.fiber_groups[r.track];
            } else {
                for (const GroupState::FiberGroup& f : g.fiber_groups)
                    if (r.track >= f.first_row && r.track < f.first_row + f.rows && !f.layout_band) fg = &f;
            }
            if (!fg) return {};
            a.kind = ScrollAnchor::Kind::Row;
            a.type = RowType::FiberGroup;
            a.id = std::hash<std::string>{}(fg->key);
            a.y = fg->y;
            return a;
        }
        case RowType::ThreadGroup: {  // (by its name: groups are re-numbered)
            if (r.stream >= groups_.size() || r.track >= groups_[r.stream].thread_groups.size()) return {};
            a.kind = ScrollAnchor::Kind::Row;
            a.type = r.type;
            a.id = std::hash<std::string>{}(groups_[r.stream].thread_groups[r.track].name);
            a.y = r.y;
            return a;
        }
        case RowType::Gap: return {};
        default:  // (arranged section header, frame sets, fibers / counter headers, counter plots)
            a.kind = ScrollAnchor::Kind::Row;
            a.type = r.type;
            a.id = r.track;
            a.y = r.y;
            return a;
    }
}

Timeline::ScrollAnchors Timeline::pick_scroll_anchors(float scroll, float view_h, float focus_y) const {
    // In order: the item under the mouse (what the user looks at, or drags: it stays under the cursor), the
    // selection's track while its header is on screen, the items on screen by their distance from the mouse (else
    // from the top of the view, i.e. the first header at or below it first), the item cut by the top of the view and
    // the process holding it. Any of them may go idle in the rebuild; the first one left is held.
    // (Not a track in the pinned band: it does not scroll; its rows are not in rows_.)
    ScrollAnchors c;
    auto row_at = [&](float y) -> const Row* {
        auto it = std::upper_bound(rows_.begin(), rows_.end(), y, [](float v, const Row& r) { return v < r.y; });
        // (A gap belongs to the track above it.)
        for (int k = 0; k < 3 && it != rows_.begin(); ++k) {
            --it;
            if (it->type != RowType::Gap) return it->y + it->h > y || k > 0 ? &*it : nullptr;
        }
        return nullptr;
    };
    if (focus_y >= 0)
        if (const Row* r = row_at(focus_y)) c.add(row_anchor(*r));
    TrackGeom g;
    if (selected_.valid() && !track_in_band(selected_.track) && geom_of(selected_.track, g) && g.header_y >= scroll &&
        g.header_y < scroll + view_h)
        c.add(ScrollAnchor{ScrollAnchor::Kind::Track, RowType::TrackHeader, 0, selected_.track, g.header_y});
    const float f = focus_y >= 0 ? focus_y : scroll;
    struct Cand {
        float d;
        ScrollAnchor a;
    };
    constexpr size_t kOnScreen = 48;
    Cand on_screen[kOnScreen];
    size_t nn = 0;
    auto it = std::lower_bound(rows_.begin(), rows_.end(), scroll, [](const Row& r, float y) { return r.y < y; });
    for (int k = 0; it != rows_.end() && it->y < scroll + view_h && k < 256 && nn < kOnScreen; ++it, ++k) {
        // (A track by its header row, fiber rows by their group's header row; or as the row cut by the top below.)
        if (it->type == RowType::Lanes || it->type == RowType::FiberRow || it->type == RowType::Gap) continue;
        const ScrollAnchor a = row_anchor(*it);
        if (a.kind != ScrollAnchor::Kind::None && a.y >= scroll) on_screen[nn++] = Cand{std::fabs(a.y - f), a};
    }
    std::stable_sort(on_screen, on_screen + nn, [](const Cand& x, const Cand& y) { return x.d < y.d; });
    for (size_t i = 0; i < nn && c.n < ScrollAnchors::kMax - 2; ++i) c.add(on_screen[i].a);  // (room for the last two)
    if (const Row* r = row_at(scroll)) {
        c.add(row_anchor(*r));
        if (r->stream < groups_.size() && groups_[r->stream].layout_gen == layout_gen_ && !arrange_focus_)
            c.add(ScrollAnchor{ScrollAnchor::Kind::Process, RowType::ProcHeader, r->stream, 0,
                               groups_[r->stream].proc_y});
    }
    return c;
}

int Timeline::resolve_scroll_anchor(const ScrollAnchors& c, float& y) const {
    bool scanned = false;
    float row_y[ScrollAnchors::kMax];
    bool found[ScrollAnchors::kMax] = {};
    for (uint32_t i = 0; i < c.n; ++i) {
        const ScrollAnchor& a = c.a[i];
        if (a.kind == ScrollAnchor::Kind::Track) {
            TrackGeom g;
            if (track_in_band(uint32_t(a.id)) || !geom_of(uint32_t(a.id), g)) continue;
            y = g.header_y;
            return int(i);
        }
        if (a.kind == ScrollAnchor::Kind::Process) {
            if (a.stream >= groups_.size()) continue;
            const GroupState& g = groups_[a.stream];
            if (!g.visible || g.layout_gen != layout_gen_) continue;  // (hidden, or only the arranged section shown)
            y = g.proc_y;
            return int(i);
        }
        // Rows of the other kinds: found in one pass over the new rows.
        if (!scanned) {
            scanned = true;
            uint32_t left = 0;
            for (uint32_t j = 0; j < c.n; ++j) left += c.a[j].kind == ScrollAnchor::Kind::Row ? 1 : 0;
            for (const Row& r : rows_) {
                if (left == 0) break;
                bool wanted = false;
                for (uint32_t j = 0; j < c.n && !wanted; ++j)
                    wanted = !found[j] && c.a[j].kind == ScrollAnchor::Kind::Row && c.a[j].type == r.type &&
                             c.a[j].stream == r.stream;
                if (!wanted) continue;
                const ScrollAnchor ra = row_anchor(r);
                for (uint32_t j = 0; j < c.n; ++j)
                    if (!found[j] && c.a[j].same(ra)) {
                        found[j] = true;
                        row_y[j] = ra.y;
                        --left;
                    }
            }
        }
        if (found[i]) {
            y = row_y[i];
            return int(i);
        }
    }
    return -1;
}

uint64_t Timeline::layout_signature() const {
    // Inputs of the layout that change by user action or rarely, O(streams): a change rebuilds the layout at once.
    // Data-driven changes (new tracks, deeper lanes, open zones, fiber packing) are picked up by the periodic rebuild
    // (build_layout).
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    mix(m_.streams().size());
    mix(order_.size());
    for (uint32_t si : order_) {
        mix(si);
        if (si >= groups_.size()) continue;
        const GroupState& g = groups_[si];
        mix(uint64_t(g.visible) | uint64_t(g.collapsed) << 1 | uint64_t(g.fibers_collapsed) << 2 |
            uint64_t(g.counters_collapsed) << 3 | uint64_t(g.sys_counters_collapsed) << 4);
    }
    mix(uint64_t(settings.show_empty_tracks) | uint64_t(settings.max_depth_shown) << 1 |
        uint64_t(settings.fiber_group_auto_open) << 33);
    mix(arrange_serial_ * 2 + (arrange_focus_ ? 1 : 0));
    mix(filter_serial_);
    // (The view range is not part of it: with hide_idle_tracks a rebuild follows panning and zooming at the data rate.)
    mix(settings.hide_idle_tracks ? 0x100000000ull | selected_.track : 0);
    // (and the selected zone's row on it: keep_selection_row)
    if (settings.hide_idle_tracks) mix(uint64_t(uint32_t(selected_.lane)) ^ uint64_t(selected_.begin) << 20);
    for (float f : {lane_h_, header_h_, proc_h_, frame_h_, counter_h_}) mix(uint64_t(std::lround(f * 16)));
    // Pins (build_layout takes over a change to settings.pinned first) and hidden counters (a few names; settings
    // may also change from outside, e.g. loaded preferences).
    mix(pin_serial_);
    mix(settings.hidden_counters.size());
    for (const std::string& n : settings.hidden_counters) mix(std::hash<std::string>{}(n));
    return h;
}

void Timeline::build_layout() {
    // The layout has a row per thread track: with hundreds of thousands of tracks (thread churn over a long run)
    // rebuilding it costs milliseconds. It is rebuilt at once when something the user controls changed, every frame
    // while that is cheap, and otherwise at most every max(100 ms, 20 x its cost) so that live data (new tracks,
    // deeper lanes) shows up shortly while idle frames stay cheap.
    const uint64_t now = monotonic_ns();
    sync_pins();
    drop_reused_arranged();
    const uint64_t sig = layout_signature();
    const bool forced = layout_dirty_ || sig != layout_sig_ || rows_.empty();
    // (Fiber packing and track classification only advance here too, so the rows always match them.)
    if (!forced && layout_cost_ns_ > 1000000ull &&
        now - layout_ns_ < std::max<uint64_t>(100000000ull, layout_cost_ns_ * 20))
        return;
    layout_dirty_ = false;
    layout_sig_ = sig;
    layout_ns_ = now;
    if (++layout_gen_ == 0) layout_gen_ = 1;
    // Linger (hide_idle_tracks): not after a jump of the view, nor during the animation of one (zoom_to); its state
    // starts over afterwards.
    const float linger_s = std::isfinite(settings.idle_linger_s) ? std::clamp(settings.idle_linger_s, 0.0f, 60.0f) : 0;
    linger_on_ =
        settings.hide_idle_tracks && linger_s > 0 && !linger_reset_ && !(animating_ && anim_rate_ == kZoomToRate);
    linger_reset_ = false;
    linger_now_ = now;
    linger_ns_ = uint64_t(double(linger_s) * 1e9);
    if (linger_on_) {
        linger_.resize(m_.tracks().size());
    } else {
        linger_.clear();
        for (GroupState& g : groups_) g.row_linger.clear();
    }
    update_track_filter();
    track_relevant_.assign(m_.tracks().size(), 0);  // filter_relevance
    rows_.clear();
    // Track classification and fiber packing of the shown processes, before anything is laid out: the band takes
    // threads and fiber groups out of their processes (a process that is collapsed is packed only for the band).
    bool fiber_pins = false;
    for (const Pin& p : pins_) fiber_pins = fiber_pins || p.kind == PinKind::Fibers;
    for (uint32_t si : order_) {
        if (si >= m_.streams().size() || si >= groups_.size() || !groups_[si].visible) continue;
        GroupState& g = groups_[si];
        classify_tracks(si, g);
        if (!g.collapsed || fiber_pins) pack_fibers(si, g);
        mark_band_groups(si, g);
    }
    build_band();
    float y = 0;
    const float gap = std::round(lane_h_ * 0.3f);
    // A track as a header row and one row holding all its lanes (depth lanes, then the overflow rows), of which only
    // the visible lanes are drawn. Thread and custom tracks in their process; any track in the arranged section.
    const bool idle = settings.hide_idle_tracks;
    // The view range in a stream's local time.
    auto local_view = [&](uint32_t si, int64_t& l0, int64_t& l1) {
        const int64_t off = m_.stream(si).display_offset();
        l0 = sat_sub(start_, off);
        l1 = sat_sub(view_end(), off);
    };
    // use: what of the track is in view (hide_idle_tracks), else null (everything is laid out). tag: the header's
    // Row::lane (0, 1 in the arranged section, kGroupLane in a thread group).
    auto add_track = [&](uint32_t si, uint32_t ti, int32_t tag, const ViewUse* use) {
        const Track& t = m_.track(ti);
        TrackGeom& tg = geom_[ti];
        tg.frame = layout_gen_;
        rows_.push_back(Row{RowType::TrackHeader, y, header_h_, si, ti, tag, 0});
        tg.header_y = y + header_h_ * 0.5f;
        y += header_h_;
        tg.lanes_y = y;
        if (track_collapsed_[ti]) {
            tg.lanes = 0;
            tg.overflow = 0;
            tg.collapsed = true;
            return;
        }
        tg.collapsed = false;
        // Depth rows down to the deepest zone in view (hide_idle_tracks), overflow rows when one has a zone in view.
        // With a depth limit the overflow rows are hidden too (they are counted in the "+N deeper" hint).
        const uint32_t nl = use ? std::min(depth_rows(t), use->depth_rows) : depth_rows(t);
        const uint32_t n_over = settings.max_depth_shown > 0 || (use && !use->overflow)
                                    ? 0
                                    : static_cast<uint32_t>(t.overflow_lanes().size());
        tg.lanes = nl;
        tg.overflow = n_over;
        if (nl + n_over > 0) {
            rows_.push_back(Row{RowType::Lanes, y, lane_h_ * float(nl + n_over), si, ti, int32_t(nl), nl + n_over});
            y += lane_h_ * float(nl + n_over);
        }
        rows_.push_back(Row{RowType::Gap, y, 3, si, ti, 0, 0});
        y += 3;
    };
    // Arranged section: the tracks of the related zones in flow order (hidden processes and names stay hidden).
    if (!arranged_.empty()) {
        const size_t hdr = rows_.size();
        for (uint32_t ti : arranged_) {
            if (ti >= m_.tracks().size() || track_band_[ti]) continue;  // (pinned: in the band)
            const uint32_t si = m_.track(ti).stream;
            if (si >= groups_.size() || !groups_[si].visible) continue;
            track_relevant_[ti] = 1;
            if (track_filtered(ti)) continue;
            if (rows_.size() == hdr) {
                rows_.push_back(Row{RowType::ArrangeHeader, y, header_h_, si, 0, 0, 0});
                y += header_h_;
            }
            // (Arranged tracks stay when idle: the section shows the whole flow, only their depth rows follow
            // the view.)
            ViewUse use;
            if (idle) {
                int64_t l0 = 0, l1 = 0;
                local_view(si, l0, l1);
                use = linger_use(ti, view_use(m_.track(ti), l0, l1));
                keep_selection_row(ti, m_.track(ti), use);
            }
            add_track(si, ti, 1, idle ? &use : nullptr);
        }
        if (rows_.size() > hdr) y += gap * 2;
        // Focus: the arranged section alone (unless none of its tracks is shown). The processes keep their previous
        // layout generation, so geom_of reports their tracks as not laid out (flow arrows to them are skipped).
        if (arrange_focus_ && rows_.size() > hdr) {
            content_h_ = y;
            layout_cost_ns_ = monotonic_ns() - now;
            return;
        }
    }
    for (uint32_t si : order_) {
        if (si >= m_.streams().size()) continue;
        GroupState& g = groups_[si];
        const Stream& s = m_.stream(si);
        if (!g.visible) continue;
        const float proc_y = y;
        rows_.push_back(Row{RowType::ProcHeader, y, proc_h_, si, 0, 0, 0});
        y += proc_h_;
        g.layout_gen = layout_gen_;  // (classified and packed above)
        g.proc_y = proc_y;
        g.layout_collapsed = g.collapsed;
        g.layout_fibers_collapsed = false;
        g.row_y.clear();
        g.idle_tracks = 0;
        for (GroupState::ThreadGroup& tg : g.thread_groups) tg.laid_out = false;
        if (g.collapsed) {
            for (uint32_t ti : g.thread_tracks) track_relevant_[ti] = 1;  // (its fibers: by group)
            // Every track of the group sits on the process header (geom_of derives it).
            g.collapsed_y = proc_y + proc_h_ * 0.5f;
            y += gap;
            continue;
        }
        for (uint32_t i = 0; i < s.frame_sets().size(); ++i) {
            rows_.push_back(Row{RowType::FrameSet, y, frame_h_, si, i, 0, 0});
            y += frame_h_;
        }
        int64_t l0 = 0, l1 = 0;
        local_view(si, l0, l1);
        // Thread (and custom) tracks, except those in the arranged section or the pinned band. Idle ones
        // (hide_idle_tracks) are left out, except the selection's track; tracks without any data follow
        // show_empty_tracks.
        // Thread groups: threads of one name, two or more of them here, sit together under a header row at the place
        // of the first of them (the group stays while some of them go idle: its header goes only with the last).
        std::vector<uint32_t> cand;      // threads to lay out, in the process's order
        std::vector<uint32_t> group_of;  // per candidate: its thread group, or kNone
        std::vector<GroupState::ThreadGroup> tgroups;
        {
            std::unordered_map<std::string_view, uint32_t> by_name;  // (into the tracks' names, during this loop)
            for (uint32_t ti : g.thread_tracks) {
                const Track& t = m_.track(ti);
                if (t.is_fiber() || is_arranged(ti) || track_band_[ti]) continue;
                if (!settings.show_empty_tracks && !track_has_data(t)) {
                    geom_[ti].frame = 0;
                    continue;
                }
                cand.push_back(ti);
                uint32_t gi = kNone;
                if (!t.name.empty()) {
                    auto [it, added] = by_name.try_emplace(std::string_view(t.name), uint32_t(tgroups.size()));
                    if (added) tgroups.emplace_back().name = t.name;
                    gi = it->second;
                    tgroups[gi].members.push_back(ti);
                }
                group_of.push_back(gi);
            }
            // A name of one thread is no group.
            std::vector<uint32_t> renum(tgroups.size(), kNone);
            uint32_t n = 0;
            for (uint32_t i = 0; i < tgroups.size(); ++i)
                if (tgroups[i].members.size() >= 2) {
                    renum[i] = n;
                    if (n != i) tgroups[n] = std::move(tgroups[i]);
                    ++n;
                }
            tgroups.resize(n);
            for (uint32_t& gi : group_of)
                if (gi != kNone) gi = renum[gi];
        }
        // Whether a thread is laid out (else it is idle or hidden by the filter); its use of the view in `use`.
        auto shown = [&](uint32_t ti, ViewUse& use) {
            const Track& t = m_.track(ti);
            const bool filtered = track_filtered(ti);
            // (The selection's track stays, with the row of the selected zone: keep_selection_row.) Hidden tracks
            // are checked for use too: filter_relevance tells whether showing them would add a row.
            if (idle) {
                use = linger_use(ti, view_use(t, l0, l1));  // (the selection's row does not linger)
                keep_selection_row(ti, t, use);
                if (!use.any() && track_has_data(t) && ti != selected_.track) {
                    geom_[ti].frame = 0;
                    if (!filtered) ++g.idle_tracks;
                    return false;
                }
            }
            track_relevant_[ti] = 1;
            if (filtered) {
                geom_[ti].frame = 0;
                return false;
            }
            return true;
        };
        std::vector<uint8_t> group_done(tgroups.size(), 0);
        std::vector<uint32_t> members;
        std::vector<ViewUse> uses;
        for (size_t c = 0; c < cand.size(); ++c) {
            const uint32_t ti = cand[c], gi = group_of[c];
            if (gi == kNone) {
                ViewUse use;
                if (shown(ti, use)) add_track(si, ti, 0, idle ? &use : nullptr);
                continue;
            }
            if (group_done[gi]) continue;
            group_done[gi] = 1;
            GroupState::ThreadGroup& tg = tgroups[gi];
            members.clear();
            uses.clear();
            for (uint32_t mi : tg.members) {
                ViewUse use;
                if (!shown(mi, use)) continue;
                members.push_back(mi);
                uses.push_back(use);
            }
            tg.shown = static_cast<uint32_t>(members.size());
            tg.open = thread_group_open(si, tg.name);
            if (members.empty()) continue;  // (all idle or hidden)
            tg.laid_out = true;
            tg.y = y;
            rows_.push_back(Row{RowType::ThreadGroup, y, lane_h_, si, gi, 0, 0});
            y += lane_h_;
            if (tg.open) {
                for (size_t k = 0; k < members.size(); ++k)
                    add_track(si, members[k], kGroupLane, idle ? &uses[k] : nullptr);
                continue;
            }
            // Collapsed: its threads sit on the header row (flows, marks), as in a collapsed process.
            for (uint32_t mi : members) {
                TrackGeom& mg = geom_[mi];
                mg.frame = layout_gen_;
                mg.header_y = mg.lanes_y = tg.y + lane_h_ * 0.5f;
                mg.lanes = mg.overflow = 0;
                mg.collapsed = true;
            }
            rows_.push_back(Row{RowType::Gap, y, 3, si, 0, 0, 0});
            y += 3;
        }
        g.thread_groups = std::move(tgroups);
        // Fibers: a header row per group (alive-count strip), then the packed rows of the expanded groups (arranged
        // fibers leave a gap in their row). Groups hidden by the filter are left out, and the whole section when
        // all are.
        // With hide_idle_tracks only fiber rows holding a fiber alive in view (or the selection) are laid out, and
        // only groups having such a row. Groups in the pinned band are not in their process.
        std::vector<uint8_t> row_active;
        if (idle) active_fiber_rows(si, g, row_active);
        size_t shown_groups = 0;
        for (GroupState::FiberGroup& fg : g.fiber_groups) {
            fg.layout_hidden = name_hidden(true, fg.key);
            fg.layout_idle = false;
            if (fg.layout_band) continue;
            if (idle) {
                fg.layout_idle = true;
                for (uint32_t r = fg.first_row; r < fg.first_row + fg.rows && r < row_active.size(); ++r)
                    if (row_active[r]) fg.layout_idle = false;
            }
            shown_groups += fg.layout_hidden || fg.layout_idle ? 0 : 1;
        }
        if (shown_groups > 0) {
            const float hdr_y = y;
            rows_.push_back(Row{RowType::FiberHeader, y, header_h_, si, 0, 0, 0});
            y += header_h_;
            if (g.fibers_collapsed) {
                g.layout_fibers_collapsed = true;
                g.fibers_collapsed_y = hdr_y + header_h_ * 0.5f;
            } else {
                g.row_y.assign(g.fiber_rows.size(), -1.0f);
                for (uint32_t gi = 0; gi < g.fiber_groups.size(); ++gi) {
                    GroupState::FiberGroup& fg = g.fiber_groups[gi];
                    if (fg.layout_band) continue;  // (laid out by build_band)
                    if (fg.layout_hidden || fg.layout_idle) {
                        fg.layout_open = false;
                        continue;
                    }
                    fg.y = y;
                    fg.layout_open = fiber_group_open(g, fg);
                    rows_.push_back(Row{RowType::FiberGroup, y, lane_h_, si, gi, 0, 0});
                    y += lane_h_;
                    if (!fg.layout_open) continue;
                    for (uint32_t r = fg.first_row; r < fg.first_row + fg.rows && r < g.fiber_rows.size(); ++r) {
                        if (idle && !row_active[r]) continue;
                        const float h = lane_h_ * float(g.row_lanes[r]);
                        rows_.push_back(Row{RowType::FiberRow, y, h, si, r, 0, 0});
                        g.row_y[r] = y;
                        y += h;
                    }
                    rows_.push_back(Row{RowType::Gap, y, 3, si, 0, 0, 0});
                    y += 3;
                }
            }
        }
        // Counter plots: the application's, then the process metrics (header row track 0 / 1). Pinned ones are in
        // the band at the top instead, hidden ones nowhere; the header stays (its menu shows them again).
        for (uint32_t sys = 0; sys < 2; ++sys) {
            bool any = false;
            for (const CounterSeries& c : s.counters()) any = any || is_system_counter(m_.str(c.name)) == (sys != 0);
            if (!any) continue;
            rows_.push_back(Row{RowType::CounterHeader, y, header_h_, si, sys, 0, 0});
            y += header_h_;
            if (sys ? g.sys_counters_collapsed : g.counters_collapsed) continue;
            for (uint32_t i = 0; i < s.counters().size(); ++i) {
                const std::string_view name = m_.str(s.counters()[i].name);
                if (is_system_counter(name) != (sys != 0) || counter_pinned_in(si, name) || counter_hidden(name))
                    continue;
                rows_.push_back(Row{RowType::Counter, y, counter_h_, si, i, 0, 0});
                y += counter_h_;
            }
        }
        y += gap;
    }
    content_h_ = y;
    layout_cost_ns_ = monotonic_ns() - now;
}

void Timeline::mark_band_groups(uint32_t si, GroupState& g) {
    g.band_gen = layout_gen_;
    bool any = false;
    for (GroupState::FiberGroup& fg : g.fiber_groups) {
        // (Pinning shows a hidden group again; hiding it later wins.)
        fg.layout_band = !name_hidden(true, fg.key) && fibers_pinned_in(si, fg.key);
        fg.band_shown = false;
        any = any || fg.layout_band;
    }
    g.band_row_y.assign(any ? g.fiber_rows.size() : 0, kNoRowY);
}

void Timeline::active_fiber_rows(uint32_t si, GroupState& g, std::vector<uint8_t>& out) {
    const int64_t off = m_.stream(si).display_offset();
    const int64_t l0 = sat_sub(start_, off), l1 = sat_sub(view_end(), off);
    out.assign(g.fiber_rows.size(), 0);
    for (size_t r = 0; r < g.fiber_rows.size(); ++r) {
        // Fibers of a row do not overlap and are sorted by begin: the first one ending at or after l0 decides.
        const auto& row = g.fiber_rows[r];
        const auto& pend = g.row_prefix_end[r];
        const size_t i = size_t(std::lower_bound(pend.begin(), pend.end(), l0) - pend.begin());
        if (i >= row.size()) continue;
        auto it = g.fiber_life.find(row[i]);
        out[r] = it != g.fiber_life.end() && it->second.first <= l1 ? 1 : 0;
    }
    // Rows idle for less than the linger time stay (by row index: a re-pack may move fibers to other rows, which then
    // stay at most that long). (Before the selection's row, which does not linger.)
    if (linger_on_) {
        g.row_linger.resize(out.size(), 0);
        for (size_t r = 0; r < out.size(); ++r) {
            if (out[r]) g.row_linger[r] = linger_now_ + linger_ns_;
            else if (linger_now_ < g.row_linger[r]) out[r] = 1;
        }
    }
    if (selected_.valid() && selected_.track < m_.tracks().size() && m_.track(selected_.track).stream == si) {
        auto it = g.fiber_life.find(selected_.track);
        if (it != g.fiber_life.end() && it->second.row < out.size()) out[it->second.row] = 1;
    }
}

void Timeline::build_band() {
    // Per pin (in band order), what it stands for in each shown process (in process order), whether the process is
    // collapsed or not and also while the arranged section has the focus; an item pinned twice (a thread by its
    // name and on its own) is shown once, at its first pin. Hidden names stay hidden.
    pinned_rows_.clear();
    band_items_.clear();
    track_band_.assign(m_.tracks().size(), 0);
    const bool idle = settings.hide_idle_tracks;
    std::vector<uint8_t> row_active;
    auto begin_item = [&](uint32_t si) {
        BandItem it;
        it.first_row = static_cast<uint32_t>(pinned_rows_.size());
        it.stream = si;
        return it;
    };
    auto end_item = [&](BandItem& it, float h) {
        it.rows = static_cast<uint32_t>(pinned_rows_.size()) - it.first_row;
        it.h = h;
        band_items_.push_back(it);
    };
    // A thread: its header and its rows (depth rows, then overflow rows), with hide_idle_tracks those in view as in
    // its process (it stays when idle, as in the arranged section). TrackGeom positions are set by draw() for the
    // band's place on screen.
    auto add_thread = [&](uint32_t si, uint32_t ti, uint32_t pi) {
        if (ti >= m_.tracks().size() || track_band_[ti]) return;
        const Track& t = m_.track(ti);
        if (t.is_fiber() || t.stream != si || track_filtered(ti)) return;
        if (!settings.show_empty_tracks && !track_has_data(t)) return;
        track_band_[ti] = 1;
        track_relevant_[ti] = 1;
        BandItem it = begin_item(si);
        it.track = ti;
        TrackGeom& tg = geom_[ti];
        tg.frame = layout_gen_;
        pinned_rows_.push_back(Row{RowType::TrackHeader, 0, header_h_, si, ti, kBandLane, pi});
        float y = header_h_;
        tg.collapsed = track_collapsed_[ti] != 0;
        tg.lanes = tg.overflow = 0;
        if (!tg.collapsed) {
            ViewUse use;
            if (idle) {
                const int64_t off = m_.stream(si).display_offset();
                use = linger_use(ti, view_use(t, sat_sub(start_, off), sat_sub(view_end(), off)));
                keep_selection_row(ti, t, use);
            }
            tg.lanes = idle ? std::min(depth_rows(t), use.depth_rows) : depth_rows(t);
            tg.overflow = settings.max_depth_shown > 0 || (idle && !use.overflow)
                              ? 0
                              : static_cast<uint32_t>(t.overflow_lanes().size());
            if (const uint32_t n = tg.lanes + tg.overflow; n > 0) {
                pinned_rows_.push_back(Row{RowType::Lanes, y, lane_h_ * float(n), si, ti, int32_t(tg.lanes), n});
                y += lane_h_ * float(n);
            }
        }
        pinned_rows_.push_back(Row{RowType::Gap, y, 3, si, ti, 0, 0});
        end_item(it, y + 3);
    };
    // A fiber group: its header (alive-count strip) and, expanded, its rows as in the process.
    auto add_group = [&](uint32_t si, GroupState& g, uint32_t gi, uint32_t pi) {
        GroupState::FiberGroup& fg = g.fiber_groups[gi];
        fg.layout_open = fiber_group_open(g, fg);
        fg.layout_hidden = fg.layout_idle = false;
        BandItem it = begin_item(si);
        it.group = gi;
        pinned_rows_.push_back(Row{RowType::FiberGroup, 0, lane_h_, si, gi, kBandLane, pi});
        float y = lane_h_;
        if (fg.layout_open) {
            if (idle) active_fiber_rows(si, g, row_active);
            for (uint32_t r = fg.first_row; r < fg.first_row + fg.rows && r < g.fiber_rows.size(); ++r) {
                if (idle && !row_active[r]) continue;
                const float h = lane_h_ * float(g.row_lanes[r]);
                pinned_rows_.push_back(Row{RowType::FiberRow, y, h, si, r, kBandLane, pi});
                y += h;
            }
        }
        pinned_rows_.push_back(Row{RowType::Gap, y, 3, si, 0, 0, 0});
        end_item(it, y + 3);
    };
    std::vector<std::pair<uint32_t, uint32_t>> groups_added;  // (stream, group)
    for (uint32_t pi = 0; pi < pins_.size(); ++pi) {
        const Pin& p = pins_[pi];
        if (p.kind == PinKind::Counter && counter_hidden(p.name)) continue;
        for (uint32_t si : order_) {
            if (si >= m_.streams().size() || si >= groups_.size() || !groups_[si].visible) continue;
            if (p.stream != kNone && p.stream != si) continue;
            GroupState& g = groups_[si];
            switch (p.kind) {
                case PinKind::Counter: {
                    const auto& cs = m_.stream(si).counters();
                    for (uint32_t i = 0; i < cs.size(); ++i) {
                        if (m_.str(cs[i].name) != p.name) continue;
                        BandItem it = begin_item(si);
                        it.counter = true;
                        pinned_rows_.push_back(Row{RowType::Counter, 0, 0, si, i, kBandLane, pi});
                        end_item(it, 0);
                    }
                    break;
                }
                case PinKind::Thread:
                    if (p.track != kNone) {
                        add_thread(si, p.track, pi);
                    } else {
                        for (uint32_t ti : g.thread_tracks)
                            if (!track_band_[ti] && !m_.track(ti).is_fiber() && track_label(ti) == p.name)
                                add_thread(si, ti, pi);
                    }
                    break;
                case PinKind::Fibers:
                    for (uint32_t gi = 0; gi < g.fiber_groups.size(); ++gi) {
                        if (!g.fiber_groups[gi].layout_band || g.fiber_groups[gi].key != p.name) continue;
                        const std::pair<uint32_t, uint32_t> key{si, gi};
                        if (std::find(groups_added.begin(), groups_added.end(), key) != groups_added.end()) continue;
                        groups_added.push_back(key);
                        add_group(si, g, gi, pi);
                    }
                    break;
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------------------------------------------
void Timeline::handle_input(const ImVec2& amin, const ImVec2& amax, bool hovered) {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 mp = io.MousePos;
    const bool in_area = hovered && mp.x >= amin.x && mp.x < amax.x && mp.y >= amin.y && mp.y < amax.y;
    const bool in_labels = hovered && mp.x < amin.x && mp.y >= amin.y && mp.y < amax.y;

    // Wheel: zoom around the cursor; Shift/Ctrl+wheel or wheel over the labels scrolls vertically: the pinned band
    // on its own while the mouse is over it and it scrolls, else the rows. (The wheel over the scrollbars, right of
    // the child: draw.)
    const bool over_band = mp.y >= band_y0_screen_ && mp.y < band_y1_screen_;
    if ((in_area || in_labels) && io.MouseWheel != 0.0f) {
        if (over_band && band_content_h_ > band_view_h_ &&
            (in_labels || io.KeyShift || io.KeyCtrl || band_bar_active_ || band_ui_hot_)) {
            band_scroll_ =
                std::clamp(band_scroll_ - io.MouseWheel * lane_h_ * 3.0f, 0.0f, band_content_h_ - band_view_h_);
        } else if (in_labels || io.KeyShift || io.KeyCtrl) {
            ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() - io.MouseWheel * lane_h_ * 3.0f));
        } else {
            wheel_zoom(io.MouseWheel, mp.x - area_x0_);
        }
    }
    if (in_area && io.MouseWheelH != 0.0f) pan_px(double(io.MouseWheelH) * 40.0);

    if (drag_button_ < 0 && in_area && !band_ui_hot_) {  // (not on the band's edge or scrollbar)
        for (int b = 0; b < 3; ++b) {
            if (!ImGui::IsMouseClicked(b)) continue;
            drag_button_ = b;
            dragging_ = false;
            drag_start_ = mp;
            drag_start_view_ = start_;
            drag_start_scroll_ = ImGui::GetScrollY();
            offset_drag_stream_ = kNone;
            if (b == 0 && io.KeyCtrl && hover_.kind == Hover::Kind::ProcessHeader) {
                offset_drag_stream_ = hover_.stream;
                offset_drag_start_ = m_.stream(hover_.stream).user_offset_ns;
            }
            if (b == 0 && ImGui::IsMouseDoubleClicked(0)) {
                if (hover_.kind == Hover::Kind::Zone) zoom_to_zone(hover_.ref, true);
                else if (hover_.kind == Hover::Kind::Merged || hover_.kind == Hover::Kind::Frame) {
                    user_navigated_ = true;
                    follow_live = false;
                    zoom_to(hover_.t0, hover_.t1, true);
                }
            }
            break;
        }
    }
    if (drag_button_ < 0) return;
    const bool range_mode = drag_button_ == 1 || (drag_button_ == 0 && io.KeyShift);
    if (ImGui::IsMouseDown(drag_button_)) {
        const float dx = mp.x - drag_start_.x, dy = mp.y - drag_start_.y;
        if (!dragging_ && (std::fabs(dx) > 3 || std::fabs(dy) > 3)) dragging_ = true;
        if (!dragging_) return;
        if (offset_drag_stream_ != kNone && offset_drag_stream_ < m_.streams().size()) {
            m_.set_user_offset(offset_drag_stream_, sat_add(offset_drag_start_, sat_llround(double(dx) * npp_)));
            ImGui::SetTooltip("time offset %s",
                              format_duration_precise(m_.stream(offset_drag_stream_).user_offset_ns).c_str());
        } else if (range_mode) {
            set_range(t_of(drag_start_.x), t_of(std::clamp(mp.x, amin.x, amax.x)));
        } else {
            start_ = sat_sub(drag_start_view_, sat_llround(double(dx) * npp_));
            ImGui::SetScrollY(std::max(0.0f, drag_start_scroll_ - dy));
            if (std::fabs(dx) > 3) {
                user_navigated_ = true;
                follow_live = false;
                animating_ = false;
            }
        }
        return;
    }
    // Released.
    if (!dragging_) {
        if (drag_button_ == 0 && !io.KeyShift) {
            switch (hover_.kind) {
                case Hover::Kind::Zone: select(hover_.ref, false); break;
                case Hover::Kind::Merged:
                case Hover::Kind::Instants:
                case Hover::Kind::Messages: {
                    user_navigated_ = true;
                    follow_live = false;
                    const int64_t pad = sat_add(sat_sub(hover_.t1, hover_.t0) / 10, 50);
                    zoom_to(sat_sub(hover_.t0, pad), sat_add(hover_.t1, pad), true);
                    break;
                }
                case Hover::Kind::FiberGroup: {
                    // Click on a group's strip: expand / collapse it.
                    if (hover_.stream >= groups_.size()) break;
                    GroupState& g = groups_[hover_.stream];
                    if (hover_.index >= g.fiber_groups.size()) break;
                    const GroupState::FiberGroup& fg = g.fiber_groups[hover_.index];
                    g.fiber_group_open[fg.key] = !fg.layout_open;
                    layout_dirty_ = true;
                    break;
                }
                case Hover::Kind::ThreadGroup: {  // (its strip, as its label)
                    if (hover_.stream >= groups_.size() || hover_.index >= groups_[hover_.stream].thread_groups.size())
                        break;
                    const std::string name = groups_[hover_.stream].thread_groups[hover_.index].name;
                    set_thread_group_open(hover_.stream, name, !thread_group_open(hover_.stream, name));
                    break;
                }
                case Hover::Kind::None: selected_ = {}; break;
                default: break;
            }
        } else if (drag_button_ == 1 && hover_.kind == Hover::Kind::Zone) {
            ctx_ref_ = hover_.ref;
            ctx_from_panel_ = false;
            open_ctx_ = true;
        } else if (drag_button_ == 1) {
            range_valid_ = false;
        }
    } else if (range_mode && range_valid_ && sat_sub(range_t1_, range_t0_) < sat_llround(npp_ * 2)) {
        range_valid_ = false;  // a degenerate range is not useful
    }
    drag_button_ = -1;
    dragging_ = false;
    offset_drag_stream_ = kNone;
}

}  // namespace svkt::viewer
