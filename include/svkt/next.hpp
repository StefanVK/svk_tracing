// SVKT — PROTOTYPE of a chainable instrumentation API (SVKTX_* macros), next to the SVKT_* macros of
// svkt.hpp. Not a public API yet: it exists to measure the design before the SVKT_* macros are replaced.
//
//   SVKTX_ZONE("decode");                                         // 32 bytes, like svkt::Zone
//   SVKTX_ZONE("decode", svkt::Level::Detail, svkt::Color{0xff8000});
//   SVKTX_ZONE("acquire").args("camera", cam, "image_id", id);    // payload sized at compile time
//   SVKTX_ZONE("model").name(model_name).flow_end(flow);          // runtime name: replaces SVKT_ZONE_DYN
//   SVKTX_ZONE("job").name([&] { return std::format("job {}", n); });   // called only for an active zone
//   SVKTX_ZONE_VAR(z, "render"); ... z.arg("bytes", n);           // args added later (fixed buffer)
//   SVKTX_FUNCTION();  SVKTX_FUNCTION(svkt::Level::Detail);
//   SVKTX_INSTANT("grab failed", svkt::Severity::Error).args("camera", id, "rc", rc);
//
// Options (trailing, constant, any order): svkt::Level, svkt::Color, and for instants svkt::Severity
// (Warning / Error make the default level Critical, as SVKT_WARN / SVKT_ERROR do).
//
// How it works: the chained calls (.args/.arg/.name/.flow_*/.severity) only collect references to their
// arguments and add up the payload size at compile time (see "the chain" below). At the end of the macro's
// statement the zone is constructed once with exactly that room, begun in place, and the items are encoded
// straight into it if the zone is active (not filtered). Numbers, bools, flows, string-literal keys and
// string-literal values are sized exactly; the runtime strings of one call (std::string, string_view, char*,
// a char buffer, a runtime name) share a budget of kStringBudget bytes, filled in order and cut (TRUNCATED)
// when it runs out. The exact-size items of a call are reserved first, so a long string never pushes them
// out. .args<B>(...) / .name<B>(...) set the budget of one call.
//
// Rules: every chained call must stay inside the macro's statement (the zone object is hidden); one zone
// macro per line (as for SVKT_ZONE). The zone begins after its chained arguments are evaluated (they are
// function arguments of the chain), so their cost is not inside the zone. Chained arguments are evaluated
// whenever the macro is compiled in, also for a zone whose level is stripped by SVKT_MIN_COMPILE_LEVEL (with
// SVKT_ENABLED=0 they are not evaluated); they are encoded only for an active zone. Use the invocable form
// of .name() for an expensive name.
#pragma once

#include <svkt/svkt.hpp>

#include <concepts>
#include <cstring>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

// The chain and the encoders are small templates that must be inlined into the instrumented function, or the
// hot path pays a call plus a closure per link (clang 18 at -O3 did not inline an earlier version's link
// constructor: +8..+14 ns per zone with args).
#if defined(_MSC_VER) && !defined(__clang__)
#define SVKTX_AI_ __forceinline
#define SVKTX_AI_FN_ __forceinline
#define SVKTX_LAMBDA_AI_
#else
#define SVKTX_AI_ __attribute__((always_inline))
#define SVKTX_AI_FN_ inline __attribute__((always_inline))
#define SVKTX_LAMBDA_AI_ __attribute__((always_inline))
#endif

namespace svkt {

struct Color {
    uint32_t rgb;
};

namespace detail {
// Prototype entry points (src/client/core.cpp).
// Ends a zone begun by zone_begin / zone_begin_fiber with a payload of any size (up to a record); pl_flags
// carries TRUNCATED and the severity bits.
void zone_end_x(ZoneState& z, const uint8_t* pl, uint32_t pl_len, uint16_t pl_flags) noexcept;
// An instant with a payload of any size; flags carries TRUNCATED and the severity bits.
void instant_x(const SourceLoc& loc, const uint8_t* pl, uint32_t pl_len, uint16_t flags) noexcept;
}  // namespace detail

namespace x {

inline constexpr uint32_t kStringBudget = 256;  // default room for the runtime strings of one call
inline constexpr uint32_t kVarBytes = 128;      // payload of SVKTX_ZONE_VAR

// ---- options -------------------------------------------------------------------------------------------
struct Opts {
    Level level = Level::Normal;
    bool has_level = false;
    uint32_t color = 0;
    Severity sev = Severity::Info;
};
constexpr void apply_opt(Opts& o, Level l) noexcept {
    o.level = l;
    o.has_level = true;
}
constexpr void apply_opt(Opts& o, Color c) noexcept { o.color = c.rgb; }
constexpr void apply_opt(Opts& o, Severity s) noexcept { o.sev = s; }
template <class... A>
constexpr Opts opts(A... a) noexcept {
    Opts o;
    (apply_opt(o, a), ...);
    return o;
}
constexpr Level instant_level(const Opts& o) noexcept {
    return (o.has_level || o.sev == Severity::Info) ? o.level : Level::Critical;
}

// ---- payload encoding (the TLV format of detail::pl_*, into a buffer of any size) -----------------------
namespace enc {

template <class T>
using R = std::remove_reference_t<T>;
template <class T>
using D = std::remove_cvref_t<T>;

// An array of const char (a string literal, a static const char[]): its size bounds the length.
template <class T>
inline constexpr bool is_lit_v = std::is_array_v<R<T>> && std::is_same_v<std::remove_extent_t<R<T>>, const char>;
template <class T>
inline constexpr bool is_num_v =
    std::is_same_v<D<T>, bool> || std::is_enum_v<D<T>> || std::is_integral_v<D<T>> || std::is_floating_point_v<D<T>>;
template <class T>
inline constexpr bool is_str_v =
    !is_num_v<T> && (std::is_convertible_v<const D<T>&, std::string_view> ||
                     std::is_same_v<std::decay_t<T>, const char*> || std::is_same_v<std::decay_t<T>, char*>);

template <class T>
constexpr uint32_t lit_len() noexcept {
    return static_cast<uint32_t>(std::extent_v<R<T>> > 0 ? std::extent_v<R<T>> - 1 : 0);
}

// Exact bytes of a value (strings: the 2-byte length plus, for a literal, its bytes) and whether it
// draws on the call's string budget.
template <class V>
constexpr uint32_t value_fixed() noexcept {
    static_assert(is_num_v<V> || is_str_v<V>,
                  "svkt: unsupported arg value type (use integer, float, bool or string-like)");
    if constexpr (std::is_same_v<D<V>, bool>) return 1;
    else if constexpr (is_num_v<V>) return 8;
    else if constexpr (is_lit_v<V>) return 2 + lit_len<V>();
    else return 2;
}
template <class V>
constexpr bool value_runtime() noexcept {
    return is_str_v<V> && !is_lit_v<V>;
}
template <class K>
constexpr uint32_t key_fixed() noexcept {
    if constexpr (is_lit_v<K>) return lit_len<K>() < 255 ? lit_len<K>() : 255;
    else return 0;
}

template <class... P>
struct Pairs {
    static constexpr uint32_t fixed = 0;
    static constexpr bool runtime = false;
};
template <class K, class V, class... Rest>
struct Pairs<K, V, Rest...> {
    static constexpr uint32_t fixed = 3 + key_fixed<K>() + value_fixed<V>() + Pairs<Rest...>::fixed;
    static constexpr bool runtime = !is_lit_v<K> || value_runtime<V>() || Pairs<Rest...>::runtime;
};

struct Sink {
    uint8_t* buf;
    uint32_t len;
    uint16_t flags;
    SVKTX_AI_ void put(const void* s, size_t n) noexcept {
        std::memcpy(buf + len, s, n);
        len += static_cast<uint32_t>(n);
    }
    SVKTX_AI_ void put8(uint8_t v) noexcept { buf[len++] = v; }
    // Room up to lim (the capacity minus the bytes reserved for exact-size items after this one).
    uint32_t room(uint32_t lim) const noexcept { return lim > len ? lim - len : 0; }
};

inline bool arg_head(Sink& s, uint32_t lim, std::string_view key, uint8_t type, size_t value_min) noexcept {
    const uint32_t r = s.room(lim);
    if (r < 3 + value_min + (key.empty() ? 0 : 1)) {
        s.flags |= detail::kPlTruncated;
        return false;
    }
    const size_t l = r - 3 - value_min;
    const size_t kl = detail::utf8_fit(key, l < 255 ? l : 255);
    if (kl < key.size()) {
        s.flags |= detail::kPlTruncated;
        if (kl == 0) return false;
    }
    const uint8_t h[3] = {detail::kPlTagArg, type, static_cast<uint8_t>(kl)};
    s.put(h, 3);
    if (kl) s.put(key.data(), kl);
    return true;
}
inline void arg_str(Sink& s, uint32_t lim, std::string_view key, std::string_view v) noexcept {
    if (!arg_head(s, lim, key, detail::kPlArgStr, 2)) return;
    const size_t n = detail::utf8_fit(v, s.room(lim) - 2);
    if (n < v.size()) s.flags |= detail::kPlTruncated;
    const uint16_t n16 = static_cast<uint16_t>(n);
    s.put(&n16, 2);
    if (n) s.put(v.data(), n);
}
template <class T>
inline void arg(Sink& s, uint32_t lim, std::string_view key, const T& v) noexcept {
    using V = D<T>;
    if constexpr (std::is_same_v<V, bool>) {
        if (arg_head(s, lim, key, detail::kPlArgBool, 1)) s.put8(v ? 1 : 0);
    } else if constexpr (std::is_enum_v<V>) {
        arg(s, lim, key, static_cast<std::underlying_type_t<V>>(v));
    } else if constexpr (std::is_integral_v<V> && std::is_signed_v<V>) {
        const int64_t x = static_cast<int64_t>(v);
        if (arg_head(s, lim, key, detail::kPlArgI64, 8)) s.put(&x, 8);
    } else if constexpr (std::is_integral_v<V>) {
        const uint64_t x = static_cast<uint64_t>(v);
        if (arg_head(s, lim, key, detail::kPlArgU64, 8)) s.put(&x, 8);
    } else if constexpr (std::is_floating_point_v<V>) {
        const double x = static_cast<double>(v);
        if (arg_head(s, lim, key, detail::kPlArgF64, 8)) s.put(&x, 8);
    } else if constexpr (std::is_same_v<std::decay_t<T>, const char*> || std::is_same_v<std::decay_t<T>, char*>) {
        const char* p = v;
        arg_str(s, lim, key, p ? std::string_view(p) : std::string_view());
    } else {
        arg_str(s, lim, key, std::string_view(v));
    }
}

// A string literal's bytes: its array size minus the terminator, unless the array is longer than its text
// (a `static const char k[64] = "abc"`); the one-byte test folds away for a literal.
template <class T>
SVKTX_AI_FN_ std::string_view lit_view(const T& a) noexcept {
    constexpr size_t n = lit_len<T>();
    if (n == 0 || a[n - 1] != '\0') return std::string_view(a, n);
    return std::string_view(a);
}
template <class T>
SVKTX_AI_FN_ size_t lit_size(const T& a) noexcept {
    constexpr size_t n = lit_len<T>();
    if (n == 0 || a[n - 1] != '\0') [[likely]]
        return n;
    return std::char_traits<char>::length(a);
}
// Writes a literal's bytes as a constant-size copy of the whole array (inside the room reserved for it: the
// compiler need not see the text to emit plain stores), then advances by its real length `l` (<= the size).
template <class T>
SVKTX_AI_FN_ void put_lit(Sink& s, const T& a, size_t l) noexcept {
    constexpr size_t n = lit_len<T>();
    if constexpr (n > 0) std::memcpy(s.buf + s.len, a, n);
    s.len += static_cast<uint32_t>(l);
}
template <class K>
SVKTX_AI_FN_ std::string_view key_view(const K& k) noexcept {
    if constexpr (is_lit_v<const K&>) return lit_view(k);
    else return std::string_view(k);
}

// An enum's underlying type, any other type itself.
template <class T, bool = std::is_enum_v<T>>
struct num_base {
    using type = T;
};
template <class T>
struct num_base<T, true> {
    using type = std::underlying_type_t<T>;
};
template <class T>
using num_base_t = typename num_base<T>::type;

// An item whose room was reserved exactly (literal key, number / bool / literal value): no room checks.
template <class K, class V>
SVKTX_AI_FN_ void arg_exact(Sink& s, const K& k, const V& v) noexcept {
    static_assert(lit_len<K>() <= 255, "longer keys take the checked path (put_pairs)");
    using T = D<V>;
    uint8_t type;
    if constexpr (std::is_same_v<T, bool>) type = detail::kPlArgBool;
    else if constexpr (std::is_floating_point_v<T>) type = detail::kPlArgF64;
    else if constexpr (is_lit_v<const V&>) type = detail::kPlArgStr;
    else if constexpr (std::is_signed_v<num_base_t<T>>) type = detail::kPlArgI64;
    else type = detail::kPlArgU64;
    const size_t kl = lit_size(k);
    const uint8_t h[3] = {detail::kPlTagArg, type, static_cast<uint8_t>(kl)};
    s.put(h, 3);
    put_lit(s, k, kl);
    if constexpr (std::is_same_v<T, bool>) {
        s.put8(v ? 1 : 0);
    } else if constexpr (std::is_floating_point_v<T>) {
        const double x = static_cast<double>(v);
        s.put(&x, 8);
    } else if constexpr (is_lit_v<const V&>) {
        const size_t vl = lit_size(v);
        const uint16_t n16 = static_cast<uint16_t>(vl);
        s.put(&n16, 2);
        put_lit(s, v, vl);
    } else {
        // signed values are sign-extended to 64 bits (as pl_arg_i64 does), then stored as raw bits
        const uint64_t x = static_cast<uint64_t>(static_cast<int64_t>(static_cast<num_base_t<T>>(v)));
        s.put(&x, 8);
    }
}

// Exact = the buffer has the room Pairs<> computed for these items (a chained call); otherwise (the fixed
// buffer of SVKTX_ZONE_VAR) every item is checked.
template <bool Exact>
SVKTX_AI_FN_ void put_pairs(Sink&, uint32_t) noexcept {}
template <bool Exact, class K, class V, class... Rest>
SVKTX_AI_FN_ void put_pairs(Sink& s, uint32_t cap, K&& k, V&& v, Rest&&... rest) noexcept {
    if constexpr (Exact && is_lit_v<K> && lit_len<K>() <= 255 && !value_runtime<V>()) {
        arg_exact(s, k, v);
    } else {
        // Leave room for the exact-size items after this one. (A chained call's buffer always has it; the
        // fixed buffer of SVKTX_ZONE_VAR may not: then this item gets nothing, never more than the buffer.)
        constexpr uint32_t later = Pairs<Rest...>::fixed;
        arg(s, cap > later ? cap - later : 0, key_view(k), v);
    }
    put_pairs<Exact>(s, cap, std::forward<Rest>(rest)...);
}

inline void name(Sink& s, uint32_t lim, std::string_view n) noexcept {
    const uint32_t r = s.room(lim);
    if (r < 3) {
        s.flags |= detail::kPlTruncated;
        return;
    }
    const size_t l = detail::utf8_fit(n, r - 3);
    if (l < n.size()) s.flags |= detail::kPlTruncated;
    s.put8(detail::kPlTagName);
    const uint16_t l16 = static_cast<uint16_t>(l);
    s.put(&l16, 2);
    if (l) s.put(n.data(), l);
}
SVKTX_AI_FN_ void flow_exact(Sink& s, uint8_t phase, uint64_t id) noexcept {
    if (!id) return;
    const uint8_t h[2] = {detail::kPlTagFlow, phase};
    s.put(h, 2);
    s.put(&id, 8);
}
inline void flow(Sink& s, uint32_t lim, uint8_t phase, uint64_t id) noexcept {
    if (!id) return;
    if (s.room(lim) < 10) {
        s.flags |= detail::kPlTruncated;
        return;
    }
    s.put8(detail::kPlTagFlow);
    s.put8(phase);
    s.put(&id, 8);
}

// Room a runtime name needs: exact for a literal, the budget otherwise.
template <class S, uint32_t B>
constexpr uint32_t name_bytes() noexcept {
    if constexpr (is_lit_v<S>) return 3 + lit_len<S>();
    else return 3 + B;
}

template <size_t N, bool Payload>
struct Store {
    uint16_t len = 0;
    uint16_t flags = 0;
    uint8_t buf[N > 0 ? N : 1];  // intentionally not initialized
};
template <size_t N>
struct Store<N, false> {};

}  // namespace enc

// ---- the chain: what the macro's chained calls build --------------------------------------------------
// The calls chained onto a macro do not encode anything: each returns a Builder that holds references to its
// arguments (they live until the end of the macro's statement) and the payload size so far (kEnd, a compile-
// time constant). The macro ends in `head ->* Builder<Root>{}`; `.` binds tighter than `->*`, so the chain
// attaches to the Builder and operator->* receives the whole chain. It then constructs the zone once, begins
// it in place and, only if it is active, encodes every item straight into the zone's buffer. No zone state
// or payload is copied between links.
namespace chain {

struct Root {
    static constexpr uint32_t kEnd = 0;
    SVKTX_AI_ void fill(enc::Sink&) noexcept {}
};
template <class Prev, class Item>
struct Link {
    static constexpr uint32_t kEnd = Item::kEnd;
    Prev prev;
    Item item;
    SVKTX_AI_ void fill(enc::Sink& s) noexcept {
        prev.fill(s);
        item.fill(s);
    }
};
template <uint32_t End, class... KV>
struct Args {
    static constexpr uint32_t kEnd = End;
    std::tuple<KV&&...> t;
    SVKTX_AI_ void fill(enc::Sink& s) noexcept { fill_(s, std::index_sequence_for<KV...>{}); }

private:
    // Not std::apply: clang 18 left its std::__invoke_impl call in the hot path (+9 ns per zone with args).
    template <size_t... I>
    SVKTX_AI_ void fill_(enc::Sink& s, std::index_sequence<I...>) noexcept {
        enc::put_pairs<true>(s, End, std::forward<KV>(std::get<I>(t))...);
    }
};
template <uint32_t End, class S>
struct Name {
    static constexpr uint32_t kEnd = End;
    S&& n;
    SVKTX_AI_ void fill(enc::Sink& s) noexcept {
        if constexpr (std::is_invocable_v<S&>) enc::name(s, End, std::string_view(n()));  // only when active
        else enc::name(s, End, std::string_view(n));
    }
};
template <uint32_t End>
struct Flow {
    static constexpr uint32_t kEnd = End;
    uint8_t phase;
    uint64_t id;
    SVKTX_AI_ void fill(enc::Sink& s) noexcept { enc::flow_exact(s, phase, id); }
};
template <uint32_t End>
struct Sev {
    static constexpr uint32_t kEnd = End;
    uint16_t bits;
    SVKTX_AI_ void fill(enc::Sink& s) noexcept {
        s.flags = static_cast<uint16_t>((s.flags & ~detail::kPlSeverityMask) | bits);  // the last one wins
    }
};

}  // namespace chain

template <class C>
struct Builder {
    C c;

    template <uint32_t B = kStringBudget, class... KV>
    SVKTX_AI_ auto args(KV&&... kv) && noexcept {
        static_assert(sizeof...(KV) % 2 == 0, "svkt: args() takes key/value pairs");
        using P = enc::Pairs<KV...>;
        using I = chain::Args<C::kEnd + P::fixed + (P::runtime ? B : 0), KV...>;
        return link(I{std::forward_as_tuple(std::forward<KV>(kv)...)});
    }
    template <uint32_t B = kStringBudget, class K, class V>
    SVKTX_AI_ auto arg(K&& k, V&& v) && noexcept {
        return std::move(*this).template args<B>(std::forward<K>(k), std::forward<V>(v));
    }
    // A runtime name: a literal is sized exactly, a string draws the budget B, an invocable (returning
    // something convertible to std::string_view) is called only for an active zone.
    template <uint32_t B = kStringBudget, class S>
    SVKTX_AI_ auto name(S&& n) && noexcept {
        constexpr uint32_t add = std::is_invocable_v<S&> ? 3 + B : enc::name_bytes<S, B>();
        return link(chain::Name<C::kEnd + add, S>{std::forward<S>(n)});
    }
    SVKTX_AI_ auto flow_begin(uint64_t id) && noexcept { return link(chain::Flow<C::kEnd + 10>{1, id}); }
    SVKTX_AI_ auto flow_step(uint64_t id) && noexcept { return link(chain::Flow<C::kEnd + 10>{2, id}); }
    SVKTX_AI_ auto flow_end(uint64_t id) && noexcept { return link(chain::Flow<C::kEnd + 10>{3, id}); }
    SVKTX_AI_ auto severity(Severity sev) && noexcept { return link(chain::Sev<C::kEnd>{detail::severity_flags(sev)}); }

private:
    template <class I>
    SVKTX_AI_ Builder<chain::Link<C, I>> link(I&& item) noexcept {
        return Builder<chain::Link<C, I>>{chain::Link<C, I>{std::move(c), std::move(item)}};
    }
};

// ---- zones ---------------------------------------------------------------------------------------------
// A scoped zone with room for N payload bytes (Payload = false: none at all, 32 bytes like svkt::Zone). Built
// by operator->* from a chain (begun in place, the chain encoded into it if active), or by SVKTX_ZONE_VAR,
// whose calls on the named zone (lvalue) write into its fixed buffer and truncate when it is full.
template <size_t N, bool Payload = (N > 0)>
class [[nodiscard]] ZoneN : private enc::Store<N, Payload> {
public:
    explicit ZoneN(const SourceLoc& loc) noexcept { detail::zone_begin(s_, loc); }
    template <class C>
    SVKTX_AI_ ZoneN(const SourceLoc& loc, Fiber* fiber, C& c) noexcept {
        if (fiber) detail::zone_begin_fiber(s_, loc, *fiber);
        else detail::zone_begin(s_, loc);
        if constexpr (Payload) {
            if (s_.ctx) {
                // The cursor starts at a constant 0, not at this->len: zone_begin() received &s_, a part of this
                // object, so g++ assumes it may have changed len, and every offset became a run-time value
                // (fortified __memcpy_chk calls instead of plain stores).
                enc::Sink s{this->buf, 0, 0};
                c.fill(s);
                this->len = static_cast<uint16_t>(s.len);
                this->flags = s.flags;
            }
        } else {
            (void)c;
        }
    }
    ~ZoneN() {
        if (!s_.ctx) return;
        if constexpr (Payload) detail::zone_end_x(s_, this->buf, this->len, this->flags);
        else detail::zone_end(s_);  // the entry point of svkt::Zone
    }
    ZoneN(const ZoneN&) = delete;
    ZoneN& operator=(const ZoneN&) = delete;

    bool active() const noexcept { return s_.ctx != nullptr; }

    // --- on a named zone (SVKTX_ZONE_VAR): in place, truncating when the buffer is full
    template <class... KV>
    ZoneN& args(KV&&... kv) & noexcept
        requires(N > 0)
    {
        static_assert(sizeof...(KV) % 2 == 0, "svkt: args() takes key/value pairs");
        if (s_.ctx) fill_([&](enc::Sink& s) SVKTX_LAMBDA_AI_ { enc::put_pairs<false>(s, N, std::forward<KV>(kv)...); });
        return *this;
    }
    template <class K, class V>
    ZoneN& arg(K&& k, V&& v) & noexcept
        requires(N > 0)
    {
        return args(std::forward<K>(k), std::forward<V>(v));
    }
    template <class S>
    ZoneN& name(S&& n) & noexcept
        requires(N > 0)
    {
        if (s_.ctx) {
            if constexpr (std::is_invocable_v<S&>)
                fill_([&](enc::Sink& s) SVKTX_LAMBDA_AI_ { enc::name(s, N, std::string_view(n())); });
            else fill_([&](enc::Sink& s) SVKTX_LAMBDA_AI_ { enc::name(s, N, std::string_view(n)); });
        }
        return *this;
    }
    ZoneN& flow_begin(uint64_t id) & noexcept
        requires(N > 0)
    {
        return flow_ip_(1, id);
    }
    ZoneN& flow_step(uint64_t id) & noexcept
        requires(N > 0)
    {
        return flow_ip_(2, id);
    }
    ZoneN& flow_end(uint64_t id) & noexcept
        requires(N > 0)
    {
        return flow_ip_(3, id);
    }
    ZoneN& severity(Severity sev) & noexcept
        requires(Payload)
    {
        if (s_.ctx)
            this->flags = static_cast<uint16_t>((this->flags & ~detail::kPlSeverityMask) | detail::severity_flags(sev));
        return *this;
    }

private:
    template <class F>
    SVKTX_AI_ void fill_(F&& f) noexcept {
        enc::Sink s{this->buf, this->len, this->flags};
        f(s);
        this->len = static_cast<uint16_t>(s.len);
        this->flags = s.flags;
    }
    ZoneN& flow_ip_(uint8_t phase, uint64_t id) noexcept {
        if (s_.ctx) fill_([&](enc::Sink& s) SVKTX_LAMBDA_AI_ { enc::flow(s, N, phase, id); });
        return *this;
    }

    detail::ZoneState s_;
};

// Stand-in for a compiled-out zone: every call is a no-op (an invocable name is not called).
class NullZoneX {
public:
    constexpr NullZoneX() noexcept = default;
    template <class... A>
    explicit constexpr NullZoneX(const A&...) noexcept {}
    constexpr bool active() const noexcept { return false; }
    template <uint32_t = 0, class... A>
    constexpr NullZoneX args(const A&...) && noexcept {
        return {};
    }
    template <uint32_t = 0, class... A>
    constexpr NullZoneX arg(const A&...) && noexcept {
        return {};
    }
    template <uint32_t = 0, class S>
    constexpr NullZoneX name(const S&) && noexcept {
        return {};
    }
    constexpr NullZoneX flow_begin(uint64_t) && noexcept { return {}; }
    constexpr NullZoneX flow_step(uint64_t) && noexcept { return {}; }
    constexpr NullZoneX flow_end(uint64_t) && noexcept { return {}; }
    constexpr NullZoneX severity(Severity) && noexcept { return {}; }
    template <class... A>
    constexpr NullZoneX& args(const A&...) & noexcept {
        return *this;
    }
    template <class... A>
    constexpr NullZoneX& arg(const A&...) & noexcept {
        return *this;
    }
    template <class S>
    constexpr NullZoneX& name(const S&) & noexcept {
        return *this;
    }
    constexpr NullZoneX& flow_begin(uint64_t) & noexcept { return *this; }
    constexpr NullZoneX& flow_step(uint64_t) & noexcept { return *this; }
    constexpr NullZoneX& flow_end(uint64_t) & noexcept { return *this; }
    constexpr NullZoneX& severity(Severity) & noexcept { return *this; }
};

template <bool On>
using VarZone = std::conditional_t<On, ZoneN<kVarBytes>, NullZoneX>;

// Left operand of the zone macros' `->*`: the site, an explicit fiber (or none), and whether the site's level
// is compiled in.
template <bool On>
struct ZoneHead {
    const SourceLoc* loc;
    Fiber* fiber;
};
template <class C>
SVKTX_AI_FN_ auto operator->*(ZoneHead<true> h, Builder<C>&& b) noexcept {
    if constexpr (std::is_same_v<C, chain::Root>) return ZoneN<0, false>(*h.loc, h.fiber, b.c);
    else return ZoneN<C::kEnd, true>(*h.loc, h.fiber, b.c);
}
template <class C>
constexpr NullZoneX operator->*(ZoneHead<false>, Builder<C>&&) noexcept {
    return {};
}

// ---- instants ------------------------------------------------------------------------------------------
// `InstantHead ->* chain` records the instant right away (a statement: no object outlives it).
struct InstantHead {
    const SourceLoc* loc;
    uint16_t sev;  // wire severity bits of the macro's option; a chained .severity() replaces them
};
template <class C>
SVKTX_AI_FN_ void operator->*(InstantHead h, Builder<C>&& b) noexcept {
    if constexpr (std::is_same_v<C, chain::Root>) {
        detail::instant_x(*h.loc, nullptr, 0, h.sev);
    } else {
        uint8_t buf[C::kEnd > 0 ? C::kEnd : 1];  // intentionally not initialized
        enc::Sink s{buf, 0, h.sev};
        b.c.fill(s);
        detail::instant_x(*h.loc, buf, s.len, s.flags);
    }
}

struct NullInstantX {
    template <uint32_t = 0, class... A>
    constexpr NullInstantX args(const A&...) && noexcept {
        return {};
    }
    template <uint32_t = 0, class... A>
    constexpr NullInstantX arg(const A&...) && noexcept {
        return {};
    }
    template <uint32_t = 0, class S>
    constexpr NullInstantX name(const S&) && noexcept {
        return {};
    }
    constexpr NullInstantX severity(Severity) && noexcept { return {}; }
};

}  // namespace x
}  // namespace svkt

// ---------------------------------------------------------------------------------------------------------
// Macros
// ---------------------------------------------------------------------------------------------------------
#if SVKT_ENABLED

#define SVKTX_ZONE_IMPL_(var, name, o)                                                                           \
    static_assert((o).sev == ::svkt::Severity::Info, "svkt: a zone's severity is set with .severity()");         \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, (o).level, (o).color);                                                 \
    [[maybe_unused]] auto&& var = ::svkt::x::ZoneHead<SVKT_LEVEL_ON_((o).level)>{&SVKT_CAT_(var, _loc), nullptr} \
                                      ->*::svkt::x::Builder<::svkt::x::chain::Root> {}

#define SVKTX_ZONE(name, ...) SVKTX_ZONE_IMPL_(SVKT_UNIQ_(svktx_zone_), name, ::svkt::x::opts(__VA_ARGS__))
#define SVKTX_FUNCTION(...) SVKTX_ZONE_IMPL_(SVKT_UNIQ_(svktx_zone_), __FUNCTION__, ::svkt::x::opts(__VA_ARGS__))

#define SVKTX_ZONE_VAR(var, name, ...)                                                                             \
    SVKT_LOC_(SVKT_CAT_(var, _loc), name, ::svkt::x::opts(__VA_ARGS__).level, ::svkt::x::opts(__VA_ARGS__).color); \
    SVKT_NO_INIT_ [[maybe_unused]] ::svkt::x::VarZone<SVKT_LEVEL_ON_(::svkt::x::opts(__VA_ARGS__).level)> var {    \
        SVKT_CAT_(var, _loc)                                                                                       \
    }

#define SVKTX_FIBER_ZONE(fiber, name, ...)                                                         \
    SVKT_LOC_(SVKT_CAT_(SVKT_UNIQ_(svktx_fzone_), _loc), name, ::svkt::x::opts(__VA_ARGS__).level, \
              ::svkt::x::opts(__VA_ARGS__).color);                                                 \
    [[maybe_unused]] auto&& SVKT_UNIQ_(svktx_fzone_) =                                             \
        ::svkt::x::ZoneHead<SVKT_LEVEL_ON_(::svkt::x::opts(__VA_ARGS__).level)>{                   \
            &SVKT_CAT_(SVKT_UNIQ_(svktx_fzone_), _loc), &(fiber)}                                  \
            ->*::svkt::x::Builder<::svkt::x::chain::Root> {}

// One statement (safe as the body of an unbraced if, and an `else` after it binds to the user's if); the
// location lives in the init-statement, so __FUNCTION__ is the enclosing function's. The chained calls
// belong to the else branch: not evaluated when the level is stripped.
#define SVKTX_INSTANT_IMPL_(name, o)                                                    \
    if constexpr (SVKT_LOC_(svktx_iloc_, name, ::svkt::x::instant_level(o), (o).color); \
                  !SVKT_LEVEL_ON_(::svkt::x::instant_level(o))) {                       \
    } else                                                                              \
        ::svkt::x::InstantHead{&svktx_iloc_, ::svkt::detail::severity_flags((o).sev)}   \
                ->*::svkt::x::Builder<::svkt::x::chain::Root> {}
#define SVKTX_INSTANT(name, ...) SVKTX_INSTANT_IMPL_(name, ::svkt::x::opts(__VA_ARGS__))

#else  // !SVKT_ENABLED

// The chained calls bind to the never-evaluated last operand of the conditional: nothing is evaluated.
#define SVKTX_ZONE(name, ...)                         \
    [[maybe_unused]] auto&& SVKT_UNIQ_(svktx_zone_) = \
        true ? ::svkt::x::NullZoneX{} : ::svkt::x::NullZoneX(name, ::svkt::x::opts(__VA_ARGS__))
#define SVKTX_FUNCTION(...)                           \
    [[maybe_unused]] auto&& SVKT_UNIQ_(svktx_zone_) = \
        true ? ::svkt::x::NullZoneX{} : ::svkt::x::NullZoneX(::svkt::x::opts(__VA_ARGS__))
#define SVKTX_ZONE_VAR(var, name, ...) \
    [[maybe_unused]] ::svkt::x::NullZoneX var { name, ::svkt::x::opts(__VA_ARGS__) }
#define SVKTX_FIBER_ZONE(fiber, name, ...)             \
    [[maybe_unused]] auto&& SVKT_UNIQ_(svktx_fzone_) = \
        true ? ::svkt::x::NullZoneX{} : ::svkt::x::NullZoneX(fiber, name, ::svkt::x::opts(__VA_ARGS__))
#define SVKTX_INSTANT(name, ...)                                                          \
    if constexpr (true) {                                                                 \
        if constexpr (false) ::svkt::detail::unused_(name, ::svkt::x::opts(__VA_ARGS__)); \
    } else ::svkt::x::NullInstantX {                                                      \
        }

#endif  // SVKT_ENABLED
