#pragma once

#include "cache_db.hpp"
#include "json.hpp"
#include "sftp_engine.hpp"  // for DirectProgress

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace fs_app {

struct YtDlpProgressLine {
    std::string status;  // downloading, finished, etc.
    uint64_t downloaded_bytes = 0;
    uint64_t total_bytes = 0;
    double speed_bps = 0.0;
    int64_t eta_seconds = -1;
    std::string title;
};

// Pure helpers (unit-tested directly)
bool parse_ytdlp_progress_line(std::string_view line, YtDlpProgressLine& out);
bool should_try_ytdlp_fallback(const std::string& url, const Json& direct_probe);

class YtDlpEngine {
public:
    explicit YtDlpEngine(CacheDB& db);

    static std::string find_binary();
    static bool is_available();

    Json probe(const std::string& source, bool force_live = false);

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
