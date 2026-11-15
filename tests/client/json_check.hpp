// Tiny strict JSON parser (RFC 8259) for validating the Chrome Trace Event export in tests.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace svkt_test::json {

struct Value {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double num = 0;
    std::string str;  // also the raw number text
    std::vector<Value> arr;
    // Object members as parallel vectors: std::pair<std::string, Value> would need Value complete here
    // (vector<Value> of the incomplete type itself is allowed since C++17).
    std::vector<std::string> keys;
    std::vector<Value> vals;

    const Value* get(std::string_view key) const {
        for (size_t i = 0; i < keys.size(); ++i)
            if (keys[i] == key) return &vals[i];
        return nullptr;
    }
    std::string s(std::string_view key) const {
        const Value* v = get(key);
        return v && v->type == String ? v->str : std::string();
    }
};

class Parser {
public:
    explicit Parser(std::string_view text) : t_(text) {}
    bool parse(Value& out, std::string& err) {
        ws();
        if (!value(out, 0)) {
            err = err_ + " at offset " + std::to_string(p_);
            return false;
        }
        ws();
        if (p_ != t_.size()) {
            err = "trailing characters at offset " + std::to_string(p_);
            return false;
        }
        return true;
    }

private:
    bool fail(const char* m) {
        if (err_.empty()) err_ = m;
        return false;
    }
    void ws() {
        while (p_ < t_.size() && (t_[p_] == ' ' || t_[p_] == '\n' || t_[p_] == '\r' || t_[p_] == '\t')) ++p_;
    }
    bool lit(const char* s) {
        size_t n = std::char_traits<char>::length(s);
        if (t_.substr(p_, n) != s) return fail("bad literal");
        p_ += n;
        return true;
    }
    bool value(Value& v, int depth) {
        if (depth > 200) return fail("too deep");
        if (p_ >= t_.size()) return fail("unexpected end");
        char c = t_[p_];
        if (c == '{') return object(v, depth);
        if (c == '[') return array(v, depth);
        if (c == '"') {
            v.type = Value::String;
            return string(v.str);
        }
        if (c == 't') {
            v.type = Value::Bool;
            v.b = true;
            return lit("true");
        }
        if (c == 'f') {
            v.type = Value::Bool;
            return lit("false");
        }
        if (c == 'n') {
            v.type = Value::Null;
            return lit("null");
        }
        return number(v);
    }
    bool object(Value& v, int depth) {
        v.type = Value::Object;
        ++p_;
        ws();
        if (p_ < t_.size() && t_[p_] == '}') {
            ++p_;
            return true;
        }
        for (;;) {
            ws();
            if (p_ >= t_.size() || t_[p_] != '"') return fail("expected key");
            std::string k;
            if (!string(k)) return false;
            ws();
            if (p_ >= t_.size() || t_[p_] != ':') return fail("expected ':'");
            ++p_;
            ws();
            Value child;
            if (!value(child, depth + 1)) return false;
            v.keys.push_back(std::move(k));
            v.vals.push_back(std::move(child));
            ws();
            if (p_ >= t_.size()) return fail("unterminated object");
            if (t_[p_] == ',') {
                ++p_;
                continue;
            }
            if (t_[p_] == '}') {
                ++p_;
                return true;
            }
            return fail("expected ',' or '}'");
        }
    }
    bool array(Value& v, int depth) {
        v.type = Value::Array;
        ++p_;
        ws();
        if (p_ < t_.size() && t_[p_] == ']') {
            ++p_;
            return true;
        }
        for (;;) {
            ws();
            Value child;
            if (!value(child, depth + 1)) return false;
            v.arr.push_back(std::move(child));
            ws();
            if (p_ >= t_.size()) return fail("unterminated array");
            if (t_[p_] == ',') {
                ++p_;
                continue;
            }
            if (t_[p_] == ']') {
                ++p_;
                return true;
            }
            return fail("expected ',' or ']'");
        }
    }
    static int hexv(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }
    void put_utf8(std::string& s, uint32_t cp) {
        if (cp < 0x80) s.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            s.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            s.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            s.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            s.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    bool string(std::string& out) {
        ++p_;  // opening quote
        while (p_ < t_.size()) {
            unsigned char c = static_cast<unsigned char>(t_[p_]);
            if (c == '"') {
                ++p_;
                return true;
            }
            if (c < 0x20) return fail("control character in string");
            if (c == '\\') {
                if (p_ + 1 >= t_.size()) return fail("bad escape");
                char e = t_[p_ + 1];
                p_ += 2;
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (p_ + 4 > t_.size()) return fail("bad \\u");
                        uint32_t cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            int h = hexv(t_[p_ + i]);
                            if (h < 0) return fail("bad \\u hex");
                            cp = cp * 16 + static_cast<uint32_t>(h);
                        }
                        p_ += 4;
                        put_utf8(out, cp);
                        break;
                    }
                    default: return fail("bad escape");
                }
                continue;
            }
            // validate UTF-8
            size_t len = c < 0x80                   ? 1
                         : (c >= 0xC2 && c <= 0xDF) ? 2
                         : (c >= 0xE0 && c <= 0xEF) ? 3
                         : (c >= 0xF0 && c <= 0xF4) ? 4
                                                    : 0;
            if (len == 0 || p_ + len > t_.size()) return fail("invalid UTF-8");
            for (size_t k = 1; k < len; ++k)
                if ((static_cast<unsigned char>(t_[p_ + k]) & 0xC0) != 0x80) return fail("invalid UTF-8");
            out.append(t_.data() + p_, len);
            p_ += len;
        }
        return fail("unterminated string");
    }
    bool number(Value& v) {
        size_t s = p_;
        if (p_ < t_.size() && t_[p_] == '-') ++p_;
        if (p_ >= t_.size()) return fail("bad number");
        if (t_[p_] == '0') ++p_;
        else if (t_[p_] >= '1' && t_[p_] <= '9') {
            while (p_ < t_.size() && t_[p_] >= '0' && t_[p_] <= '9') ++p_;
        } else return fail("bad number");
        if (p_ < t_.size() && t_[p_] == '.') {
            ++p_;
            if (p_ >= t_.size() || t_[p_] < '0' || t_[p_] > '9') return fail("bad fraction");
            while (p_ < t_.size() && t_[p_] >= '0' && t_[p_] <= '9') ++p_;
        }
        if (p_ < t_.size() && (t_[p_] == 'e' || t_[p_] == 'E')) {
            ++p_;
            if (p_ < t_.size() && (t_[p_] == '+' || t_[p_] == '-')) ++p_;
            if (p_ >= t_.size() || t_[p_] < '0' || t_[p_] > '9') return fail("bad exponent");
            while (p_ < t_.size() && t_[p_] >= '0' && t_[p_] <= '9') ++p_;
        }
        v.type = Value::Number;
        v.str.assign(t_.data() + s, p_ - s);
        v.num = std::strtod(v.str.c_str(), nullptr);
        return true;
    }

    std::string_view t_;
    size_t p_ = 0;
    std::string err_;
};

inline bool parse(std::string_view text, Value& out, std::string& err) { return Parser(text).parse(out, err); }

}  // namespace svkt_test::json
