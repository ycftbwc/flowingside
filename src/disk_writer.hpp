#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifdef FLOWINGSIDE_HAVE_URING
struct io_uring;
#endif

namespace fs_app {

class DiskWriter {
public:
    DiskWriter();
    ~DiskWriter();

    DiskWriter(const DiskWriter&) = delete;
    DiskWriter& operator=(const DiskWriter&) = delete;

    // Open or create target file. If total_size > 0, preallocates with fallocate/posix_fallocate/ftruncate.
    bool open(const std::filesystem::path& path, uint64_t total_size, bool truncate_existing, std::string& err);

    // Preallocate / resize if total_size wasn't known at open time
    bool preallocate(uint64_t total_size);

    // Write data at exact file offset (thread-safe, multi-stream coalescing + pooled io_uring / pwrite fallback)
    bool write_at(uint64_t offset, const void* data, size_t len, std::string& err);

    // Flush all coalesced buffers and drain io_uring completions
    bool flush(std::string& err);

    // Flush, fdatasync/fsync, and close
    bool close(std::string& err);

    bool is_open() const { return fd_ >= 0; }
    bool using_io_uring() const { return uring_ok_; }
    const std::filesystem::path& path() const { return path_; }

private:
    static constexpr size_t kCoalesceLimit = 512 * 1024;
    static constexpr size_t kMaxCoalesceSlots = 32;
    static constexpr size_t kMaxInFlight = 64;
    static constexpr int kSubmitBatchThreshold = 8;

    struct CoalesceSlot {
        uint64_t start = 0;
        uint64_t tick = 0;
        std::vector<uint8_t> buf;
        bool active = false;
    };

    struct PendingSlot {
        uint64_t offset = 0;
        std::vector<uint8_t> buf;
        bool in_use = false;
    };

#ifdef FLOWINGSIDE_HAVE_URING
    struct RingDeleter {
        void operator()(io_uring* r) const;
    };
    std::unique_ptr<io_uring, RingDeleter> ring_;
    int in_flight_ = 0;
    int unsubmitted_ = 0;
#endif
    int fd_ = -1;
    std::filesystem::path path_;
    bool uring_ok_ = false;
    uint64_t clock_tick_ = 0;

    std::array<CoalesceSlot, kMaxCoalesceSlots> coal_slots_{};
    std::array<PendingSlot, kMaxInFlight> inflight_slots_{};
    std::vector<std::vector<uint8_t>> free_bufs_;

    std::mutex mu_;

    std::vector<uint8_t> acquire_buf_locked(size_t reserve_hint);
    void release_buf_locked(std::vector<uint8_t>&& buf);
    bool submit_buf_locked(uint64_t offset, std::vector<uint8_t>&& buf, std::string& err);
    bool submit_uring_locked(std::string& err);
    bool drain_cqes_locked(bool wait_all, std::string& err);
    bool flush_slot_locked(CoalesceSlot& slot, std::string& err);
    bool flush_all_coalesce_locked(std::string& err);
    bool pwrite_all_locked(uint64_t offset, const uint8_t* data, size_t len, std::string& err);
    bool drain_overlapping_inflight_locked(uint64_t start, size_t len, std::string& err);
};

}  // namespace fs_app
