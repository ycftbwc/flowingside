#include "json.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#define FS_JSON_SSE2 1
#elif defined(__aarch64__)
#include <arm_neon.h>
#define FS_JSON_NEON 1
#endif

namespace fs_app {

namespace {

inline constexpr char kHexDigits[] = "0123456789abcdef";

inline constexpr char kDigits100[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

alignas(64) inline constexpr uint8_t kWsTable[256] = {
    0,0,0,0,0,0,0,0,0,1,1,0,0,1,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};

alignas(64) inline constexpr uint8_t kEscTable[256] = {
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
    0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};

inline bool is_ascii_digit(unsigned char c) {
    return static_cast<unsigned>(c - '0') <= 9u;
}

inline size_t find_json_escape(const char* p, size_t len) {
    size_t i = 0;
#ifdef FS_JSON_SSE2
    const __m128i v_quote = _mm_set1_epi8('"');
    const __m128i v_bs = _mm_set1_epi8('\\');
    const __m128i v_ctrl = _mm_set1_epi8(0x1F);
    for (; i + 16 <= len; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        __m128i eq_q = _mm_cmpeq_epi8(v, v_quote);
        __m128i eq_b = _mm_cmpeq_epi8(v, v_bs);
        __m128i lt_20 = _mm_cmpeq_epi8(_mm_max_epu8(v, v_ctrl), v_ctrl);
        __m128i m = _mm_or_si128(_mm_or_si128(eq_q, eq_b), lt_20);
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(m));
        if (mask != 0) {
            return i + static_cast<size_t>(std::countr_zero(mask));
        }
    }
#elif defined(FS_JSON_NEON)
    const uint8x16_t v_quote = vdupq_n_u8('"');
    const uint8x16_t v_bs = vdupq_n_u8('\\');
    const uint8x16_t v_20 = vdupq_n_u8(0x20);
    for (; i + 16 <= len; i += 16) {
        uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(p + i));
        uint8x16_t eq_q = vceqq_u8(v, v_quote);
        uint8x16_t eq_b = vceqq_u8(v, v_bs);
        uint8x16_t lt_20 = vcltq_u8(v, v_20);
        uint8x16_t m = vorrq_u8(vorrq_u8(eq_q, eq_b), lt_20);
        if (vmaxvq_u8(m) != 0) {
            for (size_t k = 0; k < 16; ++k) {
                unsigned char c = static_cast<unsigned char>(p[i + k]);
                if (c < 0x20 || c == '"' || c == '\\') return i + k;
            }
        }
    }
#endif
    for (; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(p[i]);
        if (c < 0x20 || c == '"' || c == '\\') return i;
    }
    return len;
}

__attribute__((always_inline)) inline size_t find_json_str_special(const char* p, size_t len) {
    size_t i = 0;
#ifdef FS_JSON_SSE2
    const __m128i v_quote = _mm_set1_epi8('"');
    const __m128i v_bs = _mm_set1_epi8('\\');
    for (; i + 16 <= len; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        __m128i m = _mm_or_si128(_mm_cmpeq_epi8(v, v_quote), _mm_cmpeq_epi8(v, v_bs));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(m));
        if (mask != 0) {
            return i + static_cast<size_t>(std::countr_zero(mask));
        }
    }
#elif defined(FS_JSON_NEON)
    const uint8x16_t v_quote = vdupq_n_u8('"');
    const uint8x16_t v_bs = vdupq_n_u8('\\');
    for (; i + 16 <= len; i += 16) {
        uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(p + i));
        uint8x16_t m = vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bs));
        if (vmaxvq_u8(m) != 0) {
            for (size_t k = 0; k < 16; ++k) {
                char c = p[i + k];
                if (c == '"' || c == '\\') return i + k;
            }
        }
    }
#endif
    for (; i < len; ++i) {
        char c = p[i];
        if (c == '"' || c == '\\') return i;
    }
    return len;
}

inline constexpr double kPow10[16] = {
    1.0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7,
    1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15
};

struct JsonWriteBuf {
    std::string buf;
    char* cur = nullptr;
    char* end = nullptr;

    explicit JsonWriteBuf(size_t est) {
        size_t cap = std::max<size_t>(est, 128);
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        buf.resize_and_overwrite(cap, [](char*, size_t n) noexcept { return n; });
#else
        buf.resize(cap);
#endif
        cur = buf.data();
        end = cur + cap;
    }

    __attribute__((noinline)) void grow(size_t need) {
        size_t used = static_cast<size_t>(cur - buf.data());
        size_t new_cap = std::max(buf.size() * 2, used + need + 64);
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
        std::string next;
        next.resize_and_overwrite(new_cap, [&](char* dst, size_t n) noexcept {
            if (used > 0) std::memcpy(dst, buf.data(), used);
            return n;
        });
        buf = std::move(next);
#else
        buf.resize(new_cap);
#endif
        cur = buf.data() + used;
        end = buf.data() + new_cap;
    }

    void ensure(size_t need) {
        if (__builtin_expect(static_cast<size_t>(end - cur) < need, 0)) grow(need);
    }

    void put_char(char c) {
        ensure(1);
        *cur++ = c;
    }

    void put_raw(const char* s, size_t n) {
        ensure(n);
        if (n > 0) {
            std::memcpy(cur, s, n);
            cur += n;
        }
    }

    void put_fill(size_t n, char c) {
        ensure(n);
        if (n > 0) {
            std::memset(cur, static_cast<unsigned char>(c), n);
            cur += n;
        }
    }

    std::string finish() {
        buf.resize(static_cast<size_t>(cur - buf.data()));
        return std::move(buf);
    }
};

inline void append_i64_fast(JsonWriteBuf& out, int64_t val) {
    out.ensure(24);
    char buf[24];
    char* bend = buf + sizeof(buf);
    char* p = bend;
    bool neg = val < 0;
    uint64_t u = neg ? (uint64_t(0) - static_cast<uint64_t>(val)) : static_cast<uint64_t>(val);
    while (u >= 100) {
        unsigned idx = static_cast<unsigned>((u % 100) * 2);
        u /= 100;
        p -= 2;
        p[0] = kDigits100[idx];
        p[1] = kDigits100[idx + 1];
    }
    if (u >= 10) {
        unsigned idx = static_cast<unsigned>(u * 2);
        p -= 2;
        p[0] = kDigits100[idx];
        p[1] = kDigits100[idx + 1];
    } else {
        *--p = static_cast<char>('0' + u);
    }
    if (neg) *--p = '-';
    size_t n = static_cast<size_t>(bend - p);
    std::memcpy(out.cur, p, n);
    out.cur += n;
}

inline void write_double_fast(JsonWriteBuf& out, double d) {
    if (!std::isfinite(d)) {
        out.put_raw("null", 4);
        return;
    }
    out.ensure(64);
#if defined(__GLIBCXX__) && __GLIBCXX__ >= 20210101
    auto [ptr, ec] = std::to_chars(out.cur, out.end, d);
    if (ec == std::errc{}) {
        out.cur = ptr;
        return;
    }
#endif
    int n = std::snprintf(out.cur, static_cast<size_t>(out.end - out.cur), "%.15g", d);
    if (n > 0) out.cur += static_cast<size_t>(n);
    else *out.cur++ = '0';
}

__attribute__((noinline)) void write_escaped_slow(JsonWriteBuf& out, const char* data, size_t len, size_t first_esc) {
    size_t pos = first_esc;
    while (pos < len) {
        unsigned char c = static_cast<unsigned char>(data[pos++]);
        out.ensure(6);
        switch (c) {
            case '"': out.cur[0] = '\\'; out.cur[1] = '"'; out.cur += 2; break;
            case '\\': out.cur[0] = '\\'; out.cur[1] = '\\'; out.cur += 2; break;
            case '\b': out.cur[0] = '\\'; out.cur[1] = 'b'; out.cur += 2; break;
            case '\f': out.cur[0] = '\\'; out.cur[1] = 'f'; out.cur += 2; break;
            case '\n': out.cur[0] = '\\'; out.cur[1] = 'n'; out.cur += 2; break;
            case '\r': out.cur[0] = '\\'; out.cur[1] = 'r'; out.cur += 2; break;
            case '\t': out.cur[0] = '\\'; out.cur[1] = 't'; out.cur += 2; break;
            default:
                out.cur[0] = '\\'; out.cur[1] = 'u'; out.cur[2] = '0'; out.cur[3] = '0';
                out.cur[4] = kHexDigits[(c >> 4) & 0xF];
                out.cur[5] = kHexDigits[c & 0xF];
                out.cur += 6;
                break;
        }
        size_t next_hit = find_json_escape(data + pos, len - pos);
        if (next_hit > 0) {
            out.put_raw(data + pos, next_hit);
            pos += next_hit;
        }
    }
    out.put_char('"');
}

template <bool AppendColon = false>
__attribute__((always_inline)) inline void write_escaped_string(JsonWriteBuf& out, std::string_view s) {
    const char* data = s.data();
    const size_t len = s.size();
    out.ensure(len + (AppendColon ? 3 : 2));
    char* dst = out.cur;
    *dst++ = '"';
    size_t i = 0;
    if (len >= 16) {
#ifdef FS_JSON_SSE2
        const __m128i v_quote = _mm_set1_epi8('"');
        const __m128i v_bs = _mm_set1_epi8('\\');
        const __m128i v_ctrl = _mm_set1_epi8(0x1F);
        for (; i + 16 <= len; i += 16) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
            __m128i eq_q = _mm_cmpeq_epi8(v, v_quote);
            __m128i eq_b = _mm_cmpeq_epi8(v, v_bs);
            __m128i lt_20 = _mm_cmpeq_epi8(_mm_max_epu8(v, v_ctrl), v_ctrl);
            __m128i m = _mm_or_si128(_mm_or_si128(eq_q, eq_b), lt_20);
            unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(m));
            if (__builtin_expect(mask != 0, 0)) {
                size_t hit = static_cast<size_t>(std::countr_zero(mask));
                if (hit > 0) std::memcpy(dst + i, data + i, hit);
                out.cur = dst + i + hit;
                write_escaped_slow(out, data, len, i + hit);
                if constexpr (AppendColon) out.put_char(':');
                return;
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), v);
        }
#elif defined(FS_JSON_NEON)
        const uint8x16_t v_quote = vdupq_n_u8('"');
        const uint8x16_t v_bs = vdupq_n_u8('\\');
        const uint8x16_t v_20 = vdupq_n_u8(0x20);
        for (; i + 16 <= len; i += 16) {
            uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(data + i));
            uint8x16_t m = vorrq_u8(vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bs)), vcltq_u8(v, v_20));
            if (__builtin_expect(vmaxvq_u8(m) != 0, 0)) {
                for (size_t k = 0; k < 16; ++k) {
                    unsigned char ch = static_cast<unsigned char>(data[i + k]);
                    if (kEscTable[ch]) {
                        out.cur = dst + i + k;
                        write_escaped_slow(out, data, len, i + k);
                        if constexpr (AppendColon) out.put_char(':');
                        return;
                    }
                    dst[i + k] = static_cast<char>(ch);
                }
            }
            vst1q_u8(reinterpret_cast<uint8_t*>(dst + i), v);
        }
#endif
    }
    for (; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (__builtin_expect(kEscTable[c] != 0, 0)) {
            out.cur = dst + i;
            write_escaped_slow(out, data, len, i);
            if constexpr (AppendColon) out.put_char(':');
            return;
        }
        dst[i] = static_cast<char>(c);
    }
    dst[len] = '"';
    if constexpr (AppendColon) {
        dst[len + 1] = ':';
        out.cur = dst + len + 2;
    } else {
        out.cur = dst + len + 1;
    }
}

size_t estimate_dump_size(const Json& j, int depth) {
    if (depth > 4) return 32;
    switch (j.data.index()) {
        case 0: return 4;
        case 1: return 5;
        case 2: return 10;
        case 3: return 14;
        case 4: return std::get<4>(j.data).size() + 4;
        case 5: {
            const auto& arr = std::get<5>(j.data);
            if (arr.empty()) return 2;
            size_t sample = estimate_dump_size(arr[0], depth + 1) + 2;
            return 2 + arr.size() * sample;
        }
        case 6: {
            const auto& obj = std::get<6>(j.data);
            if (obj.empty()) return 2;
            size_t est = 2;
            for (const auto& [k, v] : obj) {
                est += k.size() + 4 + estimate_dump_size(v, depth + 1);
            }
            return est;
        }
        default: return 16;
    }
}

void dump_compact(JsonWriteBuf& out, const Json& j) {
    switch (j.data.index()) {
        case 0:
            out.put_raw("null", 4);
            return;
        case 1:
            if (std::get<1>(j.data)) out.put_raw("true", 4);
            else out.put_raw("false", 5);
            return;
        case 2:
            append_i64_fast(out, std::get<2>(j.data));
            return;
        case 3:
            write_double_fast(out, std::get<3>(j.data));
            return;
        case 4:
            write_escaped_string(out, std::get<4>(j.data));
            return;
        case 5: {
            const auto& arr = std::get<5>(j.data);
            if (arr.empty()) {
                out.put_raw("[]", 2);
                return;
            }
            out.put_char('[');
            for (size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) out.put_char(',');
                dump_compact(out, arr[i]);
            }
            out.put_char(']');
            return;
        }
        case 6: {
            const auto& obj = std::get<6>(j.data);
            if (obj.empty()) {
                out.put_raw("{}", 2);
                return;
            }
            out.put_char('{');
            size_t i = 0;
            for (const auto& [k, v] : obj) {
                if (i++ > 0) out.put_char(',');
                write_escaped_string<true>(out, k);
                dump_compact(out, v);
            }
            out.put_char('}');
            return;
        }
        default:
            out.put_raw("null", 4);
            return;
    }
}

void dump_pretty(JsonWriteBuf& out, const Json& j, int indent, int depth) {
    switch (j.data.index()) {
        case 0:
            out.put_raw("null", 4);
            return;
        case 1:
            if (std::get<1>(j.data)) out.put_raw("true", 4);
            else out.put_raw("false", 5);
            return;
        case 2:
            append_i64_fast(out, std::get<2>(j.data));
            return;
        case 3:
            write_double_fast(out, std::get<3>(j.data));
            return;
        case 4:
            write_escaped_string(out, std::get<4>(j.data));
            return;
        case 5: {
            const auto& arr = std::get<5>(j.data);
            if (arr.empty()) {
                out.put_raw("[]", 2);
                return;
            }
            out.put_char('[');
            for (size_t i = 0; i < arr.size(); ++i) {
                if (i > 0) out.put_char(',');
                out.put_char('\n');
                out.put_fill(static_cast<size_t>((depth + 1) * indent), ' ');
                dump_pretty(out, arr[i], indent, depth + 1);
            }
            out.put_char('\n');
            out.put_fill(static_cast<size_t>(depth * indent), ' ');
            out.put_char(']');
            return;
        }
        case 6: {
            const auto& obj = std::get<6>(j.data);
            if (obj.empty()) {
                out.put_raw("{}", 2);
                return;
            }
            out.put_char('{');
            size_t i = 0;
            for (const auto& [k, v] : obj) {
                if (i++ > 0) out.put_char(',');
                out.put_char('\n');
                out.put_fill(static_cast<size_t>((depth + 1) * indent), ' ');
                write_escaped_string(out, k);
                out.put_raw(": ", 2);
                dump_pretty(out, v, indent, depth + 1);
            }
            out.put_char('\n');
            out.put_fill(static_cast<size_t>(depth * indent), ' ');
            out.put_char('}');
            return;
        }
        default:
            out.put_raw("null", 4);
            return;
    }
}

class Parser {
public:
    explicit Parser(std::string_view s) : p_(s.data()), end_(s.data() + s.size()) {}

    Json parse_root() {
        skip_ws();
        Json v = parse_value();
        skip_ws();
        if (p_ != end_) throw std::runtime_error("Trailing characters in JSON");
        return v;
    }

private:
    const char* p_;
    const char* end_;

    void skip_ws() {
        while (p_ < end_ && kWsTable[static_cast<unsigned char>(*p_)]) ++p_;
    }

    char peek() const {
        if (__builtin_expect(p_ >= end_, 0)) throw std::runtime_error("Unexpected end of JSON");
        return *p_;
    }

    char next() {
        char c = peek();
        ++p_;
        return c;
    }

    Json parse_value() {
        skip_ws();
        switch (peek()) {
            case 'n': return parse_literal("null", 4, Json(nullptr));
            case 't': return parse_literal("true", 4, Json(true));
            case 'f': return parse_literal("false", 5, Json(false));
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

    Json parse_literal(const char* lit, size_t len, Json val) {
        if (static_cast<size_t>(end_ - p_) < len || std::memcmp(p_, lit, len) != 0) {
            throw std::runtime_error("Invalid JSON literal");
        }
        p_ += len;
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
        if (static_cast<size_t>(end_ - p_) < 4) throw std::runtime_error("Invalid \\u escape");
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = *p_++;
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else throw std::runtime_error("Invalid hex in \\u escape");
        }
        return v;
    }

    void parse_string_escaped(const char* start, size_t hit, std::string& out) {
        out.clear();
        out.reserve(hit + 64);
        out.append(start, hit);
        p_ = start + hit;

        while (p_ < end_) {
            char c = *p_;
            if (c == '"') {
                ++p_;
                return;
            }
            if (c == '\\') {
                ++p_;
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
                        if (cp >= 0xD800 && cp <= 0xDBFF && static_cast<size_t>(end_ - p_) >= 2 &&
                            p_[0] == '\\' && p_[1] == 'u') {
                            p_ += 2;
                            uint32_t lo = parse_hex4();
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: throw std::runtime_error("Invalid escape");
                }
                size_t run = find_json_str_special(p_, static_cast<size_t>(end_ - p_));
                if (run > 0) {
                    out.append(p_, run);
                    p_ += run;
                }
            } else {
                size_t run = find_json_str_special(p_, static_cast<size_t>(end_ - p_));
                out.append(p_, run);
                p_ += run;
            }
        }
        throw std::runtime_error("Unexpected end of JSON string");
    }

    std::string parse_string() {
        if (next() != '"') throw std::runtime_error("Expected '\"'");
        const char* start = p_;
        size_t rem = static_cast<size_t>(end_ - p_);
        size_t hit = find_json_str_special(start, rem);
        if (__builtin_expect(hit >= rem, 0)) throw std::runtime_error("Unexpected end of JSON string");
        if (__builtin_expect(start[hit] == '"', 1)) {
            p_ = start + hit + 1;
            return std::string(start, hit);
        }
        std::string out;
        parse_string_escaped(start, hit, out);
        return out;
    }

    __attribute__((always_inline)) inline std::string_view parse_key_sv(std::string& scratch) {
        if (next() != '"') throw std::runtime_error("Expected '\"'");
        const char* start = p_;
        size_t rem = static_cast<size_t>(end_ - p_);
        size_t hit = find_json_str_special(start, rem);
        if (__builtin_expect(hit >= rem, 0)) throw std::runtime_error("Unexpected end of JSON string");
        if (__builtin_expect(start[hit] == '"', 1)) {
            p_ = start + hit + 1;
            return std::string_view(start, hit);
        }
        parse_string_escaped(start, hit, scratch);
        return std::string_view(scratch);
    }

    Json parse_number() {
        const char* start = p_;
        bool neg = false;
        if (*p_ == '-') {
            neg = true;
            ++p_;
        }
        const char* dstart = p_;
        uint64_t acc = 0;
        while (p_ < end_ && is_ascii_digit(static_cast<unsigned char>(*p_))) {
            acc = acc * 10 + static_cast<uint64_t>(*p_ - '0');
            ++p_;
        }
        size_t ndigits = static_cast<size_t>(p_ - dstart);
        bool has_dot = (p_ < end_ && *p_ == '.');
        bool has_exp = (p_ < end_ && (*p_ == 'e' || *p_ == 'E'));
        if (!has_dot && !has_exp && ndigits > 0 && ndigits <= 18) {
            int64_t val = neg ? -static_cast<int64_t>(acc) : static_cast<int64_t>(acc);
            return Json(val);
        }

        bool is_float = false;
        size_t frac_digits = 0;
        bool frac_overflow = (ndigits > 15);
        if (has_dot) {
            is_float = true;
            ++p_;
            const char* fstart = p_;
            while (p_ < end_ && is_ascii_digit(static_cast<unsigned char>(*p_))) {
                if (!frac_overflow && static_cast<size_t>(p_ - fstart) + ndigits < 15) {
                    acc = acc * 10 + static_cast<uint64_t>(*p_ - '0');
                } else {
                    frac_overflow = true;
                }
                ++p_;
            }
            frac_digits = static_cast<size_t>(p_ - fstart);
        }
        bool still_has_exp = (p_ < end_ && (*p_ == 'e' || *p_ == 'E'));
        if (has_dot && !still_has_exp && !frac_overflow && (ndigits + frac_digits) > 0 &&
            (ndigits + frac_digits) <= 15 && frac_digits <= 15) {
            double dv = static_cast<double>(acc) / kPow10[frac_digits];
            return Json(neg ? -dv : dv);
        }
        if (still_has_exp) {
            is_float = true;
            ++p_;
            if (p_ < end_ && (*p_ == '+' || *p_ == '-')) ++p_;
            while (p_ < end_ && is_ascii_digit(static_cast<unsigned char>(*p_))) ++p_;
        }
        size_t len = static_cast<size_t>(p_ - start);
        if (!is_float) {
            int64_t val = 0;
            auto [ptr, ec] = std::from_chars(start, p_, val);
            if (ec == std::errc{} && ptr == p_) return Json(val);
        }
#if defined(__GLIBCXX__) && __GLIBCXX__ >= 20210101
        double dval = 0.0;
        auto [dptr, dec] = std::from_chars(start, p_, dval);
        if (dec == std::errc{} && dptr == p_) return Json(dval);
#endif
        if (len < 63) {
            char tmp[64];
            std::memcpy(tmp, start, len);
            tmp[len] = '\0';
            char* ep = nullptr;
            return Json(std::strtod(tmp, &ep));
        }
        std::string tmp(start, len);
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
        arr.reserve((end_ - p_ > 256) ? 16 : 8);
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
        obj.reserve((end_ - p_ > 256) ? 24 : 8);
        std::unique_ptr<std::unordered_map<std::string, size_t>> large_idx;
        std::string key_scratch;
        uint64_t bloom0 = 0;
        uint64_t bloom1 = 0;
        while (true) {
            skip_ws();
            std::string_view key_sv = parse_key_sv(key_scratch);
            skip_ws();
            if (next() != ':') throw std::runtime_error("Expected ':' in object");
            Json val = parse_value();
            if (__builtin_expect(!large_idx, 1)) {
                const size_t klen = key_sv.size();
                uint32_t bh = static_cast<uint32_t>(klen * 7u);
                if (klen > 0) {
                    bh += static_cast<uint32_t>(static_cast<unsigned char>(key_sv[0])) * 31u +
                          static_cast<uint32_t>(static_cast<unsigned char>(key_sv[klen - 1])) * 17u +
                          static_cast<uint32_t>(static_cast<unsigned char>(key_sv[klen >> 1])) * 13u;
                }
                bh &= 127u;
                uint64_t& bword = (bh < 64u) ? bloom0 : bloom1;
                const uint64_t bbit = 1ULL << (bh & 63u);
                if (__builtin_expect((bword & bbit) == 0, 1)) {
                    bword |= bbit;
                    obj.emplace_back_sv(key_sv, std::move(val));
                } else {
                    auto it = obj.find(key_sv);
                    if (it != obj.end()) {
                        it->second = std::move(val);
                    } else {
                        obj.emplace_back_sv(key_sv, std::move(val));
                    }
                }
                if (__builtin_expect(obj.size() > 64, 0)) {
                    large_idx = std::make_unique<std::unordered_map<std::string, size_t>>();
                    large_idx->reserve(128);
                    size_t i = 0;
                    for (const auto& [k, _] : obj) large_idx->emplace(k, i++);
                }
            } else {
                std::string kstr(key_sv);
                auto it = large_idx->find(kstr);
                if (it != large_idx->end()) {
                    (obj.begin() + static_cast<std::ptrdiff_t>(it->second))->second = std::move(val);
                } else {
                    size_t idx = obj.size();
                    large_idx->emplace(kstr, idx);
                    obj.emplace_back_unchecked(std::move(kstr), std::move(val));
                }
            }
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
    if (indent >= 0) {
        JsonWriteBuf out(256);
        dump_pretty(out, *this, indent, 0);
        return out.finish();
    }
    size_t est = estimate_dump_size(*this, 0);
    est += est / 8 + 64;
    JsonWriteBuf out(est);
    dump_compact(out, *this);
    return out.finish();
}

Json Json::parse(std::string_view input) {
    Parser p(input);
    return p.parse_root();
}

}  // namespace fs_app
