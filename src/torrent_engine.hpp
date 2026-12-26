#pragma once

#include "cache_db.hpp"
#include "json.hpp"
#include "tracker_manager.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace fs_app {

enum TorrentDetailFlags : uint32_t {
    kTdSummary  = 0,
    kTdPeers    = 1u << 0,
    kTdTrackers = 1u << 1,
    kTdFiles    = 1u << 2,
    kTdMeta     = 1u << 3,
    kTdAll      = 0xFu,
};

struct TorrentSummary {
    std::string info_hash;
    double upload_speed_bps = 0.0;
    int peers = 0;
    int seeds = 0;
};

struct TorrentStatusUpdate {
    int64_t task_id = 0;
    std::string name;
    std::string status;  // downloading, paused, completed, failed
    uint64_t total_bytes = 0;
    uint64_t downloaded_bytes = 0;
    uint64_t uploaded_bytes = 0;
    double speed_bps = 0.0;
    int64_t eta_seconds = -1;
    int peers = 0;
    int seeds = 0;
    std::string info_hash;
    std::string error_msg;
};

class TorrentEngine {
public:
    using ProgressCallback = std::function<void(const TorrentStatusUpdate&)>;

    TorrentEngine(CacheDB& db, TrackerManager& trackers, ProgressCallback cb);
    ~TorrentEngine();

    TorrentEngine(const TorrentEngine&) = delete;
    TorrentEngine& operator=(const TorrentEngine&) = delete;

    // Start libtorrent session & alert pump thread
    bool start(const std::filesystem::path& probe_storage_path);
    void shutdown();

    // Add / control torrent task
    bool add_task(const TaskRecord& task, std::string& err);
    bool pause_task(int64_t task_id);
    bool resume_task(int64_t task_id);
    bool remove_task(int64_t task_id, bool delete_files);
    bool update_file_selection(int64_t task_id, const std::string& selected_files_spec);
    bool set_file_wanted(int64_t task_id,
                         const std::vector<int>& wanted_indices,
                         const std::vector<int>& unwanted_indices,
                         std::string* out_selected_spec = nullptr);
    bool add_tracker_to_task(int64_t task_id, const std::string& tracker_url);
    bool reannounce_task(int64_t task_id);
    bool verify_task(int64_t task_id);
    std::optional<TorrentSummary> get_task_summary(int64_t task_id) const;
    Json get_task_details(int64_t task_id, const std::string& source_fallback,
                          uint32_t flags = kTdAll) const;

    // Probe metadata for `flowingside info` (uses cache first; fetches magnet metadata if needed)
    Json probe_torrent(const std::string& source, int timeout_ms = 12000);

    // Runtime diagnostics for `flowingside status`
    Json get_status_info() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fs_app
