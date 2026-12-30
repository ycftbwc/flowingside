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

    // Write data at exact file offset (thread-safe, L2-aware coalescing + zero-copy pwritev / io_uring)
    bool write_at(uint64_t offset, const void* data, size_t len, std::string& err);

    // Flush all coalesced buffers and drain io_uring completions
    bool flush(std::string& err);

    // Flush, then fdatasync without holding the write lock, so writers keep going meanwhile
    bool sync(std::string& err);

    // Flush, fdatasync/fsync, and close
    bool close(std::string& err);

    bool is_open() const { return fd_ >= 0; }
    bool using_io_uring() const { return uring_ok_; }
    const std::filesystem::path& path() const { return path_; }

private:
    static constexpr size_t kCoalesceLimit = 512 * 1024;
    static constexpr size_t kMultiStreamFlushLimit = 128 * 1024;
    static constexpr size_t kMaxCoalesceSlots = 32;
    static constexpr size_t kMaxInFlight = 64;
    static constexpr size_t kFixedBufCount = 32;
    static constexpr size_t kFixedBufSize = 256 * 1024;
    static constexpr int kSubmitBatchThreshold = 8;

    struct RawBuf {
        std::unique_ptr<uint8_t[]> ptr;
        size_t cap = 0;
    };

    struct CoalesceSlot {
        uint64_t start = 0;
        uint64_t tick = 0;
        std::unique_ptr<uint8_t[]> buf;
        size_t len = 0;
    };

    struct PendingSlot {
        uint64_t offset = 0;
        RawBuf buf;
        size_t len = 0;
        int fixed_buf_idx = -1;
        bool in_use = false;
    };

#ifdef FLOWINGSIDE_HAVE_URING
    struct RingDeleter {
        void operator()(io_uring* r) const;
    };
    std::unique_ptr<io_uring, RingDeleter> ring_;
    std::unique_ptr<uint8_t[]> fixed_slab_;
    uint32_t fixed_buf_free_mask_ = 0;
    bool uring_fixed_file_ = false;
    bool uring_fixed_bufs_ = false;
    int in_flight_ = 0;
    int unsubmitted_ = 0;
#endif
    int fd_ = -1;
    std::filesystem::path path_;
    bool uring_ok_ = false;
    uint32_t active_mask_ = 0;
    uint64_t clock_tick_ = 0;

    std::array<CoalesceSlot, kMaxCoalesceSlots> coal_slots_{};
    std::array<PendingSlot, kMaxInFlight> inflight_slots_{};
    std::vector<RawBuf> free_bufs_;

    std::mutex mu_;
    std::string io_err_;  // first write failure; sticky, since the failed bytes are gone

    bool write_at_locked(uint64_t offset, const void* data, size_t len, std::string& err);
    bool flush_locked(std::string& err);
    RawBuf acquire_buf_locked(size_t min_size);
    void release_buf_locked(RawBuf&& buf);
    bool submit_raw_locked(uint64_t offset, const uint8_t* data, size_t len, std::string& err);
    bool submit_uring_locked(std::string& err);
    bool drain_cqes_locked(bool wait_all, std::string& err);
    bool flush_slot_locked(size_t idx, std::string& err);
    bool flush_all_coalesce_locked(std::string& err);
    bool pwrite_all_locked(uint64_t offset, const uint8_t* data, size_t len, std::string& err);
    bool pwritev2_all_locked(uint64_t offset, const uint8_t* a, size_t alen,
                             const uint8_t* b, size_t blen, std::string& err);
    bool drain_overlapping_inflight_locked(uint64_t start, size_t len, std::string& err);
};

}  // namespace fs_app
