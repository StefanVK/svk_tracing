// Short name of a function from its signature as a compiler prints it (std::source_location::function_name,
// __PRETTY_FUNCTION__, __FUNCSIG__). Shared by the client (coroutine fiber names, include/svkt/coro.hpp) and the
// viewer (fiber rows and groups), so that both cut the same text. Header-only, no allocation, no locale.
#pragma once

#include <cstddef>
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
    // The parameter list: the first '(' outside template brackets that directly follows a name ("f(", "f<T>(",
    // "operator()(", "operator<("). A plain name such as "conn (retry)" has none.
    int angle = 0;
    size_t paren = std::string_view::npos;
    for (size_t i = 0; i < s.size(); ++i) {
        if (is_operator_at(s, i)) {
            // operator<, operator(), operator-> ...: the symbol belongs to the name.
            i += 8;
            while (i < s.size() && s[i] == ' ') ++i;
            if (s.compare(i, 2, "()") == 0) i += 2;
            while (i < s.size() && std::string_view("<>=!+-*/%&|^~[],").find(s[i]) != std::string_view::npos) ++i;
            if (i < s.size() && s[i] == '(' && angle == 0) {
                paren = i;
                break;
            }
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
            if (i > 0 && (ident_char(s[i - 1]) || s[i - 1] == '>')) paren = i;
            break;
        }
    }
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

}  // namespace svkt
