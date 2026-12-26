#pragma once

#include "cache_db.hpp"
#include "config.hpp"
#include "json.hpp"
#include "sftp_engine.hpp"  // for DirectProgress

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fs_app {

// ---- Binary wire packing helpers (little-endian, per SLSKPROTOCOL.md) ----
class SlskWriter {
public:
    void u8(uint8_t v);
    void u16(uint16_t v);
    void u32(uint32_t v);
    void i32(int32_t v);
    void u64(uint64_t v);
    void boolean(bool v);
    void str(std::string_view s);
    void raw(const void* data, size_t len);
    void raw(const std::vector<uint8_t>& bytes);
    // Soulseek IPv4 wire format: 4 bytes in reversed octet order (d, c, b, a for a.b.c.d)
    bool ipv4(std::string_view dotted);

    const std::vector<uint8_t>& bytes() const { return buf_; }
    std::vector<uint8_t> take() { return std::move(buf_); }
    void reserve(size_t n) { buf_.reserve(n); }
    void clear() { buf_.clear(); }

private:
    std::vector<uint8_t> buf_;
};

class SlskReader {
public:
    SlskReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
    explicit SlskReader(const std::vector<uint8_t>& v) : data_(v.data()), size_(v.size()) {}

    size_t remaining() const { return size_ - pos_; }
    bool eof() const { return pos_ >= size_; }

    bool u8(uint8_t& out);
    bool u16(uint16_t& out);
    bool u32(uint32_t& out);
    bool i32(int32_t& out);
    bool u64(uint64_t& out);
    bool boolean(bool& out);
    bool str(std::string& out, size_t max_len = 4 * 1024 * 1024);
    bool ipv4(std::string& out);
    bool skip(size_t n);

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    size_t pos_ = 0;
};

std::vector<uint8_t> slsk_pack_server_msg(uint32_t code, const std::vector<uint8_t>& payload);
std::vector<uint8_t> slsk_pack_peer_init_msg(uint8_t code, const std::vector<uint8_t>& payload);
std::vector<uint8_t> slsk_pack_peer_msg(uint32_t code, const std::vector<uint8_t>& payload);

bool slsk_zlib_compress(const std::vector<uint8_t>& in, std::vector<uint8_t>& out);
bool slsk_zlib_decompress(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out,
                          size_t max_out = 64ULL * 1024 * 1024);

// ---- Protocol data structs ----
struct SlskFileEntry {
    std::string path;   // full path for search results; basename for folder browse entries
    uint64_t size = 0;
    std::string ext;
    uint32_t bitrate = 0;
    uint32_t duration = 0;
    uint32_t vbr = 0;
    uint32_t sample_rate = 0;
    uint32_t bit_depth = 0;
};

struct SlskSearchResponse {
    std::string username;
    uint32_t token = 0;
    std::vector<SlskFileEntry> results;
    bool slots_free = false;
    uint32_t upload_speed = 0;
    uint32_t queue_len = 0;
};

struct SlskSharedFolder {
    std::string folder;
    std::vector<SlskFileEntry> files;
};

bool slsk_parse_search_response(const uint8_t* payload, size_t len, SlskSearchResponse& out);
std::vector<uint8_t> slsk_pack_search_response(const SlskSearchResponse& resp);
bool slsk_parse_shared_file_list(const uint8_t* payload, size_t len, std::vector<SlskSharedFolder>& out);
std::vector<uint8_t> slsk_pack_shared_file_list(const std::vector<SlskSharedFolder>& folders);

// ---- Source syntax parsing ----
struct SlskSourceSpec {
    enum class Kind { Invalid, Search, AlbumSearch, UserBrowse, UserFile };
    Kind kind = Kind::Invalid;
    std::string query;
    std::string target_user;
    std::string remote_path;   // backslash-separated Soulseek path
    std::string server_host;   // optional override
    int server_port = 0;       // optional override
    std::string login_user;    // optional override
    std::string login_pass;    // optional override
};

SlskSourceSpec parse_slsk_source(std::string_view source);
std::string slsk_basename(std::string_view slsk_path);
std::string slsk_dirname(std::string_view slsk_path);
std::string slsk_format_quality(const SlskFileEntry& f);
bool slsk_parse_host_port(std::string_view hp, std::string& host, int& port);

// ---- Multi-source grouping & ranking ----
struct SlskCandidate {
    std::string username;
    std::string remote_path;
    uint64_t size = 0;
    bool slots_free = false;
    uint32_t upload_speed = 0;
    uint32_t queue_len = 0;
    uint32_t bitrate = 0;
    uint32_t sample_rate = 0;
    uint32_t bit_depth = 0;
    uint32_t duration = 0;
    double score = 0.0;
};

struct SlskGroupedFile {
    std::string display_path;
    std::string basename;
    uint64_t size = 0;
    std::string quality_str;
    std::vector<SlskCandidate> candidates;  // sorted highest score first
};

double slsk_score_candidate(const SlskCandidate& c, const std::optional<SlskPeerRecord>& cached);
std::vector<SlskGroupedFile> slsk_group_search_results(
    const std::vector<SlskSearchResponse>& responses,
    const std::function<std::optional<SlskPeerRecord>(const std::string&)>& peer_lookup);
std::vector<SlskGroupedFile> slsk_pick_best_album(
    const std::vector<SlskSearchResponse>& responses,
    const std::function<std::optional<SlskPeerRecord>(const std::string&)>& peer_lookup,
    std::string* out_album_name = nullptr);

// ---- Native multi-source Soulseek Engine ----
class SoulseekEngine {
public:
    SoulseekEngine(CacheDB& db, const Config& cfg);
    ~SoulseekEngine();

    SoulseekEngine(const SoulseekEngine&) = delete;
    SoulseekEngine& operator=(const SoulseekEngine&) = delete;

    Json probe(const std::string& source, bool force_live = false);

    bool download(const TaskRecord& task,
                  const std::filesystem::path& output_dir,
                  std::atomic<bool>& pause_flag,
                  std::atomic<bool>& cancel_flag,
                  const std::function<void(const DirectProgress&)>& on_progress,
                  std::string& err);

    Json status_info() const;
    void shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fs_app
