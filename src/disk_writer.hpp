#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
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

    // Open or create target file. If total_size > 0, preallocates with fallocate.
    bool open(const std::filesystem::path& path, uint64_t total_size, bool truncate_existing, std::string& err);

    // Preallocate / resize if total_size wasn't known at open time
    bool preallocate(uint64_t total_size);

    // Write data at exact file offset (thread-safe, coalescing + io_uring / pwrite fallback)
    bool write_at(uint64_t offset, const void* data, size_t len, std::string& err);

    // Flush pending coalesced buffers and drain io_uring completions
    bool flush(std::string& err);

    // Flush, fsync, and close
    bool close(std::string& err);

    bool is_open() const { return fd_ >= 0; }
    bool using_io_uring() const { return uring_ok_; }
    const std::filesystem::path& path() const { return path_; }

private:
    struct PendingBuf {
        std::vector<uint8_t> data;
        uint64_t offset = 0;
    };

#ifdef FLOWINGSIDE_HAVE_URING
    struct RingDeleter {
        void operator()(io_uring* r) const;
    };
    std::unique_ptr<io_uring, RingDeleter> ring_;
    int in_flight_ = 0;
#endif
    int fd_ = -1;
    std::filesystem::path path_;
    bool uring_ok_ = false;
    std::vector<std::unique_ptr<PendingBuf>> inflight_bufs_;

    // Write coalescing buffer
    uint64_t coal_start_ = 0;
    std::vector<uint8_t> coal_buf_;
    static constexpr size_t kCoalesceLimit = 512 * 1024;
    static constexpr int kMaxInFlight = 32;

    std::mutex mu_;

    bool submit_buf_locked(std::unique_ptr<PendingBuf> buf, std::string& err);
    bool drain_cqes_locked(bool wait_all, std::string& err);
    bool flush_coalesce_locked(std::string& err);
};

}  // namespace fs_app
