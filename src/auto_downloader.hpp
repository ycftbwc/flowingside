#pragma once

#include "cache_db.hpp"
#include "config.hpp"
#include "direct_engine.hpp"

#include <atomic>
#include <functional>
#include <string>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace fs_app {

class AutoDownloader {
public:
    using EnqueueCallback = std::function<int64_t(const std::string& source, const std::string& output_dir)>;

    AutoDownloader(const Config& cfg, CacheDB& db, DirectEngine& direct, EnqueueCallback enqueue_cb);
    ~AutoDownloader();

    void start();
    void stop();
    bool initial_pass_done() const { return initial_done_.load(); }

private:
    const Config& cfg_;
    CacheDB& db_;
    DirectEngine& direct_;
    EnqueueCallback enqueue_cb_;

    std::atomic<bool> running_{false};
    std::atomic<bool> initial_done_{false};
    std::thread worker_;
    std::mutex stop_mu_;
    std::condition_variable stop_cv_;

    void run_loop();
    void scan_watch_dirs();
    void poll_rss_feeds();
};

}  // namespace fs_app
