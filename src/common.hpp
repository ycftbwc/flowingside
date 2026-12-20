#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fs_app {

// Time helpers
int64_t now_unix();
int64_t now_ms();

// Duration parsing & formatting ("24h", "1w", "30m", "3600", "0", "finish")
std::optional<int64_t> parse_duration_seconds(std::string_view s);
std::string format_duration(int64_t seconds);
std::string format_bytes(uint64_t bytes);
std::string format_speed(double bps);

// Directory paths (respects FLOWINGSIDE_HOME override, else XDG dirs)
std::filesystem::path config_dir();
std::filesystem::path cache_dir();
std::filesystem::path state_dir();
std::filesystem::path runtime_dir();
void ensure_app_dirs();

// Naming, path safety, and file selection
std::string sanitize_name(std::string_view name);
std::string derive_name_from_source(std::string_view source);
std::filesystem::path resolve_base_dir(
    const std::optional<std::string>& location_opt,
    const std::string& caller_cwd);
std::filesystem::path resolve_download_dir(
    const std::optional<std::string>& location_opt,
    const std::string& caller_cwd,
    const std::string& source_default_name);

bool glob_match(std::string_view pattern, std::string_view text);
std::vector<bool> parse_file_selection(
    std::string_view spec,
    const std::vector<std::string>& file_paths);

// System hardware detection
bool detect_storage_is_rotational(const std::filesystem::path& path);
uint64_t total_ram_bytes();
uint64_t available_ram_bytes();
int cpu_count();

// String / encoding / crypto helpers
std::string trim(std::string_view s);
std::string to_lower(std::string_view s);
bool starts_with_icase(std::string_view s, std::string_view prefix);
bool ends_with_icase(std::string_view s, std::string_view suffix);
std::string url_decode(std::string_view s);
std::string url_encode_path(std::string_view s);
std::string base64_decode(std::string_view s);
std::string md5_hex(std::string_view data);
std::string sha256_hex(std::string_view data);
std::string resolve_relative_url(std::string_view base_url, std::string_view ref);
std::string extract_url_host(std::string_view url);
std::string extract_url_scheme(std::string_view url);

// Source type classification
enum class SourceKind {
    TorrentFile,
    TorrentUrl,
    Magnet,
    Sftp,
    Stream,     // .m3u8 / .mpd
    YtDlp,      // media platforms, ytdlp: prefix, search queries, rtmp/rtsp/mms
    Soulseek,   // slsk://, slsk:, slsksearch:, slskalbum:
    DirectUrl,  // http / https / ftp / ftps
};
std::string strip_ytdlp_prefix(std::string_view source);
bool is_ytdlp_search_source(std::string_view source);
bool is_known_ytdlp_host(std::string_view host);
SourceKind classify_source(std::string_view source);

// POSIX socket & file helpers (Linux + BSD portable)
void set_cloexec(int fd);
void set_nonblock(int fd);
void set_nonblock_cloexec(int fd);
void tune_tcp_socket(int fd, int rcvbuf_bytes = 0, int sndbuf_bytes = 0);
ssize_t safe_send(int fd, const void* data, size_t len);
bool preallocate_file(int fd, uint64_t size, bool keep_size = false);
bool parse_http_header_line(std::string_view line, std::string& out_key_lower, std::string& out_val);

// Simple thread-safe logger
enum class LogLevel { Debug, Info, Warn, Error };
void init_logger(const std::filesystem::path& log_file, LogLevel min_level = LogLevel::Info);
void log_msg(LogLevel level, std::string_view msg);

inline void log_debug(std::string_view m) { log_msg(LogLevel::Debug, m); }
inline void log_info(std::string_view m) { log_msg(LogLevel::Info, m); }
inline void log_warn(std::string_view m) { log_msg(LogLevel::Warn, m); }
inline void log_error(std::string_view m) { log_msg(LogLevel::Error, m); }

}  // namespace fs_app
