#include "common.hpp"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/sysmacros.h>
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

namespace fs_app {

namespace {
std::mutex g_log_mu;
std::ofstream g_log_stream;
LogLevel g_min_level = LogLevel::Info;

inline constexpr char kHexLower[] = "0123456789abcdef";
inline constexpr char kHexUpper[] = "0123456789ABCDEF";

inline bool ascii_isspace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

inline unsigned char ascii_tolower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

inline bool ascii_isalnum(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

inline int hex_digit_val(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

struct MdCtxGuard {
    EVP_MD_CTX* ctx = nullptr;
    MdCtxGuard() : ctx(EVP_MD_CTX_new()) {}
    ~MdCtxGuard() {
        if (ctx) EVP_MD_CTX_free(ctx);
    }
};

inline void append_i64(std::string& out, int64_t v) {
    char buf[32];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) out.append(buf, static_cast<size_t>(ptr - buf));
}

std::filesystem::path env_path(const char* name) {
    if (const char* v = std::getenv(name); v && *v) {
        return std::filesystem::path(v);
    }
    return {};
}

std::filesystem::path home_path() {
    if (const char* h = std::getenv("HOME"); h && *h) {
        return std::filesystem::path(h);
    }
    return std::filesystem::current_path();
}
}  // namespace

int64_t now_unix() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::optional<int64_t> parse_duration_seconds(std::string_view s) {
    std::string t = to_lower(trim(s));
    if (t.empty()) return std::nullopt;
    if (t == "0" || t == "finish" || t == "now" || t == "onfinish") return 0;

    // Pure integer -> seconds
    bool all_digits = std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c); });
    if (all_digits) {
        try {
            return std::stoll(t);
        } catch (...) {
            return std::nullopt;
        }
    }

    int64_t total = 0;
    size_t i = 0;
    while (i < t.size()) {
        if (!std::isdigit(static_cast<unsigned char>(t[i]))) return std::nullopt;
        size_t j = i;
        while (j < t.size() && std::isdigit(static_cast<unsigned char>(t[j]))) ++j;
        int64_t num = 0;
        try {
            num = std::stoll(t.substr(i, j - i));
        } catch (...) {
            return std::nullopt;
        }
        if (j >= t.size()) return std::nullopt;
        char unit = t[j];
        int64_t mult = 0;
        switch (unit) {
            case 's': mult = 1; break;
            case 'm': mult = 60; break;
            case 'h': mult = 3600; break;
            case 'd': mult = 86400; break;
            case 'w': mult = 7 * 86400; break;
            default: return std::nullopt;
        }
        if (num > (INT64_MAX - total) / mult) return std::nullopt;
        total += num * mult;
        i = j + 1;
    }
    return total;
}

std::string format_duration(int64_t seconds) {
    if (seconds < 0) return "--";
    if (seconds == 0) return "0s";
    int64_t w = seconds / (7 * 86400);
    seconds %= (7 * 86400);
    int64_t d = seconds / 86400;
    seconds %= 86400;
    int64_t h = seconds / 3600;
    seconds %= 3600;
    int64_t m = seconds / 60;
    int64_t s = seconds % 60;
    std::string out;
    out.reserve(24);
    if (w > 0) { append_i64(out, w); out.push_back('w'); }
    if (d > 0) { append_i64(out, d); out.push_back('d'); }
    if (h > 0) { append_i64(out, h); out.push_back('h'); }
    if (m > 0 && w == 0) { append_i64(out, m); out.push_back('m'); }
    if (s > 0 && w == 0 && d == 0 && h == 0) { append_i64(out, s); out.push_back('s'); }
    return out.empty() ? "0s" : out;
}

std::string format_bytes(uint64_t bytes) {
    static const char* const units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    if (bytes < 1024) {
        std::string out;
        out.reserve(24);
        append_i64(out, static_cast<int64_t>(bytes));
        out.append(" B", 2);
        return out;
    }
    double val = static_cast<double>(bytes);
    size_t u = 0;
    while (val >= 1024.0 && u < 4) {
        val /= 1024.0;
        ++u;
    }
    char buf[48];
    int n = std::snprintf(buf, sizeof(buf), val >= 100.0 ? "%.1f %s" : "%.2f %s", val, units[u]);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string("0 B");
}

std::string format_speed(double bps) {
    if (bps <= 0.0) return "0 B/s";
    return format_bytes(static_cast<uint64_t>(bps)) + "/s";
}

std::filesystem::path config_dir() {
    if (auto p = env_path("FLOWINGSIDE_HOME"); !p.empty()) return p / "config";
    if (auto p = env_path("XDG_CONFIG_HOME"); !p.empty()) return p / "flowingside";
    return home_path() / ".config" / "flowingside";
}

std::filesystem::path cache_dir() {
    if (auto p = env_path("FLOWINGSIDE_HOME"); !p.empty()) return p / "cache";
    if (auto p = env_path("XDG_CACHE_HOME"); !p.empty()) return p / "flowingside";
    return home_path() / ".cache" / "flowingside";
}

std::filesystem::path state_dir() {
    if (auto p = env_path("FLOWINGSIDE_HOME"); !p.empty()) return p / "state";
    if (auto p = env_path("XDG_STATE_HOME"); !p.empty()) return p / "flowingside";
    return home_path() / ".local" / "state" / "flowingside";
}

std::filesystem::path runtime_dir() {
    if (auto p = env_path("FLOWINGSIDE_HOME"); !p.empty()) return p / "run";
    if (auto p = env_path("XDG_RUNTIME_DIR"); !p.empty()) return p / "flowingside";
    return state_dir();
}

void ensure_app_dirs() {
    std::error_code ec;
    std::filesystem::create_directories(config_dir(), ec);
    std::filesystem::create_directories(cache_dir(), ec);
    std::filesystem::create_directories(state_dir(), ec);
    std::filesystem::create_directories(runtime_dir(), ec);
}

std::string sanitize_name(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && (out.front() == '.' || out.front() == ' ')) out.erase(out.begin());
    while (!out.empty() && (out.back() == ' ')) out.pop_back();
    if (out.empty() || out == "." || out == "..") return "download";
    if (out.size() > 180) out.resize(180);
    return out;
}

std::string derive_name_from_source(std::string_view source) {
    std::string raw_trim = trim(source);
    if (starts_with_icase(raw_trim, "slsksearch:")) {
        return sanitize_name(trim(raw_trim.substr(11)));
    }
    if (starts_with_icase(raw_trim, "slskalbum:")) {
        return sanitize_name(trim(raw_trim.substr(10)));
    }
    if (starts_with_icase(raw_trim, "slsk:") && !starts_with_icase(raw_trim, "slsk://")) {
        return sanitize_name(trim(raw_trim.substr(5)));
    }
    if (starts_with_icase(raw_trim, "slsk://")) {
        std::string rest = raw_trim.substr(7);
        size_t at = rest.rfind('@');
        if (at != std::string::npos) {
            size_t slash_after_host = rest.find('/', at + 1);
            if (slash_after_host != std::string::npos) rest = rest.substr(slash_after_host + 1);
            else rest.clear();
        }
        if (starts_with_icase(rest, "search/")) return sanitize_name(url_decode(rest.substr(7)));
        if (starts_with_icase(rest, "album/")) return sanitize_name(url_decode(rest.substr(6)));
        while (!rest.empty() && (rest.back() == '/' || rest.back() == '\\')) rest.pop_back();
        size_t sl = rest.find_last_of("/\\");
        std::string last = (sl == std::string::npos) ? rest : rest.substr(sl + 1);
        last = url_decode(last);
        return sanitize_name(last.empty() ? "soulseek_download" : last);
    }

    std::string s = strip_ytdlp_prefix(source);
    if (is_ytdlp_search_source(s)) {
        size_t colon = s.find(':');
        if (colon != std::string::npos && colon + 1 < s.size()) {
            return sanitize_name(trim(s.substr(colon + 1)));
        }
    }
    if (starts_with_icase(s, "magnet:?")) {
        // Look for dn= parameter
        size_t pos = s.find("dn=");
        if (pos != std::string::npos) {
            pos += 3;
            size_t end = s.find('&', pos);
            std::string dn = url_decode(s.substr(pos, end == std::string::npos ? end : end - pos));
            for (char& c : dn) if (c == '+') c = ' ';
            if (!dn.empty()) return sanitize_name(dn);
        }
        // Fallback to infohash prefix
        size_t xt = s.find("xt=");
        if (xt != std::string::npos) {
            size_t end = s.find('&', xt);
            std::string val = s.substr(xt + 3, end == std::string::npos ? end : end - (xt + 3));
            size_t colon = val.rfind(':');
            if (colon != std::string::npos) val = val.substr(colon + 1);
            if (!val.empty()) return sanitize_name("magnet_" + val.substr(0, 16));
        }
        return "magnet_download";
    }

    // Local .torrent file
    std::error_code ec;
    std::filesystem::path p(s);
    if (s.find("://") == std::string::npos) {
        std::string stem = p.stem().string();
        if (!stem.empty()) return sanitize_name(stem);
    }

    // URL: strip query & fragment
    size_t q = s.find_first_of("?#");
    std::string path_part = (q == std::string::npos) ? s : s.substr(0, q);
    while (path_part.size() > 1 && path_part.back() == '/') path_part.pop_back();
    size_t slash = path_part.rfind('/');
    std::string last = (slash == std::string::npos) ? path_part : path_part.substr(slash + 1);
    last = url_decode(last);
    // Avoid using just scheme/host as name
    if (last.empty() || (path_part.find("://") != std::string::npos && slash <= path_part.find("://") + 2)) {
        std::string host = extract_url_host(s);
        return sanitize_name(host.empty() ? "download" : host);
    }
    if (ends_with_icase(last, ".torrent")) {
        last = last.substr(0, last.size() - 8);
    }
    return sanitize_name(last);
}

std::filesystem::path resolve_base_dir(
    const std::optional<std::string>& location_opt,
    const std::string& caller_cwd) {
    std::filesystem::path base = location_opt && !location_opt->empty()
                                     ? std::filesystem::path(*location_opt)
                                     : std::filesystem::path(caller_cwd);
    if (base.is_relative()) {
        base = std::filesystem::path(caller_cwd) / base;
    }
    std::error_code ec;
    base = std::filesystem::weakly_canonical(base, ec);
    if (ec) base = std::filesystem::path(caller_cwd);
    return base;
}

std::filesystem::path resolve_download_dir(
    const std::optional<std::string>& location_opt,
    const std::string& caller_cwd,
    const std::string& source_default_name) {
    return resolve_base_dir(location_opt, caller_cwd) / sanitize_name(source_default_name);
}

bool glob_match(std::string_view pattern, std::string_view text) {
    size_t p = 0, t = 0, star = std::string_view::npos, match = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' ||
            std::tolower(static_cast<unsigned char>(pattern[p])) ==
                std::tolower(static_cast<unsigned char>(text[t])))) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            match = t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++match;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

std::vector<bool> parse_file_selection(
    std::string_view spec,
    const std::vector<std::string>& file_paths) {
    std::vector<bool> selected(file_paths.size(), false);
    std::string trimmed = trim(spec);
    if (trimmed.empty() || trimmed == "*" || trimmed == "all") {
        std::fill(selected.begin(), selected.end(), true);
        return selected;
    }

    struct Rule {
        bool neg = false;
        std::string pat;
    };
    std::vector<Rule> rules;
    std::stringstream ss(trimmed);
    std::string raw_tok;
    while (std::getline(ss, raw_tok, ',')) {
        std::string tok = trim(raw_tok);
        if (tok.empty()) continue;
        bool neg = false;
        if (tok[0] == '!' || tok[0] == '^') {
            neg = true;
            tok = trim(tok.substr(1));
        }
        if (tok.empty()) continue;
        rules.push_back({neg, std::move(tok)});
    }
    if (rules.empty()) {
        std::fill(selected.begin(), selected.end(), true);
        return selected;
    }

    // Exclusion-only specs (e.g. "!*.nfo,!Sample/*") start with all files enabled.
    bool all_negative = std::all_of(rules.begin(), rules.end(), [](const Rule& r) { return r.neg; });
    if (all_negative) {
        std::fill(selected.begin(), selected.end(), true);
    }

    auto is_digits = [](const std::string& x) {
        return !x.empty() && std::all_of(x.begin(), x.end(), [](unsigned char c) { return std::isdigit(c); });
    };

    for (const auto& rule : rules) {
        const std::string& token = rule.pat;
        bool target_val = !rule.neg;

        if (token == "*" || token == "all") {
            std::fill(selected.begin(), selected.end(), target_val);
            continue;
        }

        // Check range "a-b"
        size_t dash = token.find('-');
        if (dash != std::string::npos && dash > 0 && dash + 1 < token.size()) {
            std::string lhs = token.substr(0, dash);
            std::string rhs = token.substr(dash + 1);
            if (is_digits(lhs) && is_digits(rhs)) {
                size_t a = std::stoull(lhs);
                size_t b = std::stoull(rhs);
                if (a > b) std::swap(a, b);
                for (size_t i = a; i <= b && i < selected.size(); ++i) {
                    selected[i] = target_val;
                }
                continue;
            }
        }

        if (is_digits(token)) {
            size_t idx = std::stoull(token);
            if (idx < selected.size()) selected[idx] = target_val;
            continue;
        }

        // Glob / basename / path match
        for (size_t i = 0; i < file_paths.size(); ++i) {
            std::filesystem::path fp(file_paths[i]);
            if (glob_match(token, file_paths[i]) || glob_match(token, fp.filename().string())) {
                selected[i] = target_val;
            }
        }
    }
    return selected;
}

bool detect_storage_is_rotational(const std::filesystem::path& path) {
#if defined(__linux__)
    std::error_code ec;
    std::filesystem::path check = path;
    while (!check.empty() && !std::filesystem::exists(check, ec)) {
        auto parent = check.parent_path();
        if (parent == check) break;
        check = parent;
    }
    struct stat st {};
    if (::stat(check.c_str(), &st) != 0) return true;
    unsigned int maj = major(st.st_dev);
    unsigned int min_d = minor(st.st_dev);
    std::string dev_dir = "/sys/dev/block/" + std::to_string(maj) + ":" + std::to_string(min_d);
    // Check queue/rotational directly or via partition's parent block device
    for (const auto& candidate : {dev_dir + "/queue/rotational", dev_dir + "/../queue/rotational"}) {
        std::ifstream f(candidate);
        if (f.is_open()) {
            int val = 1;
            f >> val;
            return val != 0;
        }
    }
#else
    (void)path;
#endif
    return true;
}

uint64_t total_ram_bytes() {
#if defined(__linux__)
    std::ifstream f("/proc/meminfo");
    std::string key;
    uint64_t kb = 0;
    std::string unit;
    while (f >> key >> kb >> unit) {
        if (key == "MemTotal:") return kb * 1024ULL;
    }
#elif defined(__FreeBSD__)
    uint64_t mem = 0;
    size_t len = sizeof(mem);
    if (::sysctlbyname("hw.physmem", &mem, &len, nullptr, 0) == 0 && mem > 0) {
        return mem;
    }
#elif defined(__OpenBSD__) || defined(__NetBSD__)
    int mib[2] = {CTL_HW, HW_PHYSMEM64};
    uint64_t mem = 0;
    size_t len = sizeof(mem);
    if (::sysctl(mib, 2, &mem, &len, nullptr, 0) == 0 && mem > 0) {
        return mem;
    }
#endif
    return 4ULL * 1024 * 1024 * 1024;
}

uint64_t available_ram_bytes() {
#if defined(__linux__)
    std::ifstream f("/proc/meminfo");
    std::string key;
    uint64_t kb = 0;
    std::string unit;
    while (f >> key >> kb >> unit) {
        if (key == "MemAvailable:") return kb * 1024ULL;
    }
    return 1ULL * 1024 * 1024 * 1024;
#else
    return total_ram_bytes() / 2;
#endif
}

int cpu_count() {
    unsigned n = std::thread::hardware_concurrency();
    return n > 0 ? static_cast<int>(n) : 2;
}

std::string trim(std::string_view s) {
    size_t a = 0;
    while (a < s.size() && ascii_isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && ascii_isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string to_lower(std::string_view s) {
    std::string out;
    out.resize(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = static_cast<char>(ascii_tolower(static_cast<unsigned char>(s[i])));
    }
    return out;
}

bool starts_with_icase(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (ascii_tolower(static_cast<unsigned char>(s[i])) !=
            ascii_tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool ends_with_icase(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (ascii_tolower(static_cast<unsigned char>(s[off + i])) !=
            ascii_tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

std::string url_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_digit_val(static_cast<unsigned char>(s[i + 1]));
            int lo = hex_digit_val(static_cast<unsigned char>(s[i + 2]));
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string url_encode_path(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (ascii_isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            out.push_back(static_cast<char>(c));
        } else {
            char esc[3] = {'%', kHexUpper[(c >> 4) & 0xF], kHexUpper[c & 0xF]};
            out.append(esc, 3);
        }
    }
    return out;
}

std::string base64_decode(std::string_view s) {
    static const int T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    std::string out;
    out.reserve((s.size() * 3) / 4);
    int val = 0, valb = -8;
    for (unsigned char c : s) {
        if (T[c] == -1) continue;
        val = (val << 6) + T[c];
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

std::string md5_hex(std::string_view data) {
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    thread_local MdCtxGuard guard;
    if (!guard.ctx) return "";
    EVP_DigestInit_ex(guard.ctx, EVP_md5(), nullptr);
    EVP_DigestUpdate(guard.ctx, data.data(), data.size());
    EVP_DigestFinal_ex(guard.ctx, hash, &len);

    char hex[EVP_MAX_MD_SIZE * 2];
    for (unsigned int i = 0; i < len; ++i) {
        hex[i * 2] = kHexLower[(hash[i] >> 4) & 0xF];
        hex[i * 2 + 1] = kHexLower[hash[i] & 0xF];
    }
    return std::string(hex, len * 2);
}

std::string sha256_hex(std::string_view data) {
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    thread_local MdCtxGuard guard;
    if (!guard.ctx) return "";
    EVP_DigestInit_ex(guard.ctx, EVP_sha256(), nullptr);
    EVP_DigestUpdate(guard.ctx, data.data(), data.size());
    EVP_DigestFinal_ex(guard.ctx, hash, &len);

    char hex[EVP_MAX_MD_SIZE * 2];
    for (unsigned int i = 0; i < len; ++i) {
        hex[i * 2] = kHexLower[(hash[i] >> 4) & 0xF];
        hex[i * 2 + 1] = kHexLower[hash[i] & 0xF];
    }
    return std::string(hex, len * 2);
}

std::string resolve_relative_url(std::string_view base_url, std::string_view ref) {
    std::string r = trim(ref);
    if (r.empty()) return std::string(base_url);
    if (r.find("://") != std::string::npos) return r;

    size_t scheme_end = base_url.find("://");
    if (scheme_end == std::string_view::npos) return r;
    std::string_view scheme = base_url.substr(0, scheme_end);
    size_t auth_start = scheme_end + 3;
    size_t path_start = base_url.find('/', auth_start);
    std::string_view origin = (path_start == std::string_view::npos)
                                  ? base_url
                                  : base_url.substr(0, path_start);

    if (r.size() >= 2 && r[0] == '/' && r[1] == '/') {
        return std::string(scheme) + ":" + r;
    }
    if (r[0] == '/') {
        return std::string(origin) + r;
    }
    // Relative to directory of base_url
    std::string base_no_q(base_url);
    size_t q = base_no_q.find_first_of("?#");
    if (q != std::string::npos) base_no_q.resize(q);
    size_t last_slash = base_no_q.rfind('/');
    std::string dir = (last_slash == std::string::npos || last_slash < auth_start)
                          ? (std::string(origin) + "/")
                          : base_no_q.substr(0, last_slash + 1);
    std::string combined = dir + r;
    // Normalize /./ and /../ inside path portion
    size_t p_off = combined.find('/', auth_start);
    if (p_off == std::string::npos) return combined;
    std::string p_orig = combined.substr(0, p_off);
    std::string p_rest = combined.substr(p_off);
    std::string q_part;
    size_t rq = p_rest.find_first_of("?#");
    if (rq != std::string::npos) {
        q_part = p_rest.substr(rq);
        p_rest = p_rest.substr(0, rq);
    }
    std::vector<std::string> segs;
    std::stringstream ss(p_rest);
    std::string seg;
    while (std::getline(ss, seg, '/')) {
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") {
            if (!segs.empty()) segs.pop_back();
        } else {
            segs.push_back(seg);
        }
    }
    std::string norm = p_orig;
    for (const auto& sg : segs) norm += "/" + sg;
    if (segs.empty()) norm += "/";
    return norm + q_part;
}

std::string extract_url_host(std::string_view url) {
    size_t pos = url.find("://");
    size_t start = (pos == std::string_view::npos) ? 0 : pos + 3;
    size_t end = url.find('/', start);
    std::string_view auth = (end == std::string_view::npos) ? url.substr(start) : url.substr(start, end - start);
    size_t at = auth.rfind('@');
    if (at != std::string_view::npos) auth = auth.substr(at + 1);
    if (!auth.empty() && auth[0] == '[') {
        size_t close = auth.find(']');
        if (close != std::string_view::npos) return std::string(auth.substr(1, close - 1));
    }
    size_t colon = auth.find(':');
    if (colon != std::string::npos) auth = auth.substr(0, colon);
    return std::string(auth);
}

std::string extract_url_scheme(std::string_view url) {
    size_t pos = url.find("://");
    if (pos == std::string_view::npos) return "";
    return to_lower(url.substr(0, pos));
}

namespace {
bool has_direct_binary_extension(std::string_view path_no_q) {
    static const char* const kExts[] = {
        ".zip", ".tar", ".gz", ".tgz", ".bz2", ".xz", ".zst", ".7z", ".rar",
        ".iso", ".img", ".deb", ".rpm", ".pkg", ".apk", ".exe", ".msi", ".dmg",
        ".bin", ".pdf", ".epub", ".torrent",
    };
    for (const char* ext : kExts) {
        if (ends_with_icase(path_no_q, ext)) return true;
    }
    return false;
}
}  // namespace

std::string strip_ytdlp_prefix(std::string_view source) {
    std::string s = trim(source);
    if (starts_with_icase(s, "ytdlp:")) {
        return trim(s.substr(6));
    }
    return s;
}

bool is_ytdlp_search_source(std::string_view source) {
    std::string s = trim(source);
    if (s.find("://") != std::string::npos) return false;
    size_t colon = s.find(':');
    if (colon == std::string::npos || colon < 6 || colon + 1 >= s.size()) return false;
    std::string pre = to_lower(s.substr(0, colon));
    size_t sp = pre.find("search");
    if (sp == std::string::npos || sp < 1) return false;
    for (size_t i = 0; i < sp; ++i) {
        if (pre[i] < 'a' || pre[i] > 'z') return false;
    }
    std::string suffix = pre.substr(sp + 6);
    if (suffix.empty() || suffix == "all" || suffix == "date") return true;
    auto all_digits = [](std::string_view x) {
        return !x.empty() && std::all_of(x.begin(), x.end(), [](unsigned char c) { return std::isdigit(c); });
    };
    if (all_digits(suffix)) return true;
    if (suffix.starts_with("date") && all_digits(suffix.substr(4))) return true;
    return false;
}

bool is_known_ytdlp_host(std::string_view host) {
    std::string h = to_lower(trim(host));
    if (h.empty()) return false;
    while (!h.empty() && h.back() == '.') h.pop_back();
    static const char* const kDomains[] = {
        "youtube.com", "youtu.be", "twitch.tv", "vimeo.com", "soundcloud.com",
        "tiktok.com", "dailymotion.com", "dai.ly", "bilibili.com", "b23.tv",
        "bandcamp.com", "rumble.com", "odysee.com", "kick.com", "streamable.com",
        "nicovideo.jp", "fb.watch", "v.redd.it", "x.com", "twitter.com",
        "instagram.com", "facebook.com", "ted.com", "loom.com", "mixcloud.com",
        "audiomack.com", "crunchyroll.com", "nebula.tv",
    };
    for (const char* dom : kDomains) {
        std::string_view d(dom);
        if (h == d) return true;
        if (h.size() > d.size() && h[h.size() - d.size() - 1] == '.' &&
            h.compare(h.size() - d.size(), d.size(), d) == 0) {
            return true;
        }
    }
    return false;
}

SourceKind classify_source(std::string_view source) {
    std::string s = trim(source);
    if (starts_with_icase(s, "slsk://") ||
        starts_with_icase(s, "slsksearch:") ||
        starts_with_icase(s, "slskalbum:") ||
        starts_with_icase(s, "slsk:")) {
        return SourceKind::Soulseek;
    }
    if (starts_with_icase(s, "ytdlp:")) return SourceKind::YtDlp;
    if (starts_with_icase(s, "magnet:?")) return SourceKind::Magnet;
    if (starts_with_icase(s, "sftp://")) return SourceKind::Sftp;

    std::string path_no_q = s;
    size_t q = path_no_q.find_first_of("?#");
    if (q != std::string::npos) path_no_q.resize(q);

    if (ends_with_icase(path_no_q, ".torrent")) {
        if (starts_with_icase(s, "http://") || starts_with_icase(s, "https://")) {
            return SourceKind::TorrentUrl;
        }
        return SourceKind::TorrentFile;
    }
    if (ends_with_icase(path_no_q, ".m3u8") || ends_with_icase(path_no_q, ".mpd")) {
        return SourceKind::Stream;
    }
    if (s.find("://") == std::string::npos) {
        std::error_code ec;
        if (std::filesystem::exists(s, ec)) return SourceKind::TorrentFile;
        if (is_ytdlp_search_source(s)) return SourceKind::YtDlp;
        return SourceKind::DirectUrl;
    }

    std::string scheme = extract_url_scheme(s);
    if (scheme != "http" && scheme != "https" && scheme != "ftp" && scheme != "ftps") {
        return SourceKind::YtDlp;
    }
    if ((scheme == "http" || scheme == "https") &&
        !has_direct_binary_extension(path_no_q) &&
        is_known_ytdlp_host(extract_url_host(s))) {
        return SourceKind::YtDlp;
    }
    return SourceKind::DirectUrl;
}

void set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

void set_nonblock(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void set_nonblock_cloexec(int fd) {
    set_nonblock(fd);
    set_cloexec(fd);
}

void tune_tcp_socket(int fd, int rcvbuf_bytes, int sndbuf_bytes) {
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (rcvbuf_bytes > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf_bytes, sizeof(rcvbuf_bytes));
    }
    if (sndbuf_bytes > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf_bytes, sizeof(sndbuf_bytes));
    }
}

ssize_t safe_send(int fd, const void* data, size_t len) {
#ifdef MSG_NOSIGNAL
    return ::send(fd, data, len, MSG_NOSIGNAL);
#else
    return ::send(fd, data, len, 0);
#endif
}

bool preallocate_file(int fd, uint64_t size, bool keep_size) {
    if (fd < 0 || size == 0) return false;
#if defined(__linux__)
    int mode = keep_size ? FALLOC_FL_KEEP_SIZE : 0;
    if (::fallocate(fd, mode, 0, static_cast<off_t>(size)) == 0) return true;
    if (keep_size) return true;
#else
    if (keep_size) return true;
#if defined(__FreeBSD__) || defined(__NetBSD__)
    if (::posix_fallocate(fd, 0, static_cast<off_t>(size)) == 0) return true;
#endif
#endif
    struct stat st {};
    if (::fstat(fd, &st) == 0 && static_cast<uint64_t>(st.st_size) < size) {
        return ::ftruncate(fd, static_cast<off_t>(size)) == 0;
    }
    return true;
}

bool parse_http_header_line(std::string_view line, std::string& out_key_lower, std::string& out_val) {
    size_t colon = line.find(':');
    if (colon == std::string_view::npos) return false;
    size_t ka = 0;
    size_t kb = colon;
    while (ka < kb && ascii_isspace(static_cast<unsigned char>(line[ka]))) ++ka;
    while (kb > ka && ascii_isspace(static_cast<unsigned char>(line[kb - 1]))) --kb;
    if (ka == kb) return false;

    out_key_lower.resize(kb - ka);
    for (size_t i = ka; i < kb; ++i) {
        out_key_lower[i - ka] = static_cast<char>(ascii_tolower(static_cast<unsigned char>(line[i])));
    }

    size_t va = colon + 1;
    size_t vb = line.size();
    while (va < vb && ascii_isspace(static_cast<unsigned char>(line[va]))) ++va;
    while (vb > va && ascii_isspace(static_cast<unsigned char>(line[vb - 1]))) --vb;
    out_val.assign(line.data() + va, vb - va);
    return true;
}

void init_logger(const std::filesystem::path& log_file, LogLevel min_level) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    g_min_level = min_level;
    std::error_code ec;
    std::filesystem::create_directories(log_file.parent_path(), ec);
    g_log_stream.open(log_file, std::ios::app);
}

void log_msg(LogLevel level, std::string_view msg) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    if (static_cast<int>(level) < static_cast<int>(g_min_level)) return;
    if (!g_log_stream.is_open()) return;
    auto t = std::time(nullptr);
    std::tm tm_buf {};
    localtime_r(&t, &tm_buf);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
    const char* tag = "INFO";
    switch (level) {
        case LogLevel::Debug: tag = "DEBUG"; break;
        case LogLevel::Info: tag = "INFO"; break;
        case LogLevel::Warn: tag = "WARN"; break;
        case LogLevel::Error: tag = "ERROR"; break;
    }
    g_log_stream << "[" << ts << "] [" << tag << "] " << msg << "\n";
    g_log_stream.flush();
}

}  // namespace fs_app
