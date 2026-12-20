#include "json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace fs_app {

namespace {

inline constexpr char kHexDigits[] = "0123456789abcdef";

inline bool is_json_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

inline bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

void write_escaped_string(std::string& out, std::string_view s) {
    out.push_back('"');
    const char* data = s.data();
    size_t len = s.size();
    size_t start = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        if (i > start) out.append(data + start, i - start);
        switch (c) {
            case '"': out.append("\\\"", 2); break;
            case '\\': out.append("\\\\", 2); break;
            case '\b': out.append("\\b", 2); break;
            case '\f': out.append("\\f", 2); break;
            case '\n': out.append("\\n", 2); break;
            case '\r': out.append("\\r", 2); break;
            case '\t': out.append("\\t", 2); break;
            default: {
                char esc[6] = {'\\', 'u', '0', '0', kHexDigits[(c >> 4) & 0xF], kHexDigits[c & 0xF]};
                out.append(esc, 6);
                break;
            }
        }
        start = i + 1;
    }
    if (len > start) out.append(data + start, len - start);
    out.push_back('"');
}

void dump_impl(std::string& out, const Json& j, int indent, int depth) {
    if (j.is_null()) {
        out.append("null", 4);
    } else if (j.is_bool()) {
        if (j.as_bool()) out.append("true", 4);
        else out.append("false", 5);
    } else if (j.is_int()) {
        char buf[32];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), j.as_int());
        if (ec == std::errc{}) out.append(buf, static_cast<size_t>(ptr - buf));
        else out.push_back('0');
    } else if (j.is_double()) {
        double d = j.as_double();
        if (!std::isfinite(d)) {
            out.append("null", 4);
        } else {
            char buf[64];
#if defined(__GLIBCXX__) && __GLIBCXX__ >= 20210101
            auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d);
            if (ec == std::errc{}) {
                out.append(buf, static_cast<size_t>(ptr - buf));
                return;
            }
#endif
            int n = std::snprintf(buf, sizeof(buf), "%.15g", d);
            if (n > 0) out.append(buf, static_cast<size_t>(n));
            else out.push_back('0');
        }
    } else if (j.is_string()) {
        write_escaped_string(out, j.as_string());
    } else if (j.is_array()) {
        const auto& arr = j.as_array();
        if (arr.empty()) {
            out.append("[]", 2);
            return;
        }
        out.push_back('[');
        for (size_t i = 0; i < arr.size(); ++i) {
            if (i > 0) out.push_back(',');
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<size_t>((depth + 1) * indent), ' ');
            }
            dump_impl(out, arr[i], indent, depth + 1);
        }
        if (indent >= 0) {
            out.push_back('\n');
            out.append(static_cast<size_t>(depth * indent), ' ');
        }
        out.push_back(']');
    } else if (j.is_object()) {
        const auto& obj = j.as_object();
        if (obj.empty()) {
            out.append("{}", 2);
            return;
        }
        out.push_back('{');
        size_t i = 0;
        for (const auto& [k, v] : obj) {
            if (i++ > 0) out.push_back(',');
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<size_t>((depth + 1) * indent), ' ');
            }
            write_escaped_string(out, k);
            if (indent >= 0) out.append(": ", 2);
            else out.push_back(':');
            dump_impl(out, v, indent, depth + 1);
        }
        if (indent >= 0) {
            out.push_back('\n');
            out.append(static_cast<size_t>(depth * indent), ' ');
        }
        out.push_back('}');
    }
}

class Parser {
public:
    explicit Parser(std::string_view s) : s_(s) {}

    Json parse_root() {
        skip_ws();
        Json v = parse_value();
        skip_ws();
        if (pos_ != s_.size()) throw std::runtime_error("Trailing characters in JSON");
        return v;
    }

private:
    std::string_view s_;
    size_t pos_ = 0;

    void skip_ws() {
        const char* p = s_.data();
        size_t n = s_.size();
        while (pos_ < n && is_json_ws(p[pos_])) ++pos_;
    }

    char peek() const {
        if (pos_ >= s_.size()) throw std::runtime_error("Unexpected end of JSON");
        return s_[pos_];
    }

    char next() {
        char c = peek();
        ++pos_;
        return c;
    }

    Json parse_value() {
        skip_ws();
        switch (peek()) {
            case 'n': return parse_literal("null", Json(nullptr));
            case 't': return parse_literal("true", Json(true));
            case 'f': return parse_literal("false", Json(false));
            case '"': return Json(parse_string());
            case '[': return parse_array();
            case '{': return parse_object();
            case '-':
            case '0': case '1': case '2': case '3': case '4':
            case '5': case '6': case '7': case '8': case '9':
                return parse_number();
            default:
                throw std::runtime_error("Invalid JSON token");
        }
    }

    Json parse_literal(std::string_view lit, Json val) {
        if (s_.substr(pos_, lit.size()) != lit) throw std::runtime_error("Invalid JSON literal");
        pos_ += lit.size();
        return val;
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    uint32_t parse_hex4() {
        if (pos_ + 4 > s_.size()) throw std::runtime_error("Invalid \\u escape");
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else throw std::runtime_error("Invalid hex in \\u escape");
        }
        return v;
    }

    std::string parse_string() {
        if (next() != '"') throw std::runtime_error("Expected '\"'");
        std::string out;
        const char* data = s_.data();
        size_t n = s_.size();
        size_t run_start = pos_;
        while (pos_ < n) {
            char c = data[pos_];
            if (c == '"') {
                if (pos_ > run_start) out.append(data + run_start, pos_ - run_start);
                ++pos_;
                return out;
            }
            if (c == '\\') {
                if (pos_ > run_start) out.append(data + run_start, pos_ - run_start);
                ++pos_;
                char e = next();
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
                        uint32_t cp = parse_hex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= n &&
                            data[pos_] == '\\' && data[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t lo = parse_hex4();
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: throw std::runtime_error("Invalid escape");
                }
                run_start = pos_;
            } else {
                ++pos_;
            }
        }
        throw std::runtime_error("Unexpected end of JSON string");
    }

    Json parse_number() {
        size_t start = pos_;
        size_t n = s_.size();
        const char* data = s_.data();
        if (data[pos_] == '-') ++pos_;
        bool is_float = false;
        while (pos_ < n && is_ascii_digit(data[pos_])) ++pos_;
        if (pos_ < n && data[pos_] == '.') {
            is_float = true;
            ++pos_;
            while (pos_ < n && is_ascii_digit(data[pos_])) ++pos_;
        }
        if (pos_ < n && (data[pos_] == 'e' || data[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < n && (data[pos_] == '+' || data[pos_] == '-')) ++pos_;
            while (pos_ < n && is_ascii_digit(data[pos_])) ++pos_;
        }
        size_t len = pos_ - start;
        const char* begin = data + start;
        const char* end = begin + len;
        if (!is_float) {
            int64_t val = 0;
            auto [ptr, ec] = std::from_chars(begin, end, val);
            if (ec == std::errc{} && ptr == end) return Json(val);
        }
#if defined(__GLIBCXX__) && __GLIBCXX__ >= 20210101
        double dval = 0.0;
        auto [dptr, dec] = std::from_chars(begin, end, dval);
        if (dec == std::errc{} && dptr == end) return Json(dval);
#endif
        if (len < 63) {
            char tmp[64];
            std::memcpy(tmp, begin, len);
            tmp[len] = '\0';
            char* ep = nullptr;
            return Json(std::strtod(tmp, &ep));
        }
        std::string tmp(begin, len);
        return Json(std::strtod(tmp.c_str(), nullptr));
    }

    Json parse_array() {
        next();  // '['
        JsonArray arr;
        skip_ws();
        if (peek() == ']') {
            next();
            return Json(std::move(arr));
        }
        while (true) {
            arr.push_back(parse_value());
            skip_ws();
            char c = next();
            if (c == ']') break;
            if (c != ',') throw std::runtime_error("Expected ',' or ']' in array");
        }
        return Json(std::move(arr));
    }

    Json parse_object() {
        next();  // '{'
        JsonObject obj;
        skip_ws();
        if (peek() == '}') {
            next();
            return Json(std::move(obj));
        }
        while (true) {
            skip_ws();
            std::string key = parse_string();
            skip_ws();
            if (next() != ':') throw std::runtime_error("Expected ':' in object");
            obj.insert_or_assign(std::move(key), parse_value());
            skip_ws();
            char c = next();
            if (c == '}') break;
            if (c != ',') throw std::runtime_error("Expected ',' or '}' in object");
        }
        return Json(std::move(obj));
    }
};

}  // namespace

std::string Json::dump(int indent) const {
    std::string out;
    out.reserve(is_object() || is_array() ? 256 : 32);
    dump_impl(out, *this, indent, 0);
    return out;
}

Json Json::parse(std::string_view input) {
    Parser p(input);
    return p.parse_root();
}

}  // namespace fs_app
