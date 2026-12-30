#pragma once

#include "cache_db.hpp"

#include <atomic>
#include <string>
#include <vector>

namespace fs_app {

class TrackerManager {
public:
    explicit TrackerManager(CacheDB& db);

    // Exact 3 tracker list URLs specified in TASK.md
    static const std::vector<std::string>& builtin_list_urls();

    // Sync lists concurrently using curl_multi + ETag/Last-Modified if stale (> 6h) or forced
    int sync_lists(bool force = false);

    // Makes a running sync_lists() return early (daemon shutdown)
    void cancel_sync() { cancelled_.store(true); }

    // Best healthy trackers ranked by score
    std::vector<std::string> get_best_trackers(size_t limit = 80);

    // Record announce feedback
    void record_success(const std::string& url, int latency_ms, int peers);
    void record_failure(const std::string& url);

    int64_t last_sync_unix() const { return last_sync_ts_.load(); }

private:
    CacheDB& db_;
    std::atomic<int64_t> last_sync_ts_{0};
    std::atomic<bool> cancelled_{false};
};

}  // namespace fs_app
