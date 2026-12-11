// json_lite.hpp — minimal dependency-free JSON for JSON-RPC 2.0 framing.
// Not a general-purpose library: covers objects, arrays, strings (incl. \uXXXX
// and surrogate pairs), numbers, true/false/null, and emits RFC 8259 output.

#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace json {

struct Value;

using Array  = std::vector<Value>;
using Object = std::vector<std::pair<std::string, Value>>;

struct Value {
    enum class Type { Null, Bool, Num, Str, Arr, Obj };

    Type        type = Type::Null;
    bool        b    = false;
    double      num  = 0.0;
    std::string str;
    Array       arr;
    Object      obj;

    Value() = default;
    Value(bool v) : type(Type::Bool), b(v) {}
    Value(double v) : type(Type::Num), num(v) {}
    Value(int v) : type(Type::Num), num(static_cast<double>(v)) {}
    Value(std::size_t v) : type(Type::Num), num(static_cast<double>(v)) {}
    Value(const char* v) : type(Type::Str), str(v) {}
    Value(std::string v) : type(Type::Str), str(std::move(v)) {}

    static Value array() { Value v; v.type = Type::Arr; return v; }
    static Value object() { Value v; v.type = Type::Obj; return v; }

    bool is_null() const { return type == Type::Null; }

    Value& set(const std::string& k, Value v) {
        type = Type::Obj;
        obj.emplace_back(k, std::move(v));
        return *this;
    }

    Value& push(Value v) {
        type = Type::Arr;
        arr.push_back(std::move(v));
        return *this;
    }

    const Value* find(const std::string& k) const {
        if (type != Type::Obj) return nullptr;
        for (const auto& kv : obj)
            if (kv.first == k) return &kv.second;
        return nullptr;
    }

    std::string str_or(const std::string& fallback) const {
        return type == Type::Str ? str : fallback;
    }
};

// ── parser ───────────────────────────────────────────────────────────────────

class Parser {
public:
    explicit Parser(const std::string& s) : s_(s) {}

    bool parse(Value& out) {
        skip_ws();
        if (!parse_value(out)) return false;
        skip_ws();
        return i_ == s_.size();
    }

    const std::string& error() const { return err_; }

private:
    bool fail(const char* msg) {
        if (err_.empty()) err_ = msg;
        return false;
    }

    void skip_ws() {
        while (i_ < s_.size()) {
            char c = s_[i_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++i_;
            else break;
        }
    }

    bool parse_value(Value& out) {
        if (i_ >= s_.size()) return fail("unexpected end");
        switch (s_[i_]) {
            case '{': return parse_object(out);
            case '[': return parse_array(out);
            case '"': {
                std::string v;
                if (!parse_string(v)) return false;
                out.type = Value::Type::Str;
                out.str = std::move(v);
                return true;
            }
            case 't':
                if (s_.compare(i_, 4, "true") == 0) { i_ += 4; out = Value(true); return true; }
                return fail("bad literal");
            case 'f':
                if (s_.compare(i_, 5, "false") == 0) { i_ += 5; out = Value(false); return true; }
                return fail("bad literal");
            case 'n':
                if (s_.compare(i_, 4, "null") == 0) { i_ += 4; out = Value(); return true; }
                return fail("bad literal");
            default: return parse_number(out);
        }
    }

    bool parse_number(Value& out) {
        std::size_t start = i_;
        if (i_ < s_.size() && (s_[i_] == '-' || s_[i_] == '+')) ++i_;
        bool digits = false;
        while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') { ++i_; digits = true; }
        if (i_ < s_.size() && s_[i_] == '.') {
            ++i_;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') { ++i_; digits = true; }
        }
        if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
            ++i_;
            if (i_ < s_.size() && (s_[i_] == '-' || s_[i_] == '+')) ++i_;
            while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
        }
        if (!digits) return fail("bad number");
        out.type = Value::Type::Num;
        out.num = std::strtod(s_.substr(start, i_ - start).c_str(), nullptr);
        return true;
    }

    bool parse_string(std::string& out) {
        if (s_[i_] != '"') return fail("expected string");
        ++i_;
        while (i_ < s_.size()) {
            char c = s_[i_++];
            if (c == '"') return true;
            if (c != '\\') {
                const unsigned char uc = static_cast<unsigned char>(c);
                // RFC 8259: control characters must be escaped, never raw.
                if (uc < 0x20) return fail("control character in string");
                if (uc >= 0x80) {
                    // Raw bytes must form one strict RFC 3629 sequence.
                    // Copying them verbatim would let invalid UTF-8 (overlongs,
                    // CESU-8 surrogates, truncations) through this parser
                    // while strict parsers reject it — a parser differential.
                    std::size_t len = 0;
                    std::uint32_t cp = 0;
                    if ((uc & 0xE0) == 0xC0)      { len = 2; cp = uc & 0x1F; }
                    else if ((uc & 0xF0) == 0xE0) { len = 3; cp = uc & 0x0F; }
                    else if ((uc & 0xF8) == 0xF0) { len = 4; cp = uc & 0x07; }
                    else return fail("invalid UTF-8 in string");
                    if (i_ + len - 1 > s_.size()) return fail("truncated UTF-8 in string");
                    for (std::size_t k = 1; k < len; ++k) {
                        const unsigned char cc = static_cast<unsigned char>(s_[i_ + k - 1]);
                        if ((cc & 0xC0) != 0x80) return fail("invalid UTF-8 in string");
                        cp = (cp << 6) | (cc & 0x3F);
                    }
                    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
                        (len == 4 && cp < 0x10000))
                        return fail("overlong UTF-8 in string");
                    if (cp >= 0xD800 && cp <= 0xDFFF) return fail("surrogate in UTF-8 string");
                    if (cp > 0x10FFFF) return fail("code point past U+10FFFF in string");
                    out.push_back(c);
                    for (std::size_t k = 1; k < len; ++k) out.push_back(s_[i_++]);
                    continue;
                }
                out.push_back(c);
                continue;
            }
            if (i_ >= s_.size()) return fail("bad escape");
            char e = s_[i_++];
            switch (e) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!read_hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        // High surrogate: only valid as a pair. Appending it
                        // raw would emit CESU-8 (invalid UTF-8) from append_utf8.
                        if (!(i_ + 1 < s_.size() && s_[i_] == '\\' && s_[i_ + 1] == 'u'))
                            return fail("unpaired high surrogate");
                        i_ += 2;
                        std::uint32_t lo = 0;
                        if (!read_hex4(lo)) return false;
                        if (!(lo >= 0xDC00 && lo <= 0xDFFF))
                            return fail("unpaired high surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return fail("unpaired low surrogate");
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: return fail("bad escape char");
            }
        }
        return fail("unterminated string");
    }

    bool read_hex4(std::uint32_t& cp) {
        if (i_ + 4 > s_.size()) return fail("short \\u");
        cp = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s_[i_++];
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return fail("bad hex digit");
        }
        return true;
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_array(Value& out) {
        ++i_;  // [
        out = Value::array();
        skip_ws();
        if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
        while (true) {
            skip_ws();
            Value v;
            if (!parse_value(v)) return false;
            out.arr.push_back(std::move(v));
            skip_ws();
            if (i_ >= s_.size()) return fail("unterminated array");
            if (s_[i_] == ',') { ++i_; continue; }
            if (s_[i_] == ']') { ++i_; return true; }
            return fail("expected , or ]");
        }
    }

    bool parse_object(Value& out) {
        ++i_;  // {
        out = Value::object();
        skip_ws();
        if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
        while (true) {
            skip_ws();
            if (i_ >= s_.size() || s_[i_] != '"') return fail("expected key");
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (i_ >= s_.size() || s_[i_] != ':') return fail("expected :");
            ++i_;
            skip_ws();
            Value v;
            if (!parse_value(v)) return false;
            out.obj.emplace_back(std::move(key), std::move(v));
            skip_ws();
            if (i_ >= s_.size()) return fail("unterminated object");
            if (s_[i_] == ',') { ++i_; continue; }
            if (s_[i_] == '}') { ++i_; return true; }
            return fail("expected , or }");
        }
    }

    const std::string& s_;
    std::size_t i_ = 0;
    std::string err_;
};

inline bool parse(const std::string& text, Value& out, std::string* err = nullptr) {
    Parser p(text);
    if (p.parse(out)) return true;
    if (err) *err = p.error();
    return false;
}

// ── serializer ───────────────────────────────────────────────────────────────

inline void escape_into(std::string& out, const std::string& s) {
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
}

inline void dump_into(std::string& out, const Value& v) {
    switch (v.type) {
        case Value::Type::Null: out += "null"; break;
        case Value::Type::Bool: out += v.b ? "true" : "false"; break;
        case Value::Type::Num: {
            double d = v.num;
            if (std::isfinite(d) && d == static_cast<double>(static_cast<long long>(d)) &&
                std::abs(d) < 1e15) {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(d));
                out += buf;
            } else {
                char buf[40];
                std::snprintf(buf, sizeof buf, "%.9g", d);
                out += buf;
            }
            break;
        }
        case Value::Type::Str:
            out.push_back('"');
            escape_into(out, v.str);
            out.push_back('"');
            break;
        case Value::Type::Arr: {
            out.push_back('[');
            bool first = true;
            for (const auto& e : v.arr) {
                if (!first) out.push_back(',');
                first = false;
                dump_into(out, e);
            }
            out.push_back(']');
            break;
        }
        case Value::Type::Obj: {
            out.push_back('{');
            bool first = true;
            for (const auto& kv : v.obj) {
                if (!first) out.push_back(',');
                first = false;
                out.push_back('"');
                escape_into(out, kv.first);
                out += "\":";
                dump_into(out, kv.second);
            }
            out.push_back('}');
            break;
        }
    }
}

inline std::string dump(const Value& v) {
    std::string out;
    out.reserve(512);
    dump_into(out, v);
    return out;
}

} // namespace json
