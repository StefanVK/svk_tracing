// Short name of a function from its signature as a compiler prints it (std::source_location::function_name,
// __PRETTY_FUNCTION__, __FUNCSIG__). Shared by the client (coroutine fiber names, include/svkt/coro.hpp) and the
// viewer (fiber rows and groups), so that both cut the same text. Header-only, no allocation, no locale.
//   short_function_name(): a part of the signature (client and viewer).
//   coroutine_name(): the name the client gives a coroutine function with a known line: the short name, or
//   "fn::<lambda:LINE>" for a lambda as g++ and clang print it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace svkt {
namespace func_name_detail {

constexpr bool ident_char(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    // (UTF-8 continuation / lead bytes: part of a name)
    return (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || c == '_' || (u & 0x80);
}

constexpr bool is_operator_at(std::string_view s, size_t i) noexcept {
    return s.compare(i, 8, "operator") == 0 && (i == 0 || !ident_char(s[i - 1])) &&
           (i + 8 >= s.size() || !ident_char(s[i + 8]));
}

// clang's spelling of an unnamed namespace: a qualifier with a space and parentheses.
inline constexpr std::string_view kClangAnon = "(anonymous namespace)";

// Last token outside template brackets (the spaces in "operator ()" and "(anonymous namespace)" do not split).
constexpr size_t last_token_start(std::string_view s) noexcept {
    int angle = 0;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '<') ++angle;
        else if (c == '>' && angle > 0) --angle;
        else if (c == ' ' && angle == 0 && !(i >= 8 && s.compare(i - 8, 8, "operator") == 0) &&
                 !(i >= 10 && s.compare(i - 10, kClangAnon.size(), kClangAnon) == 0))
            start = i + 1;
    }
    return start;
}

// Without leading unnamed-namespace qualifiers (MSVC, g++, clang spelling): "{anonymous}::load" -> "load".
constexpr std::string_view strip_anonymous(std::string_view s) noexcept {
    for (bool again = true; again;) {
        again = false;
        for (const std::string_view q : {std::string_view("`anonymous-namespace'::"), std::string_view("{anonymous}::"),
                                         std::string_view("(anonymous namespace)::")}) {
            if (s.size() > q.size() && s.compare(0, q.size(), q) == 0) {
                s.remove_prefix(q.size());
                again = true;
            }
        }
    }
    return s;
}

// Index one past the bracket that closes the one at `open` (same kind nested), or npos.
constexpr size_t closing(std::string_view s, size_t open, char o, char c) noexcept {
    int depth = 0;
    for (size_t i = open; i < s.size(); ++i) {
        if (s[i] == o) ++depth;
        else if (s[i] == c && --depth == 0) return i + 1;
    }
    return std::string_view::npos;
}

// At an "operator" (is_operator_at): index one past its symbol ("operator()", "operator <", "operator->").
constexpr size_t operator_end(std::string_view s, size_t i) noexcept {
    i += 8;
    while (i < s.size() && s[i] == ' ') ++i;
    if (s.compare(i, 2, "()") == 0) i += 2;
    while (i < s.size() && std::string_view("<>=!+-*/%&|^~[],").find(s[i]) != std::string_view::npos) ++i;
    return i;
}

// The parameter list: index of the first '(' outside template brackets that directly follows a name ("f(",
// "f<T>(", "operator()(", "operator<("), or npos. A plain name such as "conn (retry)" has none.
constexpr size_t param_list_start(std::string_view s) noexcept {
    int angle = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (is_operator_at(s, i)) {
            // operator<, operator(), operator-> ...: the symbol belongs to the name.
            i = operator_end(s, i);
            if (i < s.size() && s[i] == '(' && angle == 0) return i;
            --i;
            continue;
        }
        const char c = s[i];
        if (c == '<') ++angle;
        else if (c == '>' && angle > 0) --angle;
        else if (c == '(' && angle == 0) {
            if (s.compare(i, kClangAnon.size(), kClangAnon) == 0) {
                i += kClangAnon.size() - 1;  // a qualifier, not a parameter list
                continue;
            }
            if (i > 0 && (ident_char(s[i - 1]) || s[i - 1] == '>')) return i;
            break;
        }
    }
    return std::string_view::npos;
}

// The qualified name in the text of a signature up to its parameter list: the last token before the list, or of
// the whole text if it has no list ("auto app::run(int)" and "auto app::run" -> "app::run", "auto " -> ""),
// without pointer and reference marks.
constexpr std::string_view qualified_name(std::string_view s) noexcept {
    const size_t paren = param_list_start(s);
    const std::string_view head = paren == std::string_view::npos ? s : s.substr(0, paren);
    size_t first = last_token_start(head);
    while (first < head.size() && (head[first] == '*' || head[first] == '&')) ++first;
    return head.substr(first);
}

// Where the lambda's own part begins in the signature of a lambda as g++ ("f(int)::<lambda(int)>") or clang
// ("auto f(int)::(anonymous class)::operator()(int) const") print it, or npos. Only outside every bracket: a
// lambda type among the template arguments, the parameters or in g++'s "[with F = main()::<lambda()>]" does not
// make the function a lambda. MSVC numbers its lambdas ("f::<lambda_1>::operator ()"): not a marker here.
constexpr size_t lambda_marker(std::string_view s) noexcept {
    constexpr std::string_view gcc = "<lambda(", clang = "(anonymous class)::operator()";
    int depth = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (is_operator_at(s, i)) {
            i = operator_end(s, i) - 1;
            continue;
        }
        const char c = s[i];
        if (depth == 0 && (i == 0 || s[i - 1] == ':' || s[i - 1] == ' ') &&
            (s.compare(i, gcc.size(), gcc) == 0 || s.compare(i, clang.size(), clang) == 0))
            return i;
        if (c == '<' || c == '(' || c == '[') ++depth;
        else if ((c == '>' || c == ')' || c == ']') && depth > 0) --depth;
    }
    return std::string_view::npos;
}

// Copies as much of `s` as fits into `cap` bytes (cut at a UTF-8 character boundary); returns the length.
constexpr size_t copy_fit(std::string_view s, char* out, size_t cap) noexcept {
    size_t n = s.size();
    if (n > cap) {
        n = cap;
        while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    }
    for (size_t i = 0; i < n; ++i) out[i] = s[i];
    return n;
}

}  // namespace func_name_detail

// "async::Task<bool> Net::Gateway::wait(int)" -> "Net::Gateway::wait": the qualified name without return type,
// calling convention, parameter list and leading unnamed-namespace qualifiers. A lambda as g++ or clang print it
// keeps its marker ("run()::<lambda(int)>", "run()::(anonymous class)"), so it is not named like the function
// around it. Text that is not a signature ("conn 17", "conn (retry)") is returned whole, and so is a short name
// (the function is idempotent). A signature cut off before its parameter list
// ("async::Task<bool> Media::PreviewRenderer::rende") still loses its return type.
// The result is a part of `s`.
constexpr std::string_view short_function_name(std::string_view s) noexcept {
    using namespace func_name_detail;
    const size_t paren = param_list_start(s);
    const std::string_view head = paren == std::string_view::npos ? s : s.substr(0, paren);
    const size_t start = last_token_start(head);
    size_t first = start;
    while (first < head.size() && (head[first] == '*' || head[first] == '&')) ++first;
    if (paren == std::string_view::npos) {
        // Not a signature, unless one was cut off: a return type followed by a qualified name.
        if (start == 0 || head.substr(first).find("::") == std::string_view::npos) return strip_anonymous(s);
    }
    if (first >= head.size()) return s;
    size_t end = head.size();
    if (paren != std::string_view::npos) {
        // Lambdas: g++ "f(int)::<lambda(int)>", nested "f()::<lambda()>::<lambda()>"; clang
        // "f(int)::(anonymous class)::operator()(int) const".
        // A marker that the end of the text cuts off (a fiber name is at most 47 bytes) still counts, so that
        // shortening a name twice gives the same name: the rest of the text is then part of it.
        constexpr std::string_view gcc_lambda = "::<lambda", clang_lambda = "::(anonymous class)";
        size_t at = closing(s, paren, '(', ')');
        while (at != std::string_view::npos) {
            const std::string_view rest = s.substr(at);
            if (rest.substr(0, gcc_lambda.size()) == gcc_lambda) {
                at = closing(s, at + 2, '<', '>');
                end = at != std::string_view::npos ? at : s.size();
            } else if (rest.substr(0, clang_lambda.size()) == clang_lambda) {
                end = at + clang_lambda.size();
                break;
            } else {
                if (rest.size() >= 3 &&
                    (gcc_lambda.substr(0, rest.size()) == rest || clang_lambda.substr(0, rest.size()) == rest))
                    end = s.size();
                break;
            }
        }
    }
    return strip_anonymous(s.substr(first, end - first));
}

// (compile-time checks of the spellings the three compilers print)
static_assert(short_function_name("async::Task<bool> Net::Gateway::wait(int)") == "Net::Gateway::wait");
static_assert(short_function_name("struct Task<int> __cdecl `anonymous-namespace'::load(class Pool &,int)") == "load");
static_assert(short_function_name("Task<int> {anonymous}::load(Pool&, int)") == "load");
static_assert(short_function_name("Task<int> (anonymous namespace)::load(Pool &, int)") == "load");
static_assert(short_function_name("Task<int> app::(anonymous namespace)::load(Pool &, int)") ==
              "app::(anonymous namespace)::load");
static_assert(short_function_name("auto run(int)::(anonymous class)::operator()(int) const") ==
              "run(int)::(anonymous class)");
static_assert(short_function_name("run(int)::<lambda(int)>") == "run(int)::<lambda(int)>");
static_assert(short_function_name("conn (retry)") == "conn (retry)");
// (cut off at 47 bytes by the client: the lambda keeps its marker)
static_assert(short_function_name("Net::Session::run(int)::<lambda(std::vector<int") ==
              "Net::Session::run(int)::<lambda(std::vector<int");
static_assert(short_function_name("Net::Session::run(int)::<lam") == "Net::Session::run(int)::<lam");
static_assert(short_function_name("Net::Session::run(int)::(anonymous cl") == "Net::Session::run(int)::(anonymous cl");
static_assert(short_function_name("async::Task<bool> Net::Session::run(int, std::st") == "Net::Session::run");

// Name of a coroutine function for its fiber track and lifetime zone, from the signature and line that the
// compiler reports for it: short_function_name(), except for a lambda as g++ and clang print it when the line is
// known (not 0), which is named "fn::<lambda:LINE>" after the function around it ("<lambda:LINE>" at global
// scope). Why: clang prints the same text for every lambda of a function, and both repeat the parameter list of
// the function around it (g++, for a generic lambda, with the mangled name of a coroutine frame in it), so the
// lambda's part is the first to be cut off. The line is the lambda's first (clang) or last (g++). MSVC's text
// stays: it has no parameter list and numbers the lambdas of a function ("fn::<lambda_1>::operator ()").
// Writes at most `cap` bytes to `out` (no terminator; a name that does not fit loses the end of the function
// name, not the line) and returns the length.
constexpr size_t coroutine_name(std::string_view signature, uint32_t line, char* out, size_t cap) noexcept {
    using namespace func_name_detail;
    const size_t marker = line ? lambda_marker(signature) : std::string_view::npos;
    if (marker == std::string_view::npos) return copy_fit(short_function_name(signature), out, cap);
    std::string_view scope = signature.substr(0, marker);
    if (scope.size() >= 2 && scope.substr(scope.size() - 2) == "::") scope.remove_suffix(2);
    scope = strip_anonymous(qualified_name(scope));
    char tail[24] = {};  // "::<lambda:" + 10 digits + ">"
    size_t t = 0;
    for (const char c : std::string_view(scope.empty() ? "<lambda:" : "::<lambda:")) tail[t++] = c;
    char digits[10] = {};
    size_t d = 0;
    for (uint32_t v = line; v; v /= 10) digits[d++] = static_cast<char>('0' + v % 10);
    while (d) tail[t++] = digits[--d];
    tail[t++] = '>';
    if (t > cap) return copy_fit(short_function_name(signature), out, cap);
    const size_t n = copy_fit(scope, out, cap - t);
    for (size_t i = 0; i < t; ++i) out[n + i] = tail[i];
    return n + t;
}

namespace func_name_detail {
constexpr bool names_as(std::string_view signature, uint32_t line, std::string_view expected,
                        size_t cap = 160) noexcept {
    char buf[160] = {};
    return std::string_view(buf, coroutine_name(signature, line, buf, cap)) == expected;
}
}  // namespace func_name_detail

// (signatures as g++ 13, clang 18 and MSVC 19.52 report them in get_return_object(), measured)
static_assert(func_name_detail::names_as("Task app::Store::member(int)", 56, "app::Store::member"));
static_assert(
    func_name_detail::names_as("app::outer(const std::vector<std::__cxx11::basic_string<char> >&, int)::<lambda(int)>",
                               33, "app::outer::<lambda:33>"));
static_assert(func_name_detail::names_as(
    "auto app::outer(const std::vector<std::string> &, int)::(anonymous class)::operator()(int) const", 31,
    "app::outer::<lambda:31>"));
// nested, generic, mutable: named after the outermost function (the line tells them apart)
static_assert(func_name_detail::names_as(
    "app::outer(const std::vector<std::__cxx11::basic_string<char> >&, int)::<lambda()>::<lambda()>", 38,
    "app::outer::<lambda:38>"));
static_assert(
    func_name_detail::names_as("auto app::outer(const std::vector<std::string> &, int)::(anonymous class)::"
                               "operator()()::(anonymous class)::operator()() const",
                               36, "app::outer::<lambda:36>"));
static_assert(func_name_detail::names_as(
    "app::outer(outer(const std::vector<std::__cxx11::basic_string<char> >&, int)::"
    "_ZN3app5outerERKSt6vectorINSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEESaIS6_EEi.Frame*)::"
    "<lambda(auto:16)> [with auto:16 = double]",
    41, "app::outer::<lambda:41>"));
static_assert(func_name_detail::names_as(
    "auto app::outer(const std::vector<std::string> &, int)::(anonymous class)::operator()(auto) const "
    "[auto:1 = double]",
    41, "app::outer::<lambda:41>"));
static_assert(func_name_detail::names_as("app::outer(const std::vector<int>&, int)::<lambda()> mutable", 42,
                                         "app::outer::<lambda:42>"));
// in a call operator, a function template, an unnamed namespace, at namespace and at global scope
static_assert(func_name_detail::names_as("app::Store::operator()(int)::<lambda()>", 58,
                                         "app::Store::operator()::<lambda:58>"));
static_assert(func_name_detail::names_as("auto app::Store::operator()(int)::(anonymous class)::operator()() const", 58,
                                         "app::Store::operator()::<lambda:58>"));
static_assert(func_name_detail::names_as("app::Store::tmpl<int>(int)::<lambda(int)>", 64,
                                         "app::Store::tmpl<int>::<lambda:64>"));
static_assert(func_name_detail::names_as("app::{anonymous}::hidden()::<lambda()>", 72,
                                         "app::{anonymous}::hidden::<lambda:72>"));
static_assert(
    func_name_detail::names_as("auto app::(anonymous namespace)::hidden()::(anonymous class)::operator()() const", 72,
                               "app::(anonymous namespace)::hidden::<lambda:72>"));
static_assert(func_name_detail::names_as("app::<lambda(int)>", 28, "app::<lambda:28>"));
static_assert(func_name_detail::names_as("auto app::(anonymous class)::operator()(int) const", 26, "app::<lambda:26>"));
static_assert(func_name_detail::names_as("<lambda()>", 7, "<lambda:7>"));
static_assert(func_name_detail::names_as("auto (anonymous class)::operator()() const", 7, "<lambda:7>"));
// no line (MSVC 19.3x, or a compiler that reports none), and MSVC's own numbering: the short name
static_assert(func_name_detail::names_as("app::outer(int)::<lambda(int)>", 0, "app::outer(int)::<lambda(int)>"));
static_assert(func_name_detail::names_as("struct Task __cdecl app::outer::<lambda_1>::operator ()(int) const", 33,
                                         "app::outer::<lambda_1>::operator ()"));
// a function that only takes a lambda, or is instantiated with one, is not a lambda
static_assert(func_name_detail::names_as("Task app::retry(F) [with F = main()::<lambda()>]", 12, "app::retry"));
static_assert(func_name_detail::names_as("Task app::retry<main()::<lambda()> >(main()::<lambda()>)", 12,
                                         "app::retry<main()::<lambda()> >"));
// the viewer shortens the name again: it stays as it is, also cut off at the 47 bytes of a fiber name
static_assert(short_function_name("app::outer::<lambda:33>") == "app::outer::<lambda:33>");
static_assert(short_function_name("app::Store::operator()::<lambda:58>") == "app::Store::operator()::<lambda:58>");
static_assert(short_function_name("app::Store::tmpl<int>::<lambda:64>") == "app::Store::tmpl<int>::<lambda:64>");
static_assert(short_function_name("<lambda:7>") == "<lambda:7>");
static_assert(short_function_name("Media::PreviewLibrarySource::getMetadata::<lamb") ==
              "Media::PreviewLibrarySource::getMetadata::<lamb");
// too long for the buffer: the function name is cut, the line stays
static_assert(func_name_detail::names_as("app::outer(int)::<lambda(int)>", 33, "app::o::<lambda:33>", 19));

}  // namespace svkt
