#pragma once

#include "cache_db.hpp"
#include "disk_writer.hpp"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fs_app {

// Persists resume positions without ever promising bytes that are not on disk yet.
// Order per checkpoint: flush RAM buffers, fdatasync the file, then commit positions. It runs on its
// own thread so a slow disk sync cannot stall the network loop; a request that arrives while one is
// still running is dropped, which makes the interval adapt to the disk.
class SegmentCheckpointer {
public:
    SegmentCheckpointer(CacheDB& db, DiskWriter& writer, int64_t task_id)
        : db_(db), writer_(writer), task_id_(task_id), thread_([this] { run(); }) {}

    ~SegmentCheckpointer() { stop(); }

    SegmentCheckpointer(const SegmentCheckpointer&) = delete;
    SegmentCheckpointer& operator=(const SegmentCheckpointer&) = delete;

    // `recs` must be snapshotted after the matching write_at() calls returned.
    bool submit(std::vector<SegmentRecord> recs) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (busy_ || stop_) return false;
            busy_ = true;
            pending_ = std::move(recs);
        }
        cv_.notify_one();
        return true;
    }

    // Waits for a running checkpoint. Call before closing the writer or saving final positions.
    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_one();
        if (thread_.joinable()) thread_.join();
    }

private:
    void run() {
        std::unique_lock<std::mutex> lk(mu_);
        while (true) {
            cv_.wait(lk, [this] { return stop_ || pending_.has_value(); });
            if (stop_) return;
            std::vector<SegmentRecord> recs = std::move(*pending_);
            pending_.reset();
            lk.unlock();
            try {
                std::string err;
                if (writer_.sync(err)) db_.replace_segments(task_id_, recs);
            } catch (...) {
                // The previous checkpoint stays valid; the next interval retries
            }
            lk.lock();
            busy_ = false;
        }
    }

    CacheDB& db_;
    DiskWriter& writer_;
    int64_t task_id_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::optional<std::vector<SegmentRecord>> pending_;
    bool busy_ = false;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace fs_app
