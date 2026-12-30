#include "stream_engine.hpp"
#include "common.hpp"

#include <curl/curl.h>
#include <fcntl.h>
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/aes.h>
#include <openssl/evp.h>
#include <openssl/opensslv.h>
#if !defined(OPENSSL_NO_ENGINE) && !defined(LIBRESSL_VERSION_NUMBER)
#include <openssl/engine.h>
#include <openssl/obj_mac.h>
#endif
#include <pugixml.hpp>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#include <emmintrin.h>
#include <wmmintrin.h>
#define FS_HAVE_X86_AESNI_DISPATCH 1
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

namespace fs_app {

namespace {

std::map<std::string, std::string> parse_hls_attrs(std::string_view line) {
    std::map<std::string, std::string> attrs;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ',' || std::isspace(static_cast<unsigned char>(line[i])))) ++i;
        size_t eq = line.find('=', i);
        if (eq == std::string_view::npos) break;
        std::string key = to_lower(trim(line.substr(i, eq - i)));
        i = eq + 1;
        std::string val;
        if (i < line.size() && line[i] == '"') {
            ++i;
            size_t endq = line.find('"', i);
            if (endq == std::string_view::npos) {
                val = std::string(line.substr(i));
                i = line.size();
            } else {
                val = std::string(line.substr(i, endq - i));
                i = endq + 1;
            }
        } else {
            size_t comma = line.find(',', i);
            if (comma == std::string_view::npos) {
                val = trim(line.substr(i));
                i = line.size();
            } else {
                val = trim(line.substr(i, comma - i));
                i = comma + 1;
            }
        }
        attrs[std::move(key)] = std::move(val);
    }
    return attrs;
}

std::pair<int64_t, int64_t> parse_byterange(std::string_view s, int64_t prev_end) {
    size_t at = s.find('@');
    try {
        if (at != std::string_view::npos) {
            int64_t len = std::stoll(std::string(s.substr(0, at)));
            int64_t off = std::stoll(std::string(s.substr(at + 1)));
            return {off, len};
        }
        int64_t len = std::stoll(std::string(s));
        return {prev_end >= 0 ? prev_end : 0, len};
    } catch (...) {
        return {-1, -1};
    }
}

std::string replace_dash_template(std::string tmpl, const std::string& rep_id,
                                  int64_t bandwidth, uint64_t number, uint64_t time_val) {
    auto replace_var = [&](const std::string& name, const std::string& raw_val, uint64_t num_val) {
        size_t pos = 0;
        std::string prefix = "$" + name;
        while ((pos = tmpl.find(prefix, pos)) != std::string::npos) {
            size_t end = tmpl.find('$', pos + prefix.size());
            if (end == std::string::npos) break;
            std::string spec = tmpl.substr(pos + prefix.size(), end - (pos + prefix.size()));
            std::string rep;
            if (spec.empty()) {
                rep = raw_val;
            } else if (spec[0] == '%') {
                char buf[64];
                std::string fmt = spec;
                // Convert %05d to %05llu safely
                if (!fmt.empty() && fmt.back() == 'd') {
                    fmt.pop_back();
                    fmt += "llu";
                }
                std::snprintf(buf, sizeof(buf), fmt.c_str(), static_cast<unsigned long long>(num_val));
                rep = buf;
            } else {
                pos = end + 1;
                continue;
            }
            tmpl.replace(pos, end - pos + 1, rep);
            pos += rep.size();
        }
    };

    replace_var("RepresentationID", rep_id, 0);
    replace_var("Bandwidth", std::to_string(bandwidth), static_cast<uint64_t>(bandwidth));
    replace_var("Number", std::to_string(number), number);
    replace_var("Time", std::to_string(time_val), time_val);

    // Replace $$ with $
    size_t dpos = 0;
    while ((dpos = tmpl.find("$$", dpos)) != std::string::npos) {
        tmpl.replace(dpos, 2, "$");
        ++dpos;
    }
    return tmpl;
}

double parse_iso8601_duration(std::string_view s) {
    // Handles PT1H2M3.5S
    if (!starts_with_icase(s, "PT")) return 0.0;
    double total = 0.0;
    size_t i = 2;
    while (i < s.size()) {
        size_t j = i;
        while (j < s.size() && (std::isdigit(static_cast<unsigned char>(s[j])) || s[j] == '.')) ++j;
        if (j == i || j >= s.size()) break;
        double val = std::stod(std::string(s.substr(i, j - i)));
        char u = static_cast<char>(std::toupper(static_cast<unsigned char>(s[j])));
        if (u == 'H') total += val * 3600.0;
        else if (u == 'M') total += val * 60.0;
        else if (u == 'S') total += val;
        i = j + 1;
    }
    return total;
}

bool hex_to_bytes16(const std::string& hex_in, uint8_t out[16]) {
    std::string h = to_lower(trim(hex_in));
    if (h.starts_with("0x")) h = h.substr(2);
    if (h.size() > 32) return false;
    while (h.size() < 32) h.insert(h.begin(), '0');
    for (int i = 0; i < 16; ++i) {
        auto val = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        };
        int hi = val(h[i * 2]);
        int lo = val(h[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

#ifdef FS_HAVE_X86_AESNI_DISPATCH
bool has_aesni_runtime() {
    static const bool supported = []() {
        unsigned int a = 0, b = 0, c = 0, d = 0;
        if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
        return (c & (1u << 25)) != 0;
    }();
    return supported;
}

__attribute__((target("aes,sse2")))
inline __m128i aes128_expand_step(__m128i key, __m128i keygened) {
    keygened = _mm_shuffle_epi32(keygened, _MM_SHUFFLE(3, 3, 3, 3));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    return _mm_xor_si128(key, keygened);
}

__attribute__((target("aes,sse2")))
void aes128_dec_keys_aesni(const uint8_t key[16], __m128i dk[11]) {
    __m128i ek[11];
    ek[0] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key));
    ek[1] = aes128_expand_step(ek[0], _mm_aeskeygenassist_si128(ek[0], 0x01));
    ek[2] = aes128_expand_step(ek[1], _mm_aeskeygenassist_si128(ek[1], 0x02));
    ek[3] = aes128_expand_step(ek[2], _mm_aeskeygenassist_si128(ek[2], 0x04));
    ek[4] = aes128_expand_step(ek[3], _mm_aeskeygenassist_si128(ek[3], 0x08));
    ek[5] = aes128_expand_step(ek[4], _mm_aeskeygenassist_si128(ek[4], 0x10));
    ek[6] = aes128_expand_step(ek[5], _mm_aeskeygenassist_si128(ek[5], 0x20));
    ek[7] = aes128_expand_step(ek[6], _mm_aeskeygenassist_si128(ek[6], 0x40));
    ek[8] = aes128_expand_step(ek[7], _mm_aeskeygenassist_si128(ek[7], 0x80));
    ek[9] = aes128_expand_step(ek[8], _mm_aeskeygenassist_si128(ek[8], 0x1B));
    ek[10] = aes128_expand_step(ek[9], _mm_aeskeygenassist_si128(ek[9], 0x36));
    dk[0] = ek[10];
    for (int i = 1; i < 10; ++i) dk[i] = _mm_aesimc_si128(ek[10 - i]);
    dk[10] = ek[0];
}

__attribute__((target("aes,sse2")))
void aes128_cbc_dec_range_aesni(const uint8_t* in, uint8_t* out, size_t nbytes,
                                const __m128i dk[11], const uint8_t iv_bytes[16]) {
    const size_t blocks = nbytes / 16;
    __m128i prev = _mm_loadu_si128(reinterpret_cast<const __m128i*>(iv_bytes));
    size_t i = 0;
    for (; i + 8 <= blocks; i += 8) {
        const __m128i c0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + (i + 0) * 16));
        const __m128i c1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + (i + 1) * 16));
        const __m128i c2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + (i + 2) * 16));
        const __m128i c3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + (i + 3) * 16));
        const __m128i c4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + (i + 4) * 16));
        const __m128i c5 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + (i + 5) * 16));
        const __m128i c6 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + (i + 6) * 16));
        const __m128i c7 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + (i + 7) * 16));

        __m128i m0 = _mm_xor_si128(c0, dk[0]);
        __m128i m1 = _mm_xor_si128(c1, dk[0]);
        __m128i m2 = _mm_xor_si128(c2, dk[0]);
        __m128i m3 = _mm_xor_si128(c3, dk[0]);
        __m128i m4 = _mm_xor_si128(c4, dk[0]);
        __m128i m5 = _mm_xor_si128(c5, dk[0]);
        __m128i m6 = _mm_xor_si128(c6, dk[0]);
        __m128i m7 = _mm_xor_si128(c7, dk[0]);

        for (int r = 1; r < 10; ++r) {
            m0 = _mm_aesdec_si128(m0, dk[r]);
            m1 = _mm_aesdec_si128(m1, dk[r]);
            m2 = _mm_aesdec_si128(m2, dk[r]);
            m3 = _mm_aesdec_si128(m3, dk[r]);
            m4 = _mm_aesdec_si128(m4, dk[r]);
            m5 = _mm_aesdec_si128(m5, dk[r]);
            m6 = _mm_aesdec_si128(m6, dk[r]);
            m7 = _mm_aesdec_si128(m7, dk[r]);
        }

        m0 = _mm_xor_si128(_mm_aesdeclast_si128(m0, dk[10]), prev);
        m1 = _mm_xor_si128(_mm_aesdeclast_si128(m1, dk[10]), c0);
        m2 = _mm_xor_si128(_mm_aesdeclast_si128(m2, dk[10]), c1);
        m3 = _mm_xor_si128(_mm_aesdeclast_si128(m3, dk[10]), c2);
        m4 = _mm_xor_si128(_mm_aesdeclast_si128(m4, dk[10]), c3);
        m5 = _mm_xor_si128(_mm_aesdeclast_si128(m5, dk[10]), c4);
        m6 = _mm_xor_si128(_mm_aesdeclast_si128(m6, dk[10]), c5);
        m7 = _mm_xor_si128(_mm_aesdeclast_si128(m7, dk[10]), c6);
        prev = c7;

        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (i + 0) * 16), m0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (i + 1) * 16), m1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (i + 2) * 16), m2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (i + 3) * 16), m3);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (i + 4) * 16), m4);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (i + 5) * 16), m5);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (i + 6) * 16), m6);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + (i + 7) * 16), m7);
    }
    for (; i < blocks; ++i) {
        const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i * 16));
        __m128i m = _mm_xor_si128(c, dk[0]);
        for (int r = 1; r < 10; ++r) m = _mm_aesdec_si128(m, dk[r]);
        m = _mm_xor_si128(_mm_aesdeclast_si128(m, dk[10]), prev);
        prev = c;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i * 16), m);
    }
}

void aes128_cbc_dec_parallel_aesni(const uint8_t* in, uint8_t* out, size_t nbytes,
                                   const uint8_t key[16], const uint8_t iv[16]) {
    __m128i dk[11];
    aes128_dec_keys_aesni(key, dk);

    const int nthreads = (nbytes >= 4ULL * 1024 * 1024) ? std::min(4, cpu_count()) : 1;
    if (nthreads <= 1) {
        aes128_cbc_dec_range_aesni(in, out, nbytes, dk, iv);
        return;
    }

    const size_t chunk = (nbytes / static_cast<size_t>(nthreads)) & ~size_t(15);
    uint8_t ivs[4][16];
    std::memcpy(ivs[0], iv, 16);
    for (int t = 1; t < nthreads; ++t) {
        std::memcpy(ivs[t], in + static_cast<size_t>(t) * chunk - 16, 16);
    }

    std::vector<std::thread> ths;
    ths.reserve(static_cast<size_t>(nthreads - 1));
    for (int t = 1; t < nthreads; ++t) {
        size_t off = static_cast<size_t>(t) * chunk;
        size_t sz = (t == nthreads - 1) ? (nbytes - off) : chunk;
        ths.emplace_back([in, out, off, sz, &dk, &ivs, t]() {
            aes128_cbc_dec_range_aesni(in + off, out + off, sz, dk, ivs[t]);
        });
    }
    aes128_cbc_dec_range_aesni(in, out, chunk, dk, ivs[0]);
    for (auto& th : ths) th.join();
}
#endif

bool strip_pkcs7_padding(std::string& plain) {
    if (plain.empty()) return false;
    unsigned char pad = static_cast<unsigned char>(plain.back());
    if (pad == 0 || pad > 16 || pad > plain.size()) return false;
    for (size_t i = plain.size() - pad; i < plain.size(); ++i) {
        if (static_cast<unsigned char>(plain[i]) != pad) return false;
    }
    plain.resize(plain.size() - pad);
    return true;
}

bool aes128_cbc_decrypt_raw(const uint8_t* in, uint8_t* out, size_t nbytes,
                            const uint8_t key[16], const uint8_t iv[16], size_t& out_len) {
    out_len = 0;
    if (nbytes == 0 || (nbytes % 16) != 0) return false;
#ifdef FS_HAVE_X86_AESNI_DISPATCH
    if (has_aesni_runtime()) {
        aes128_cbc_dec_parallel_aesni(in, out, nbytes, key, iv);
        out_len = nbytes;
        return true;
    }
#endif
#if !defined(LIBRESSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x30000000L
    static const bool evp_engine_hijacked = []() {
#if !defined(OPENSSL_NO_ENGINE) && !defined(OPENSSL_NO_DEPRECATED_3_0)
        ENGINE* e = ENGINE_get_cipher_engine(NID_aes_128_cbc);
        if (e) {
            ENGINE_finish(e);
            return true;
        }
#endif
        return false;
    }();
    if (!evp_engine_hijacked) {
        static EVP_CIPHER* const s_cipher = EVP_CIPHER_fetch(nullptr, "AES-128-CBC", "provider=default");
        thread_local EVP_CIPHER_CTX* t_ctx = EVP_CIPHER_CTX_new();
        if (s_cipher && t_ctx) {
            int out1 = 0;
            int out2 = 0;
            if (EVP_DecryptInit_ex2(t_ctx, s_cipher, key, iv, nullptr) == 1 &&
                EVP_DecryptUpdate(t_ctx, out, &out1, in, static_cast<int>(nbytes)) == 1 &&
                EVP_DecryptFinal_ex(t_ctx, out + out1, &out2) == 1) {
                out_len = static_cast<size_t>(out1 + out2);
                return true;
            }
            return false;
        }
    }
#elif !defined(LIBRESSL_VERSION_NUMBER)
    thread_local EVP_CIPHER_CTX* t_ctx = EVP_CIPHER_CTX_new();
    if (t_ctx) {
        int out1 = 0;
        int out2 = 0;
        if (EVP_DecryptInit_ex(t_ctx, EVP_aes_128_cbc(), nullptr, key, iv) == 1 &&
            EVP_DecryptUpdate(t_ctx, out, &out1, in, static_cast<int>(nbytes)) == 1 &&
            EVP_DecryptFinal_ex(t_ctx, out + out1, &out2) == 1) {
            out_len = static_cast<size_t>(out1 + out2);
            return true;
        }
        return false;
    }
#endif
    AES_KEY dec_key;
    if (AES_set_decrypt_key(key, 128, &dec_key) != 0) return false;
    uint8_t iv_mut[16];
    std::memcpy(iv_mut, iv, 16);
    AES_cbc_encrypt(in, out, nbytes, &dec_key, iv_mut, AES_DECRYPT);
    out_len = nbytes;
    return true;
}

bool aes128_cbc_decrypt_in_place_impl(std::string& buf, const uint8_t key[16], const uint8_t iv[16]) {
    if (buf.empty() || (buf.size() % 16) != 0) return false;
    const size_t nbytes = buf.size();
    size_t out_len = 0;
    auto* ptr = reinterpret_cast<uint8_t*>(buf.data());
    bool used_nopad = false;
#ifdef FS_HAVE_X86_AESNI_DISPATCH
    used_nopad = has_aesni_runtime();
#endif
    if (!aes128_cbc_decrypt_raw(ptr, ptr, nbytes, key, iv, out_len)) {
        buf.clear();
        return false;
    }
    buf.resize(out_len);
    if (used_nopad || out_len == nbytes) {
#if !defined(LIBRESSL_VERSION_NUMBER)
        if (!used_nopad && out_len < nbytes) return true;
#endif
        if (!strip_pkcs7_padding(buf)) {
            buf.clear();
            return false;
        }
    }
    return true;
}

bool aes128_cbc_decrypt(std::string_view cipher, const uint8_t key[16], const uint8_t iv[16], std::string& plain) {
    if (cipher.empty() || (cipher.size() % 16) != 0) return false;
    const size_t nbytes = cipher.size();
    bool ok = false;
    bool used_nopad = false;
#ifdef FS_HAVE_X86_AESNI_DISPATCH
    used_nopad = has_aesni_runtime();
#endif
#if defined(__cpp_lib_string_resize_and_overwrite) && __cpp_lib_string_resize_and_overwrite >= 202110L
    plain.resize_and_overwrite(nbytes, [&](char* out, size_t cap) -> size_t {
        size_t out_len = 0;
        ok = aes128_cbc_decrypt_raw(reinterpret_cast<const uint8_t*>(cipher.data()),
                                    reinterpret_cast<uint8_t*>(out),
                                    cap, key, iv, out_len);
        return ok ? out_len : 0;
    });
#else
    plain.resize(nbytes);
    size_t out_len = 0;
    ok = aes128_cbc_decrypt_raw(reinterpret_cast<const uint8_t*>(cipher.data()),
                                reinterpret_cast<uint8_t*>(plain.data()),
                                nbytes, key, iv, out_len);
    if (ok) plain.resize(out_len);
#endif
    if (!ok) {
        plain.clear();
        return false;
    }
    if (used_nopad || plain.size() == nbytes) {
        if (!strip_pkcs7_padding(plain)) {
            plain.clear();
            return false;
        }
    }
    return true;
}

bool write_all_fd(int fd, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t done = 0;
    while (done < len) {
        ssize_t w = ::write(fd, p + done, len - done);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return false;
        }
        done += static_cast<size_t>(w);
    }
    return true;
}

bool run_ffmpeg_remux(const std::vector<std::string>& args, std::string& err) {
    pid_t pid = ::fork();
    if (pid < 0) {
        err = "fork failed for ffmpeg";
        return false;
    }
    if (pid == 0) {
        std::vector<char*> c_args;
        c_args.push_back(const_cast<char*>("ffmpeg"));
        for (const auto& a : args) c_args.push_back(const_cast<char*>(a.c_str()));
        c_args.push_back(nullptr);
        ::execvp("ffmpeg", c_args.data());
        ::_exit(127);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) < 0) {
        err = "waitpid failed for ffmpeg";
        return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        err = "ffmpeg exited with status " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return false;
    }
    return true;
}

}  // namespace

bool aes128_cbc_decrypt_bytes(std::string_view cipher, const uint8_t key[16], const uint8_t iv[16], std::string& plain) {
    return aes128_cbc_decrypt(cipher, key, iv, plain);
}

bool aes128_cbc_decrypt_inplace(std::string& buf, const uint8_t key[16], const uint8_t iv[16]) {
    return aes128_cbc_decrypt_in_place_impl(buf, key, iv);
}

bool parse_hls_playlist(const std::string& content, const std::string& base_url,
                        ParsedStreamManifest& out, std::string& err) {
    out = ParsedStreamManifest{};
    out.type = "hls";
    if (content.find("#EXTM3U") == std::string::npos) {
        err = "Missing #EXTM3U header";
        return false;
    }

    std::istringstream iss(content);
    std::string line;

    bool has_stream_inf = content.find("#EXT-X-STREAM-INF:") != std::string::npos;
    if (has_stream_inf) {
        out.is_master = true;
        int vid_idx = 0;
        int aud_idx = 0;
        while (std::getline(iss, line)) {
            line = trim(line);
            if (line.empty()) continue;
            if (line.starts_with("#EXT-X-MEDIA:")) {
                auto attrs = parse_hls_attrs(line.substr(13));
                if (to_lower(attrs["type"]) == "audio" && !attrs["uri"].empty()) {
                    StreamTrack at;
                    at.id = "audio_" + std::to_string(aud_idx++);
                    at.kind = "audio";
                    at.audio_group = attrs["group-id"];
                    at.language = attrs["language"];
                    at.playlist_url = resolve_relative_url(base_url, attrs["uri"]);
                    out.tracks.push_back(std::move(at));
                }
            } else if (line.starts_with("#EXT-X-STREAM-INF:")) {
                auto attrs = parse_hls_attrs(line.substr(18));
                std::string uri;
                while (std::getline(iss, uri)) {
                    uri = trim(uri);
                    if (!uri.empty() && uri[0] != '#') break;
                }
                if (!uri.empty()) {
                    StreamTrack vt;
                    vt.id = "video_" + std::to_string(vid_idx++);
                    vt.kind = attrs["audio"].empty() ? "muxed" : "video";
                    try { vt.bandwidth = std::stoll(attrs["bandwidth"]); } catch (...) {}
                    vt.resolution = attrs["resolution"];
                    vt.codecs = attrs["codecs"];
                    vt.audio_group = attrs["audio"];
                    vt.playlist_url = resolve_relative_url(base_url, uri);
                    out.tracks.push_back(std::move(vt));
                }
            }
        }
        if (out.tracks.empty()) {
            err = "No variants found in HLS master playlist";
            return false;
        }
        return true;
    }

    // Media playlist
    out.is_master = false;
    StreamTrack tr;
    tr.id = "main";
    tr.kind = "muxed";
    tr.playlist_url = base_url;

    uint64_t media_seq = 0;
    std::string cur_key_method;
    std::string cur_key_uri;
    std::string cur_iv;
    double cur_dur = 0.0;
    int64_t pending_br_off = -1;
    int64_t pending_br_len = -1;
    int64_t prev_br_end = 0;
    int seg_idx = 0;

    while (std::getline(iss, line)) {
        line = trim(line);
        if (line.empty()) continue;
        if (line.starts_with("#EXT-X-MEDIA-SEQUENCE:")) {
            try { media_seq = std::stoull(trim(line.substr(22))); } catch (...) {}
        } else if (line.starts_with("#EXT-X-KEY:")) {
            auto attrs = parse_hls_attrs(line.substr(11));
            cur_key_method = to_lower(attrs["method"]);
            if (cur_key_method == "none") {
                cur_key_method.clear();
                cur_key_uri.clear();
                cur_iv.clear();
            } else {
                cur_key_uri = attrs["uri"].empty() ? "" : resolve_relative_url(base_url, attrs["uri"]);
                cur_iv = attrs["iv"];
            }
        } else if (line.starts_with("#EXT-X-MAP:")) {
            auto attrs = parse_hls_attrs(line.substr(11));
            if (!attrs["uri"].empty()) {
                StreamSegment init_seg;
                init_seg.index = seg_idx++;
                init_seg.is_init = true;
                init_seg.uri = resolve_relative_url(base_url, attrs["uri"]);
                if (!attrs["byterange"].empty()) {
                    auto [off, len] = parse_byterange(attrs["byterange"], 0);
                    init_seg.byte_offset = off;
                    init_seg.byte_length = len;
                }
                tr.segments.push_back(std::move(init_seg));
            }
        } else if (line.starts_with("#EXTINF:")) {
            std::string dstr = line.substr(8);
            size_t comma = dstr.find(',');
            if (comma != std::string::npos) dstr.resize(comma);
            try { cur_dur = std::stod(trim(dstr)); } catch (...) { cur_dur = 0.0; }
        } else if (line.starts_with("#EXT-X-BYTERANGE:")) {
            auto [off, len] = parse_byterange(line.substr(17), prev_br_end);
            pending_br_off = off;
            pending_br_len = len;
            if (off >= 0 && len > 0) prev_br_end = off + len;
        } else if (line[0] == '#') {
            continue;
        } else {
            StreamSegment seg;
            seg.index = seg_idx++;
            seg.uri = resolve_relative_url(base_url, line);
            seg.duration = cur_dur;
            seg.byte_offset = pending_br_off;
            seg.byte_length = pending_br_len;
            seg.key_method = cur_key_method;
            seg.key_uri = cur_key_uri;
            seg.iv_hex = cur_iv;
            seg.media_seq = media_seq++;
            out.total_duration += cur_dur;
            tr.segments.push_back(std::move(seg));
            cur_dur = 0.0;
            pending_br_off = -1;
            pending_br_len = -1;
        }
    }
    if (tr.segments.empty()) {
        err = "No segments found in HLS media playlist";
        return false;
    }
    out.tracks.push_back(std::move(tr));
    return true;
}

bool parse_dash_mpd(const std::string& xml_content, const std::string& base_url,
                    ParsedStreamManifest& out, std::string& err) {
    out = ParsedStreamManifest{};
    out.type = "dash";
    out.is_master = true;

    pugi::xml_document doc;
    pugi::xml_parse_result res = doc.load_string(xml_content.c_str());
    if (!res) {
        err = std::string("Invalid MPD XML: ") + res.description();
        return false;
    }
    pugi::xml_node mpd = doc.child("MPD");
    if (!mpd) {
        err = "Missing <MPD> root node";
        return false;
    }

    double mpd_dur = parse_iso8601_duration(mpd.attribute("mediaPresentationDuration").as_string());
    out.total_duration = mpd_dur;

    std::string mpd_base = base_url;
    if (auto bu = mpd.child("BaseURL")) {
        std::string btxt = trim(bu.child_value());
        if (!btxt.empty()) mpd_base = resolve_relative_url(base_url, btxt);
    }

    pugi::xml_node period = mpd.child("Period");
    if (!period) {
        err = "Missing <Period> in MPD";
        return false;
    }
    double period_dur = parse_iso8601_duration(period.attribute("duration").as_string());
    if (period_dur > 0.0) out.total_duration = period_dur;

    std::string period_base = mpd_base;
    if (auto bu = period.child("BaseURL")) {
        std::string btxt = trim(bu.child_value());
        if (!btxt.empty()) period_base = resolve_relative_url(mpd_base, btxt);
    }

    for (pugi::xml_node aset : period.children("AdaptationSet")) {
        std::string mime = to_lower(aset.attribute("mimeType").as_string());
        std::string ctype = to_lower(aset.attribute("contentType").as_string());
        std::string lang = aset.attribute("lang").as_string();
        std::string aset_kind = "video";
        if (ctype == "audio" || mime.find("audio") != std::string::npos) aset_kind = "audio";
        else if (ctype == "text" || mime.find("text") != std::string::npos) continue;

        pugi::xml_node aset_tmpl = aset.child("SegmentTemplate");
        std::string aset_base = period_base;
        if (auto bu = aset.child("BaseURL")) {
            std::string btxt = trim(bu.child_value());
            if (!btxt.empty()) aset_base = resolve_relative_url(period_base, btxt);
        }

        for (pugi::xml_node rep : aset.children("Representation")) {
            StreamTrack tr;
            tr.id = rep.attribute("id").as_string();
            if (tr.id.empty()) tr.id = aset_kind + "_" + std::to_string(out.tracks.size());
            tr.kind = aset_kind;
            tr.bandwidth = rep.attribute("bandwidth").as_llong(0);
            int w = rep.attribute("width").as_int(0);
            int h = rep.attribute("height").as_int(0);
            if (w > 0 && h > 0) tr.resolution = std::to_string(w) + "x" + std::to_string(h);
            tr.codecs = rep.attribute("codecs").as_string();
            if (tr.codecs.empty()) tr.codecs = aset.attribute("codecs").as_string();
            tr.language = lang;

            std::string rep_base = aset_base;
            if (auto bu = rep.child("BaseURL")) {
                std::string btxt = trim(bu.child_value());
                if (!btxt.empty()) rep_base = resolve_relative_url(aset_base, btxt);
            }

            pugi::xml_node tmpl = rep.child("SegmentTemplate");
            if (!tmpl) tmpl = aset_tmpl;

            int seg_idx = 0;
            if (tmpl) {
                std::string init_t = tmpl.attribute("initialization").as_string();
                std::string media_t = tmpl.attribute("media").as_string();
                uint64_t start_num = tmpl.attribute("startNumber").as_ullong(1);
                uint64_t timescale = tmpl.attribute("timescale").as_ullong(1);
                uint64_t duration = tmpl.attribute("duration").as_ullong(0);

                if (!init_t.empty()) {
                    StreamSegment s;
                    s.index = seg_idx++;
                    s.is_init = true;
                    s.uri = resolve_relative_url(
                        rep_base, replace_dash_template(init_t, tr.id, tr.bandwidth, start_num, 0));
                    tr.segments.push_back(std::move(s));
                }

                if (auto tl = tmpl.child("SegmentTimeline")) {
                    uint64_t cur_t = 0;
                    uint64_t cur_n = start_num;
                    for (pugi::xml_node snode : tl.children("S")) {
                        if (snode.attribute("t")) cur_t = snode.attribute("t").as_ullong();
                        uint64_t d = snode.attribute("d").as_ullong(0);
                        int64_t r = snode.attribute("r").as_llong(0);
                        int64_t count = (r >= 0) ? (r + 1) : 1;
                        for (int64_t k = 0; k < count; ++k) {
                            StreamSegment seg;
                            seg.index = seg_idx++;
                            seg.duration = timescale > 0 ? static_cast<double>(d) / timescale : 0.0;
                            seg.uri = resolve_relative_url(
                                rep_base, replace_dash_template(media_t, tr.id, tr.bandwidth, cur_n, cur_t));
                            tr.segments.push_back(std::move(seg));
                            cur_t += d;
                            ++cur_n;
                        }
                    }
                } else if (duration > 0 && timescale > 0 && out.total_duration > 0.0) {
                    double seg_sec = static_cast<double>(duration) / timescale;
                    size_t n_segs = static_cast<size_t>(std::ceil(out.total_duration / seg_sec));
                    for (size_t k = 0; k < n_segs; ++k) {
                        StreamSegment seg;
                        seg.index = seg_idx++;
                        seg.duration = seg_sec;
                        seg.uri = resolve_relative_url(
                            rep_base, replace_dash_template(media_t, tr.id, tr.bandwidth, start_num + k, k * duration));
                        tr.segments.push_back(std::move(seg));
                    }
                }
            } else if (auto sl = rep.child("SegmentList")) {
                if (auto init_n = sl.child("Initialization")) {
                    std::string src = init_n.attribute("sourceURL").as_string();
                    if (!src.empty()) {
                        StreamSegment s;
                        s.index = seg_idx++;
                        s.is_init = true;
                        s.uri = resolve_relative_url(rep_base, src);
                        tr.segments.push_back(std::move(s));
                    }
                }
                for (pugi::xml_node su : sl.children("SegmentURL")) {
                    std::string media_u = su.attribute("media").as_string();
                    if (!media_u.empty()) {
                        StreamSegment seg;
                        seg.index = seg_idx++;
                        seg.uri = resolve_relative_url(rep_base, media_u);
                        tr.segments.push_back(std::move(seg));
                    }
                }
            } else if (rep_base != period_base || rep.child("BaseURL")) {
                StreamSegment seg;
                seg.index = 0;
                seg.uri = rep_base;
                seg.duration = out.total_duration;
                tr.segments.push_back(std::move(seg));
            }

            if (!tr.segments.empty()) {
                out.tracks.push_back(std::move(tr));
            }
        }
    }

    if (out.tracks.empty()) {
        err = "No playable DASH representations found";
        return false;
    }
    return true;
}

StreamEngine::StreamEngine(CacheDB& db, DirectEngine& direct) : db_(db), direct_(direct) {}

bool StreamEngine::resolve_stream(const std::string& url, ParsedStreamManifest& out, std::string& err) {
    std::string body;
    long status = 0;
    if (!direct_.fetch_memory(url, body, nullptr, nullptr, &status, "", "", &err)) {
        if (err.empty()) err = "HTTP status " + std::to_string(status);
        return false;
    }

    if (body.find("#EXTM3U") != std::string::npos || ends_with_icase(url, ".m3u8")) {
        if (!parse_hls_playlist(body, url, out, err)) return false;
        if (out.is_master) {
            std::vector<std::string> sub_urls;
            sub_urls.reserve(out.tracks.size());
            for (const auto& tr : out.tracks) sub_urls.push_back(tr.playlist_url);
            std::vector<std::string> sub_bodies;
            auto oks = direct_.fetch_memory_batch(sub_urls, sub_bodies);
            for (size_t i = 0; i < out.tracks.size(); ++i) {
                if (!oks[i]) continue;
                ParsedStreamManifest sub;
                std::string sub_err;
                if (parse_hls_playlist(sub_bodies[i], out.tracks[i].playlist_url, sub, sub_err) &&
                    !sub.tracks.empty()) {
                    out.tracks[i].segments = std::move(sub.tracks[0].segments);
                    if (sub.total_duration > out.total_duration) out.total_duration = sub.total_duration;
                }
            }
        }
        return true;
    }
    if (body.find("<MPD") != std::string::npos || ends_with_icase(url, ".mpd")) {
        return parse_dash_mpd(body, url, out, err);
    }
    err = "Unrecognized stream manifest format";
    return false;
}

Json StreamEngine::probe(const std::string& url, bool force_live) {
    if (!force_live) {
        if (auto cached = db_.get_stream_meta(url)) {
            (*cached)["kind"] = "stream";
            (*cached)["cache_hit"] = true;
            return *cached;
        }
    }
    ParsedStreamManifest mf;
    std::string err;
    if (!resolve_stream(url, mf, err)) {
        Json e = Json::object();
        e["error"] = err;
        return e;
    }
    Json vars = Json::array();
    for (size_t i = 0; i < mf.tracks.size(); ++i) {
        const auto& t = mf.tracks[i];
        Json tj = Json::object();
        tj["index"] = static_cast<int64_t>(i);
        tj["id"] = t.id;
        tj["kind"] = t.kind;
        tj["bandwidth"] = t.bandwidth;
        tj["resolution"] = t.resolution;
        tj["codecs"] = t.codecs;
        tj["language"] = t.language;
        tj["segments"] = static_cast<int64_t>(t.segments.size());
        vars.push_back(std::move(tj));
    }
    db_.upsert_stream_meta(url, mf.type, mf.total_duration, vars.dump());

    Json j = Json::object();
    j["kind"] = "stream";
    j["url"] = url;
    j["stream_type"] = mf.type;
    j["duration_sec"] = mf.total_duration;
    j["variants"] = std::move(vars);
    j["cache_hit"] = false;
    return j;
}

bool StreamEngine::download_track_segments(int64_t task_id,
                                           const StreamTrack& track,
                                           const std::filesystem::path& track_out,
                                           const std::filesystem::path& seg_dir,
                                           std::atomic<bool>& pause_flag,
                                           std::atomic<bool>& cancel_flag,
                                           std::atomic<uint64_t>& total_dl_bytes,
                                           std::string& err) {
    std::error_code ec;
    std::filesystem::create_directories(seg_dir, ec);

    // Fetch & cache any AES-128 keys
    std::map<std::string, std::array<uint8_t, 16>> key_cache;
    for (const auto& s : track.segments) {
        if (s.key_method == "aes-128" && !s.key_uri.empty() && !key_cache.contains(s.key_uri)) {
            std::string kdata;
            if (!direct_.fetch_memory(s.key_uri, kdata, nullptr, nullptr, nullptr, "", "", &err)) {
                err = "Failed to fetch HLS AES-128 key: " + err;
                return false;
            }
            if (kdata.size() != 16) {
                err = "Invalid AES-128 key length: " + std::to_string(kdata.size());
                return false;
            }
            std::array<uint8_t, 16> arr {};
            std::memcpy(arr.data(), kdata.data(), 16);
            key_cache[s.key_uri] = arr;
        }
    }

    struct SegJob {
        const StreamSegment* seg;
        std::filesystem::path part_path;
        std::string buf;
        std::string ready_data;
        std::string range_str;
        CURL* easy = nullptr;
        int retries = 6;
        int64_t retry_at_ms = 0;
        bool done = false;
        bool written = false;
        bool spilled = false;
        uint64_t* round_bytes = nullptr;
    };
    uint64_t round_bytes = 0;

    std::filesystem::path cursor_path = seg_dir / (track.id + ".cursor");
    size_t write_cursor = 0;
    uint64_t resume_offset = 0;
    if (std::filesystem::exists(cursor_path, ec) && std::filesystem::exists(track_out, ec)) {
        std::ifstream cin(cursor_path);
        size_t saved_idx = 0;
        uint64_t saved_off = 0;
        if (cin >> saved_idx >> saved_off) {
            uint64_t fsz = std::filesystem::file_size(track_out, ec);
            if (!ec && fsz >= saved_off && saved_idx <= track.segments.size()) {
                write_cursor = saved_idx;
                resume_offset = saved_off;
            }
        }
    }

    std::vector<SegJob> jobs;
    jobs.reserve(track.segments.size());
    for (size_t i = 0; i < track.segments.size(); ++i) {
        const auto& s = track.segments[i];
        std::filesystem::path p = seg_dir / (track.id + "_seg_" + std::to_string(s.index) + ".part");
        SegJob jb;
        jb.seg = &s;
        jb.part_path = p;
        if (i < write_cursor) {
            jb.done = true;
            jb.written = true;
        } else if (std::filesystem::exists(p, ec)) {
            uint64_t psz = std::filesystem::file_size(p, ec);
            if (!ec && psz > 0) {
                jb.done = true;
                jb.spilled = true;
                total_dl_bytes.fetch_add(psz);
            }
        }
        jobs.push_back(std::move(jb));
    }
    if (resume_offset > 0) {
        total_dl_bytes.fetch_add(resume_offset);
    }

    int open_flags = O_WRONLY | O_CREAT | O_CLOEXEC | ((resume_offset > 0) ? 0 : O_TRUNC);
    int track_fd = ::open(track_out.c_str(), open_flags, 0644);
    if (track_fd < 0) {
        err = "Failed to open track output " + track_out.string();
        return false;
    }
    if (resume_offset > 0) {
        if (::ftruncate(track_fd, static_cast<off_t>(resume_offset)) != 0 ||
            ::lseek(track_fd, static_cast<off_t>(resume_offset), SEEK_SET) < 0) {
            ::close(track_fd);
            err = "Failed seeking track output " + track_out.string();
            return false;
        }
    }
    uint64_t track_pos = resume_offset;

    struct TrackFdGuard {
        int fd = -1;
        ~TrackFdGuard() { if (fd >= 0) ::close(fd); }
    } track_guard{track_fd};

    constexpr size_t kMaxReorderMemBytes = 32ULL * 1024 * 1024;
    size_t reorder_mem_bytes = 0;
    std::vector<char> copy_buf;
    std::vector<std::string> buf_pool;
    buf_pool.reserve(16);

    auto recycle_buf = [&](std::string&& b) {
        if (buf_pool.size() < 16 && b.capacity() <= 8ULL * 1024 * 1024) {
            b.clear();
            buf_pool.push_back(std::move(b));
        }
    };

    auto drain_contiguous = [&]() -> bool {
        while (write_cursor < jobs.size() && jobs[write_cursor].done) {
            SegJob& j = jobs[write_cursor];
            if (j.spilled) {
                int in_fd = ::open(j.part_path.c_str(), O_RDONLY | O_CLOEXEC);
                if (in_fd < 0) {
                    err = "Failed reading spilled segment " + j.part_path.string();
                    return false;
                }
                if (copy_buf.empty()) copy_buf.resize(256 * 1024);
                while (true) {
                    ssize_t n = ::read(in_fd, copy_buf.data(), copy_buf.size());
                    if (n == 0) break;
                    if (n < 0) {
                        if (errno == EINTR) continue;
                        ::close(in_fd);
                        err = "Failed reading spilled segment " + j.part_path.string();
                        return false;
                    }
                    if (!write_all_fd(track_guard.fd, copy_buf.data(), static_cast<size_t>(n))) {
                        ::close(in_fd);
                        err = "Failed writing track output " + track_out.string();
                        return false;
                    }
                    track_pos += static_cast<uint64_t>(n);
                }
                ::close(in_fd);
                std::filesystem::remove(j.part_path, ec);
                j.spilled = false;
            } else if (!j.ready_data.empty()) {
                size_t sz = j.ready_data.size();
                if (!write_all_fd(track_guard.fd, j.ready_data.data(), sz)) {
                    err = "Failed writing track output " + track_out.string();
                    return false;
                }
                track_pos += sz;
                reorder_mem_bytes -= sz;
                recycle_buf(std::move(j.ready_data));
            }
            j.written = true;
            ++write_cursor;
        }
        return true;
    };

    if (!drain_contiguous()) return false;

    CURLM* multi = curl_multi_init();
    if (!multi) {
        err = "curl_multi_init failed";
        return false;
    }
    curl_multi_setopt(multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
    curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, 32L);

    auto write_cb = +[](char* ptr, size_t size, size_t nmemb, void* ud) -> size_t {
        auto* j = static_cast<SegJob*>(ud);
        size_t n = size * nmemb;
        j->buf.append(ptr, n);
        *j->round_bytes += n;
        return n;
    };

    constexpr size_t kParallel = 16;
    std::vector<CURL*> handle_pool;
    handle_pool.reserve(kParallel);

    auto attach_seg = [&](SegJob& j) -> bool {
        CURL* e = nullptr;
        if (!handle_pool.empty()) {
            e = handle_pool.back();
            handle_pool.pop_back();
            curl_easy_reset(e);
        } else {
            e = curl_easy_init();
        }
        if (!e) return false;
        if (j.buf.empty() && !buf_pool.empty()) {
            j.buf = std::move(buf_pool.back());
            buf_pool.pop_back();
        }
        j.buf.clear();
        j.easy = e;
        j.round_bytes = &round_bytes;
        direct_.configure_easy(e, j.seg->uri, true);
        // No total timeout: 16 parallel segments on a slow link legitimately take long. Stalls are caught
        // by the low-speed limit in configure_easy().
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(e, CURLOPT_WRITEDATA, &j);
        curl_easy_setopt(e, CURLOPT_PRIVATE, &j);
        if (j.seg->byte_offset >= 0 && j.seg->byte_length > 0) {
            j.range_str = std::to_string(j.seg->byte_offset) + "-" +
                          std::to_string(j.seg->byte_offset + j.seg->byte_length - 1);
            curl_easy_setopt(e, CURLOPT_RANGE, j.range_str.c_str());
        }
        curl_multi_add_handle(multi, e);
        return true;
    };

    size_t next_idx = write_cursor;
    size_t active_cnt = 0;

    auto launch_next = [&]() {
        while (active_cnt < kParallel && next_idx < jobs.size()) {
            SegJob& j = jobs[next_idx++];
            if (j.done) continue;
            if (attach_seg(j)) ++active_cnt;
        }
    };

    launch_next();
    bool failed = false;
    int still_running = 0;

    std::vector<SegJob*> waiting;
    while ((active_cnt > 0 || !waiting.empty() || next_idx < jobs.size()) && !pause_flag.load() && !cancel_flag.load() && !failed) {
        curl_multi_perform(multi, &still_running);
        int msgs = 0;
        while (CURLMsg* msg = curl_multi_info_read(multi, &msgs)) {
            if (msg->msg != CURLMSG_DONE) continue;
            CURL* eh = msg->easy_handle;
            SegJob* j = nullptr;
            curl_easy_getinfo(eh, CURLINFO_PRIVATE, &j);
            long code = 0;
            curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &code);
            CURLcode rc = msg->data.result;
            curl_multi_remove_handle(multi, eh);
            handle_pool.push_back(eh);
            --active_cnt;
            if (!j) continue;
            j->easy = nullptr;

            if (rc == CURLE_OK && code == 200 && !j->range_str.empty()) {
                // Range not honoured: cut our slice out of the full body
                const size_t off = static_cast<size_t>(j->seg->byte_offset);
                const size_t len = static_cast<size_t>(j->seg->byte_length);
                if (j->buf.size() >= off + len) {
                    j->buf.erase(0, off);
                    j->buf.resize(len);
                } else {
                    j->buf.clear();
                }
            }

            if (rc == CURLE_OK && code >= 200 && code < 300 && !j->buf.empty()) {
                if (j->seg->key_method == "aes-128") {
                    uint8_t iv[16] = {};
                    if (!j->seg->iv_hex.empty()) {
                        if (!hex_to_bytes16(j->seg->iv_hex, iv)) {
                            err = "Invalid AES-128 IV";
                            failed = true;
                            break;
                        }
                    } else {
                        uint64_t seq = j->seg->media_seq;
                        for (int b = 0; b < 8; ++b) {
                            iv[15 - b] = static_cast<uint8_t>((seq >> (b * 8)) & 0xFF);
                        }
                    }
                    if (!aes128_cbc_decrypt_inplace(j->buf, key_cache[j->seg->key_uri].data(), iv)) {
                        err = "AES-128-CBC segment decryption failed";
                        failed = true;
                        break;
                    }
                }
                std::string final_data = std::move(j->buf);

                size_t sz = final_data.size();
                if (j == &jobs[write_cursor] || reorder_mem_bytes + sz <= kMaxReorderMemBytes) {
                    j->ready_data = std::move(final_data);
                    reorder_mem_bytes += sz;
                    j->spilled = false;
                } else {
                    std::ofstream out(j->part_path, std::ios::binary | std::ios::trunc);
                    if (!out.is_open()) {
                        err = "Cannot write segment file " + j->part_path.string();
                        failed = true;
                        break;
                    }
                    out.write(final_data.data(), static_cast<std::streamsize>(sz));
                    out.close();
                    if (!out) {
                        std::filesystem::remove(j->part_path, ec);
                        err = "Failed writing segment file " + j->part_path.string();
                        failed = true;
                        break;
                    }
                    recycle_buf(std::move(final_data));
                    j->spilled = true;
                }
                j->done = true;
                total_dl_bytes.fetch_add(sz);
                if (!drain_contiguous()) {
                    failed = true;
                    break;
                }
            } else if (j->retries-- > 0) {
                j->retry_at_ms = now_ms() + (250LL << (5 - j->retries));
                waiting.push_back(j);
            } else {
                err = "Segment download failed: " + j->seg->uri;
                failed = true;
                break;
            }
        }
        for (size_t i = 0; i < waiting.size() && !failed;) {
            if (waiting[i]->retry_at_ms > now_ms()) {
                ++i;
                continue;
            }
            SegJob* j = waiting[i];
            waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(i));
            if (attach_seg(*j)) ++active_cnt;
        }
        launch_next();
        if ((active_cnt > 0 || !waiting.empty()) && !failed) {
            // Same wakeup batching as DirectEngine: let packets pile up briefly on slow links
            if (round_bytes > 0 && round_bytes < 64 * 1024) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            round_bytes = 0;
            curl_multi_poll(multi, nullptr, 0, 50, nullptr);
        }
    }

    for (auto& j : jobs) {
        if (j.easy) {
            curl_multi_remove_handle(multi, j.easy);
            curl_easy_cleanup(j.easy);
            j.easy = nullptr;
        }
    }
    for (CURL* e : handle_pool) curl_easy_cleanup(e);
    curl_multi_cleanup(multi);

    if (failed || pause_flag.load() || cancel_flag.load()) {
        if (!cancel_flag.load()) {
            // Spill any in-memory ready out-of-order segments and record cursor for lossless resume
            for (size_t i = write_cursor; i < jobs.size(); ++i) {
                SegJob& j = jobs[i];
                if (j.done && !j.written && !j.spilled && !j.ready_data.empty()) {
                    std::ofstream out(j.part_path, std::ios::binary | std::ios::trunc);
                    if (out.is_open()) {
                        out.write(j.ready_data.data(), static_cast<std::streamsize>(j.ready_data.size()));
                        out.close();
                    }
                }
            }
            ::close(track_guard.fd);
            track_guard.fd = -1;
            std::ofstream cout(cursor_path, std::ios::trunc);
            if (cout.is_open()) cout << write_cursor << " " << track_pos << "\n";
        } else {
            ::close(track_guard.fd);
            track_guard.fd = -1;
        }
        return false;
    }

    if (!drain_contiguous() || write_cursor < jobs.size()) {
        if (err.empty()) err = "Stream download incomplete";
        ::close(track_guard.fd);
        track_guard.fd = -1;
        return false;
    }
    ::close(track_guard.fd);
    track_guard.fd = -1;
    std::filesystem::remove(cursor_path, ec);
    return true;
}

bool StreamEngine::download(const TaskRecord& task,
                            const std::filesystem::path& output_dir,
                            std::atomic<bool>& pause_flag,
                            std::atomic<bool>& cancel_flag,
                            const std::function<void(const DirectProgress&)>& on_progress,
                            std::string& err) {
    ParsedStreamManifest mf;
    if (!resolve_stream(task.source, mf, err)) return false;

    std::error_code ec;
    std::filesystem::create_directories(output_dir, ec);

    // Select tracks
    std::vector<StreamTrack> selected;
    if (!task.selected_files.empty()) {
        std::vector<std::string> labels;
        for (const auto& t : mf.tracks) {
            labels.push_back(t.id + "_" + t.kind + "_" + t.resolution);
        }
        auto sel = parse_file_selection(task.selected_files, labels);
        for (size_t i = 0; i < mf.tracks.size(); ++i) {
            if (sel[i]) selected.push_back(mf.tracks[i]);
        }
    }
    if (selected.empty()) {
        // Default: best video/muxed + matching/best audio
        const StreamTrack* best_vid = nullptr;
        const StreamTrack* best_aud = nullptr;
        for (const auto& t : mf.tracks) {
            if (t.kind == "video" || t.kind == "muxed") {
                if (!best_vid || t.bandwidth >= best_vid->bandwidth) best_vid = &t;
            } else if (t.kind == "audio") {
                if (!best_aud || t.bandwidth >= best_aud->bandwidth) best_aud = &t;
            }
        }
        if (best_vid) selected.push_back(*best_vid);
        if (best_aud && (!best_vid || best_vid->kind == "video")) {
            // Prefer matching audio_group if present
            if (best_vid && !best_vid->audio_group.empty()) {
                for (const auto& t : mf.tracks) {
                    if (t.kind == "audio" && t.audio_group == best_vid->audio_group) {
                        best_aud = &t;
                        break;
                    }
                }
            }
            selected.push_back(*best_aud);
        }
        if (selected.empty() && !mf.tracks.empty()) selected.push_back(mf.tracks.front());
    }

    std::string base_name = !task.output_filename.empty()
                                ? sanitize_name(task.output_filename)
                                : sanitize_name(task.name.empty() ? "stream.mp4" : task.name);
    if (!ends_with_icase(base_name, ".mp4") && !ends_with_icase(base_name, ".mkv")) {
        // Strip .m3u8/.mpd if present
        if (ends_with_icase(base_name, ".m3u8")) base_name.resize(base_name.size() - 5);
        else if (ends_with_icase(base_name, ".mpd")) base_name.resize(base_name.size() - 4);
        base_name += ".mp4";
    }
    std::filesystem::path final_out = output_dir / base_name;
    std::filesystem::path seg_dir = output_dir / (".flowingside_tmp_" + std::to_string(task.id));

    std::atomic<uint64_t> dl_bytes{0};
    std::atomic<bool> monitor_run{true};
    std::thread mon([&] {
        uint64_t prev = 0;
        auto last = std::chrono::steady_clock::now();
        while (monitor_run.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            auto now = std::chrono::steady_clock::now();
            double dt = std::chrono::duration<double>(now - last).count();
            uint64_t cur = dl_bytes.load();
            double spd = (cur >= prev && dt > 0.0) ? (cur - prev) / dt : 0.0;
            prev = cur;
            last = now;
            if (on_progress) {
                DirectProgress dp;
                dp.task_id = task.id;
                dp.status = "downloading";
                dp.total_bytes = 0;
                dp.downloaded_bytes = cur;
                dp.speed_bps = spd;
                dp.eta_seconds = -1;
                dp.final_filename = base_name;
                on_progress(dp);
            }
        }
    });

    std::vector<std::filesystem::path> track_files(selected.size());
    for (size_t i = 0; i < selected.size(); ++i) {
        track_files[i] = seg_dir / ("track_" + std::to_string(i) + ".bin");
    }

    bool ok = true;
    if (selected.size() <= 1) {
        if (!selected.empty()) {
            ok = download_track_segments(task.id, selected[0], track_files[0], seg_dir, pause_flag, cancel_flag, dl_bytes, err);
        }
    } else {
        std::atomic<bool> any_fail{false};
        std::mutex err_mu;
        std::string first_err;
        std::vector<std::thread> t_threads;
        t_threads.reserve(selected.size());
        for (size_t i = 0; i < selected.size(); ++i) {
            t_threads.emplace_back([&, i]() {
                std::string terr;
                if (!download_track_segments(task.id, selected[i], track_files[i], seg_dir,
                                             pause_flag, cancel_flag, dl_bytes, terr)) {
                    any_fail.store(true);
                    std::lock_guard<std::mutex> lk(err_mu);
                    if (first_err.empty()) first_err = std::move(terr);
                }
            });
        }
        for (auto& th : t_threads) {
            if (th.joinable()) th.join();
        }
        if (any_fail.load()) {
            ok = false;
            err = std::move(first_err);
        }
    }

    monitor_run.store(false);
    if (mon.joinable()) mon.join();
    if (!ok) {
        if (cancel_flag.load()) {
            std::filesystem::remove_all(seg_dir, ec);
        }
        return false;
    }

    // Lossless remux using /usr/bin/ffmpeg -c copy
    std::vector<std::string> ff_args = {"-hide_banner", "-loglevel", "error", "-y"};
    for (const auto& tf : track_files) {
        ff_args.push_back("-analyzeduration");
        ff_args.push_back("10000000");
        ff_args.push_back("-probesize");
        ff_args.push_back("10000000");
        ff_args.push_back("-i");
        ff_args.push_back(tf.string());
    }
    ff_args.push_back("-c");
    ff_args.push_back("copy");
    if (track_files.size() == 1 && mf.type == "hls") {
        // Handle ADTS AAC inside MPEG-TS cleanly when muxing to MP4
        ff_args.push_back("-movflags");
        ff_args.push_back("+faststart");
    }
    ff_args.push_back(final_out.string());

    if (!run_ffmpeg_remux(ff_args, err)) {
        std::filesystem::remove(final_out, ec);
        return false;
    }

    std::filesystem::remove_all(seg_dir, ec);
    uint64_t final_size = std::filesystem::file_size(final_out, ec);
    if (on_progress) {
        DirectProgress dp;
        dp.task_id = task.id;
        dp.status = "completed";
        dp.total_bytes = final_size;
        dp.downloaded_bytes = final_size;
        dp.speed_bps = 0.0;
        dp.eta_seconds = 0;
        dp.final_filename = base_name;
        on_progress(dp);
    }
    return true;
}

}  // namespace fs_app
