#pragma once

#include "json.hpp"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace fs_app {

struct TaskRecord {
    int64_t id = 0;
    std::string type;             // direct, sftp, torrent, stream, shutdown
    std::string source;
    std::string name;
    std::string location;         // base directory (explicit --location or caller_cwd)
    std::string caller_cwd;
    std::string output_filename;  // optional for single-file downloads
    std::string selected_files;   // --files spec string
    std::string status = "queued";  // queued, scheduled, downloading, probing, paused, completed, failed, cancelled
    int64_t created_at = 0;
    int64_t scheduled_at = 0;
    int64_t started_at = 0;
    int64_t finished_at = 0;
    uint64_t total_bytes = 0;
    uint64_t downloaded_bytes = 0;
    uint64_t uploaded_bytes = 0;
    double speed_bps = 0.0;
    int64_t eta_seconds = -1;     // -1 = unknown
    std::string error_msg;
    std::string meta_json = "{}";
};

struct TorrentMetaRecord {
    std::string info_hash_v1;
    std::string info_hash_v2;
    std::string source_key;
    std::string name;
    std::string version;  // v1, v2, hybrid
    uint64_t total_size = 0;
    int64_t piece_length = 0;
    int64_t num_pieces = 0;
    bool is_private = false;
    std::string files_json = "[]";
    std::string trackers_json = "[]";
    std::string web_seeds_json = "[]";
    std::string magnet_uri;
    std::vector<uint8_t> raw_torrent;
    std::vector<uint8_t> resume_data;
    int64_t updated_at = 0;
};

struct PeerRecord {
    std::string info_hash;
    std::string ip;
    int port = 0;
    std::string source;
    std::string client;
    double avg_speed_bps = 0.0;
    int success_count = 0;
    int fail_count = 0;
    int64_t last_seen = 0;
};

struct TrackerRecord {
    std::string url;
    std::string protocol;
    std::string source_list;
    int latency_ms = 0;
    int peers_returned = 0;
    int seeders = 0;
    int leechers = 0;
    int consecutive_failures = 0;
    double score = 50.0;
    int64_t last_announce_at = 0;
    int64_t last_success_at = 0;
};

struct UrlMetaRecord {
    std::string url;
    std::string final_url;
    std::string protocol;
    int status_code = 0;
    int64_t content_length = -1;
    std::string content_type;
    bool accept_ranges = false;
    std::string etag;
    std::string last_modified;
    std::string filename;
    std::string http_version;
    std::string server_header;
    std::string resolved_ips;
    double rtt_ms = 0.0;
    std::string headers_json = "{}";
    int64_t probed_at = 0;
};

struct HostCapabilityRecord {
    std::string host;
    int port = 0;
    std::string resolved_ips;
    double rtt_ms = 0.0;
    bool supports_h3 = false;
    bool supports_h2 = false;
    bool supports_range = false;
    int optimal_connections = 8;
    double max_observed_bps = 0.0;
    std::string alt_svc;
    int64_t updated_at = 0;
};

struct SegmentRecord {
    int64_t task_id = 0;
    int seg_idx = 0;
    std::string uri;
    uint64_t start_byte = 0;
    uint64_t pos_byte = 0;
    uint64_t end_byte = 0;
    std::string status = "active";  // active, done
    int64_t updated_at = 0;
};

struct SlskPeerRecord {
    std::string username;
    std::string ip;
    int port = 0;
    double reported_bps = 0.0;
    double observed_bps = 0.0;
    int success_count = 0;
    int fail_count = 0;
    int denied_count = 0;
    int64_t last_seen = 0;
};

class CacheDB {
public:
    explicit CacheDB(const std::filesystem::path& db_path);
    ~CacheDB();

    CacheDB(const CacheDB&) = delete;
    CacheDB& operator=(const CacheDB&) = delete;

    // Tasks
    int64_t create_task(const TaskRecord& t);
    bool update_task(const TaskRecord& t);
    bool update_task_progress(int64_t id, const std::string& status, uint64_t total_bytes,
                              uint64_t downloaded_bytes, uint64_t uploaded_bytes,
                              double speed_bps, int64_t eta_seconds,
                              const std::string& error_msg = "");
    std::optional<TaskRecord> get_task(int64_t id);
    std::vector<TaskRecord> list_tasks();
    bool delete_task(int64_t id);

    // KV state (dht_session_params, listen_port, etc.)
    void set_kv(const std::string& key, const std::vector<uint8_t>& val);
    std::optional<std::vector<uint8_t>> get_kv(const std::string& key);

    // Torrent metadata & resume cache
    void upsert_torrent_meta(const TorrentMetaRecord& rec);
    void update_torrent_resume_data(const std::string& info_hash, const std::vector<uint8_t>& resume_data);
    std::optional<TorrentMetaRecord> find_torrent_meta_by_hash(const std::string& info_hash);
    std::optional<TorrentMetaRecord> find_torrent_meta_by_source(const std::string& source_key);

    // Peers cache
    void upsert_peer(const PeerRecord& peer);
    void upsert_peers_batch(const std::vector<PeerRecord>& peers);
    std::vector<PeerRecord> get_peers_for_hash(const std::string& info_hash, size_t limit = 100);

    // Trackers & lists
    void upsert_trackers_batch(const std::vector<TrackerRecord>& trackers);
    void record_tracker_result(const std::string& url, bool ok, int latency_ms, int peers);
    std::vector<TrackerRecord> get_best_trackers(size_t limit = 80);
    void set_tracker_list_meta(const std::string& list_url, const std::string& etag,
                               const std::string& last_modified, int count);
    std::optional<std::pair<std::string, std::string>> get_tracker_list_validators(const std::string& list_url, int64_t& last_fetched_at);

    // URL & host capability cache
    void upsert_url_meta(const UrlMetaRecord& rec);
    std::optional<UrlMetaRecord> get_url_meta(const std::string& url);
    void upsert_host_capability(const HostCapabilityRecord& rec);
    std::optional<HostCapabilityRecord> get_host_capability(const std::string& host, int port);

    // Stream metadata cache
    void upsert_stream_meta(const std::string& url, const std::string& stream_type,
                            double duration_sec, const std::string& variants_json);
    std::optional<Json> get_stream_meta(const std::string& url);

    // yt-dlp metadata cache
    void upsert_ytdlp_meta(const std::string& source, const std::string& meta_json);
    std::optional<Json> get_ytdlp_meta(const std::string& source);

    // Soulseek peers, search, and user share caches
    void upsert_slsk_peer(const SlskPeerRecord& peer);
    void upsert_slsk_peers_batch(const std::vector<SlskPeerRecord>& peers);
    void record_slsk_transfer_result(const std::string& username, bool ok, bool denied, double observed_bps);
    std::optional<SlskPeerRecord> get_slsk_peer(const std::string& username);
    void upsert_slsk_search_cache(const std::string& query, const std::string& results_json);
    std::optional<Json> get_slsk_search_cache(const std::string& query);
    void upsert_slsk_user_shares(const std::string& username, const std::string& files_json);
    std::optional<Json> get_slsk_user_shares(const std::string& username);

    // Segment progress
    void replace_segments(int64_t task_id, const std::vector<SegmentRecord>& segs);
    std::vector<SegmentRecord> get_segments(int64_t task_id);
    void clear_segments(int64_t task_id);

    // Auto-download deduplication
    bool is_rss_seen(const std::string& feed_url, const std::string& guid);
    void mark_rss_seen(const std::string& feed_url, const std::string& guid,
                       const std::string& title, const std::string& link, int64_t task_id);
    bool is_watch_seen(const std::string& path, int64_t mtime, int64_t size);
    void mark_watch_seen(const std::string& path, int64_t mtime, int64_t size, int64_t task_id);

    Json get_cache_stats();

private:
    sqlite3* db_ = nullptr;
    std::mutex mu_;
    std::unordered_map<const char*, sqlite3_stmt*> stmt_cache_;

    void init_schema();
    void exec_sql(const char* sql);
    sqlite3_stmt* cached_stmt(const char* sql);
};

// Sort tasks from soonest-to-finish to longest-wait-to-finish (TASK.md requirement)
void sort_tasks_by_eta(std::vector<TaskRecord>& tasks, int64_t now_ts);

}  // namespace fs_app
