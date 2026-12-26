#pragma once

#include "cache_db.hpp"
#include "json.hpp"
#include "sftp_engine.hpp"  // for DirectProgress

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fs_app {

class DirectEngine {
public:
    explicit DirectEngine(CacheDB& db);
    ~DirectEngine();

    DirectEngine(const DirectEngine&) = delete;
    DirectEngine& operator=(const DirectEngine&) = delete;

    // Probe HTTP/HTTPS/FTP/FTPS URL (uses url_meta_cache unless force_live=true)
    Json probe(const std::string& url, bool force_live = false);

    // Download using IDM-style dynamic work-stealing segmented curl_multi + DiskWriter
    bool download(const TaskRecord& task,
                  const std::filesystem::path& output_dir,
                  std::atomic<bool>& pause_flag,
                  std::atomic<bool>& cancel_flag,
                  const std::function<void(const DirectProgress&)>& on_progress,
                  std::string& err);

    // Fetch small text/binary document into memory (for manifests, RSS, etc.)
    bool fetch_memory(const std::string& url, std::string& out_body,
                      std::string* out_etag = nullptr, std::string* out_last_mod = nullptr,
                      long* out_status = nullptr, const std::string& if_none_match = "",
                      const std::string& if_modified_since = "", std::string* err = nullptr);

    // Fetch multiple small documents concurrently sharing DNS/TLS/H2 connections
    std::vector<bool> fetch_memory_batch(const std::vector<std::string>& urls,
                                         std::vector<std::string>& out_bodies,
                                         std::string* first_err = nullptr);

    // Apply shared CURLSH*, timeouts, TCP options, H2/H3, and User-Agent to a CURL* handle
    void configure_easy(void* curl_easy, const std::string& url,
                        bool allow_compression = true, bool enable_altsvc = false) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fs_app
