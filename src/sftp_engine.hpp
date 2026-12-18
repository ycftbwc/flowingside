#pragma once

#include "cache_db.hpp"
#include "json.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace fs_app {

struct DirectProgress {
    int64_t task_id = 0;
    std::string status;  // probing, downloading, paused, completed, failed, cancelled
    uint64_t total_bytes = 0;
    uint64_t downloaded_bytes = 0;
    double speed_bps = 0.0;
    int64_t eta_seconds = -1;
    std::string final_filename;
    std::string display_name;      // optional: updates task.name (e.g. video/playlist title)
    std::string saved_paths_json;  // optional: JSON object stored in task.meta_json for cleanup
    std::string error_msg;
};

class SftpEngine {
public:
    explicit SftpEngine(CacheDB& db);
    ~SftpEngine();

    Json probe(const std::string& url, bool force_live = false);

    bool download(const TaskRecord& task,
                  const std::filesystem::path& output_dir,
                  std::atomic<bool>& pause_flag,
                  std::atomic<bool>& cancel_flag,
                  const std::function<void(const DirectProgress&)>& on_progress,
                  std::string& err);

private:
    CacheDB& db_;
};

}  // namespace fs_app
