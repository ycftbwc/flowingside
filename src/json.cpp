#include "json.hpp"

#include <cctype>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace fs_app {

namespace {

void write_escaped_string(std::ostringstream& oss, std::string_view s) {
    oss << '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': oss << "\\\""; break;
            case '\\': oss << "\\\\"; break;
            case '\b': oss << "\\b"; break;
            case '\f': oss << "\\f"; break;
            case '\n': oss << "\\n"; break;
            case '\r': oss << "\\r"; break;
            case '\t': oss << "\\t"; break;
            default:
                if (c < 0x20) {
                    oss << "\\u00" << std::hex << std::setw(2) << std::setfill('0') << int(c) << std::dec;
                } else {
                    oss << static_cast<char>(c);
                }
        }
    }
    oss << '"';
}

void dump_impl(std::ostringstream& oss, const Json& j, int indent, int depth) {
    if (j.is_null()) {
        oss << "null";
    } else if (j.is_bool()) {
        oss << (j.as_bool() ? "true" : "false");
    } else if (j.is_int()) {
        oss << j.as_int();
    } else if (j.is_double()) {
        double d = j.as_double();
        if (!std::isfinite(d)) oss << "null";
        else oss << std::setprecision(15) << d;
    } else if (j.is_string()) {
        write_escaped_string(oss, j.as_string());
    } else if (j.is_array()) {
        const auto& arr = j.as_array();
        if (arr.empty()) {
            oss << "[]";
            return;
        }
        oss << '[';
        for (size_t i = 0; i < arr.size(); ++i) {
            if (i > 0) oss << ',';
            if (indent >= 0) oss << '\n' << std::string((depth + 1) * indent, ' ');
            dump_impl(oss, arr[i], indent, depth + 1);
        }
        if (indent >= 0) oss << '\n' << std::string(depth * indent, ' ');
        oss << ']';
    } else if (j.is_object()) {
        const auto& obj = j.as_object();
        if (obj.empty()) {
            oss << "{}";
            return;
        }
        oss << '{';
        size_t i = 0;
        for (const auto& [k, v] : obj) {
            if (i++ > 0) oss << ',';
            if (indent >= 0) oss << '\n' << std::string((depth + 1) * indent, ' ');
            write_escaped_string(oss, k);
            oss << (indent >= 0 ? ": " : ":");
            dump_impl(oss, v, indent, depth + 1);
        }
        if (indent >= 0) oss << '\n' << std::string(depth * indent, ' ');
        oss << '}';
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
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_;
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
        char c = peek();
        if (c == 'n') return parse_literal("null", Json(nullptr));
        if (c == 't') return parse_literal("true", Json(true));
        if (c == 'f') return parse_literal("false", Json(false));
        if (c == '"') return Json(parse_string());
        if (c == '[') return parse_array();
        if (c == '{') return parse_object();
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_number();
        throw std::runtime_error("Invalid JSON token");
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
            if (c >= '0' && c <= '9') v |= (c - '0');
            else if (c >= 'a' && c <= 'f') v |= (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (c - 'A' + 10);
            else throw std::runtime_error("Invalid hex in \\u escape");
        }
        return v;
    }

    std::string parse_string() {
        if (next() != '"') throw std::runtime_error("Expected '\"'");
        std::string out;
        while (true) {
            char c = next();
            if (c == '"') break;
            if (c == '\\') {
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
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= s_.size() &&
                            s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t lo = parse_hex4();
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: throw std::runtime_error("Invalid escape");
                }
            } else {
                out.push_back(c);
            }
        }
        return out;
    }

    Json parse_number() {
        size_t start = pos_;
        if (s_[pos_] == '-') ++pos_;
        bool is_float = false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            is_float = true;
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        std::string num_str(s_.substr(start, pos_ - start));
        if (is_float) {
            return Json(std::stod(num_str));
        }
        try {
            return Json(static_cast<int64_t>(std::stoll(num_str)));
        } catch (...) {
            return Json(std::stod(num_str));
        }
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
            obj[std::move(key)] = parse_value();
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
    std::ostringstream oss;
    dump_impl(oss, *this, indent, 0);
    return oss.str();
}

Json Json::parse(std::string_view input) {
    Parser p(input);
    return p.parse_root();
}

}  // namespace fs_app
