#include "disk_writer.hpp"
#include "common.hpp"

#include <fcntl.h>
#ifdef FLOWINGSIDE_HAVE_URING
#include <liburing.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace fs_app {

DiskWriter::DiskWriter() = default;

#ifdef FLOWINGSIDE_HAVE_URING
void DiskWriter::RingDeleter::operator()(io_uring* r) const {
    delete r;
}
#endif

DiskWriter::~DiskWriter() {
    std::string ignored;
    close(ignored);
}

std::vector<uint8_t> DiskWriter::acquire_buf_locked(size_t reserve_hint) {
    if (!free_bufs_.empty()) {
        std::vector<uint8_t> b = std::move(free_bufs_.back());
        free_bufs_.pop_back();
        b.clear();
        if (b.capacity() < reserve_hint) b.reserve(reserve_hint);
        return b;
    }
    std::vector<uint8_t> b;
    b.reserve(std::max(reserve_hint, kCoalesceLimit));
    return b;
}

void DiskWriter::release_buf_locked(std::vector<uint8_t>&& buf) {
    if (free_bufs_.size() < 48 && buf.capacity() <= kCoalesceLimit * 2) {
        buf.clear();
        free_bufs_.push_back(std::move(buf));
    }
}

bool DiskWriter::pwrite_all_locked(uint64_t offset, const uint8_t* data, size_t len, std::string& err) {
    size_t done = 0;
    while (done < len) {
        ssize_t w = ::pwrite(fd_, data + done, len - done, static_cast<off_t>(offset + done));
        if (w < 0) {
            if (errno == EINTR) continue;
            err = std::string("pwrite failed: ") + std::strerror(errno);
            return false;
        }
        done += static_cast<size_t>(w);
    }
    return true;
}

bool DiskWriter::open(const std::filesystem::path& path, uint64_t total_size, bool truncate_existing, std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ >= 0) {
        err = "DiskWriter already open";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    int flags = O_RDWR | O_CREAT | (truncate_existing ? O_TRUNC : 0);
    fd_ = ::open(path.c_str(), flags, 0644);
    if (fd_ < 0) {
        err = std::string("open failed: ") + std::strerror(errno);
        return false;
    }
    path_ = path;

    if (total_size > 0 && !preallocate_file(fd_, total_size, false)) {
        err = std::string("preallocate failed: ") + std::strerror(errno);
        ::close(fd_);
        fd_ = -1;
        return false;
    }

#ifdef FLOWINGSIDE_HAVE_URING
    ring_.reset(new io_uring());
    if (::io_uring_queue_init(128, ring_.get(), 0) == 0) {
        uring_ok_ = true;
    } else {
        ring_.reset();
        uring_ok_ = false;
    }
    in_flight_ = 0;
    unsubmitted_ = 0;
#else
    uring_ok_ = false;
#endif
    return true;
}

bool DiskWriter::preallocate(uint64_t total_size) {
    std::lock_guard<std::mutex> lk(mu_);
    return preallocate_file(fd_, total_size, true);
}

bool DiskWriter::submit_uring_locked(std::string& err) {
#ifdef FLOWINGSIDE_HAVE_URING
    if (!uring_ok_ || !ring_ || unsubmitted_ <= 0) return true;
    while (unsubmitted_ > 0) {
        int rc = ::io_uring_submit(ring_.get());
        if (rc >= 0) {
            in_flight_ += rc;
            unsubmitted_ -= rc;
            if (rc == 0) break;
        } else if (rc == -EINTR) {
            continue;
        } else {
            err = std::string("io_uring_submit failed: ") + std::strerror(-rc);
            return false;
        }
    }
#else
    (void)err;
#endif
    return true;
}

bool DiskWriter::drain_cqes_locked(bool wait_all, std::string& err) {
#ifdef FLOWINGSIDE_HAVE_URING
    if (!uring_ok_ || !ring_) return true;
    if (wait_all && unsubmitted_ > 0 && !submit_uring_locked(err)) return false;

    while (in_flight_ > 0) {
        struct io_uring_cqe* cqe = nullptr;
        int rc = wait_all ? ::io_uring_wait_cqe(ring_.get(), &cqe)
                          : ::io_uring_peek_cqe(ring_.get(), &cqe);
        if (rc == -EAGAIN) break;
        if (rc < 0) {
            if (rc == -EINTR) continue;
            err = std::string("io_uring_cqe error: ") + std::strerror(-rc);
            return false;
        }
        uintptr_t tag = reinterpret_cast<uintptr_t>(::io_uring_cqe_get_data(cqe));
        int res = cqe->res;
        ::io_uring_cqe_seen(ring_.get(), cqe);
        --in_flight_;

        if (tag == 0 || tag > kMaxInFlight) continue;
        PendingSlot& slot = inflight_slots_[tag - 1];
        if (!slot.in_use) continue;

        uint64_t off = slot.offset;
        std::vector<uint8_t> data = std::move(slot.buf);
        slot.in_use = false;

        if (res < 0) {
            release_buf_locked(std::move(data));
            err = std::string("io_uring write failed: ") + std::strerror(-res);
            return false;
        }
        if (static_cast<size_t>(res) < data.size()) {
            size_t done = static_cast<size_t>(res);
            if (!pwrite_all_locked(off + done, data.data() + done, data.size() - done, err)) {
                release_buf_locked(std::move(data));
                return false;
            }
        }
        release_buf_locked(std::move(data));
    }
#else
    (void)wait_all;
    (void)err;
#endif
    return true;
}

bool DiskWriter::drain_overlapping_inflight_locked(uint64_t start, size_t len, std::string& err) {
#ifdef FLOWINGSIDE_HAVE_URING
    if (!uring_ok_ || !ring_ || (in_flight_ == 0 && unsubmitted_ == 0)) return true;
    uint64_t end = start + len;
    bool overlap = false;
    for (const auto& s : inflight_slots_) {
        if (!s.in_use) continue;
        uint64_t send = s.offset + s.buf.size();
        if (!(end <= s.offset || start >= send)) {
            overlap = true;
            break;
        }
    }
    if (!overlap) return true;
    return drain_cqes_locked(true, err);
#else
    (void)start;
    (void)len;
    (void)err;
    return true;
#endif
}

bool DiskWriter::submit_buf_locked(uint64_t offset, std::vector<uint8_t>&& buf, std::string& err) {
    if (buf.empty()) {
        release_buf_locked(std::move(buf));
        return true;
    }
#ifdef FLOWINGSIDE_HAVE_URING
    if (uring_ok_ && ring_) {
        if (!drain_cqes_locked(false, err)) {
            release_buf_locked(std::move(buf));
            return false;
        }
        while (in_flight_ + unsubmitted_ >= static_cast<int>(kMaxInFlight)) {
            if (!drain_cqes_locked(true, err)) {
                release_buf_locked(std::move(buf));
                return false;
            }
        }

        size_t slot_idx = kMaxInFlight;
        for (size_t i = 0; i < kMaxInFlight; ++i) {
            if (!inflight_slots_[i].in_use) {
                slot_idx = i;
                break;
            }
        }
        struct io_uring_sqe* sqe = (slot_idx < kMaxInFlight) ? ::io_uring_get_sqe(ring_.get()) : nullptr;
        if (!sqe && unsubmitted_ > 0) {
            if (!submit_uring_locked(err)) {
                release_buf_locked(std::move(buf));
                return false;
            }
            sqe = ::io_uring_get_sqe(ring_.get());
        }
        if (sqe && slot_idx < kMaxInFlight) {
            PendingSlot& ps = inflight_slots_[slot_idx];
            ps.offset = offset;
            ps.buf = std::move(buf);
            ps.in_use = true;
            ::io_uring_prep_write(sqe, fd_, ps.buf.data(), static_cast<unsigned>(ps.buf.size()),
                                  ps.offset);
            ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(static_cast<uintptr_t>(slot_idx + 1)));
            ++unsubmitted_;
            if (unsubmitted_ >= kSubmitBatchThreshold) {
                return submit_uring_locked(err);
            }
            return true;
        }
        if (unsubmitted_ > 0 && !submit_uring_locked(err)) {
            release_buf_locked(std::move(buf));
            return false;
        }
        if (!drain_cqes_locked(true, err)) {
            release_buf_locked(std::move(buf));
            return false;
        }
        uring_ok_ = false;
    }
#endif
    bool ok = pwrite_all_locked(offset, buf.data(), buf.size(), err);
    release_buf_locked(std::move(buf));
    return ok;
}

bool DiskWriter::flush_slot_locked(CoalesceSlot& slot, std::string& err) {
    if (!slot.active || slot.buf.empty()) {
        slot.active = false;
        slot.start = 0;
        slot.buf.clear();
        return true;
    }
    uint64_t off = slot.start;
    std::vector<uint8_t> data = std::move(slot.buf);
    slot.active = false;
    slot.start = 0;
    slot.buf = {};
    return submit_buf_locked(off, std::move(data), err);
}

bool DiskWriter::flush_all_coalesce_locked(std::string& err) {
    // Flush in ascending offset order for better sequential disk layout
    std::array<size_t, kMaxCoalesceSlots> active_idx{};
    size_t count = 0;
    for (size_t i = 0; i < kMaxCoalesceSlots; ++i) {
        if (coal_slots_[i].active) active_idx[count++] = i;
    }
    std::sort(active_idx.begin(), active_idx.begin() + static_cast<std::ptrdiff_t>(count),
              [&](size_t a, size_t b) { return coal_slots_[a].start < coal_slots_[b].start; });
    for (size_t i = 0; i < count; ++i) {
        if (!flush_slot_locked(coal_slots_[active_idx[i]], err)) return false;
    }
    return true;
}

bool DiskWriter::write_at(uint64_t offset, const void* data, size_t len, std::string& err) {
    if (len == 0) return true;
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) {
        err = "DiskWriter not open";
        return false;
    }

    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t end = offset + len;
    ++clock_tick_;

    // 1. Check exact append hit & flush any overlapping coalesce slot
    size_t append_idx = kMaxCoalesceSlots;
    size_t free_idx = kMaxCoalesceSlots;
    size_t lru_idx = 0;
    uint64_t lru_tick = UINT64_MAX;

    for (size_t i = 0; i < kMaxCoalesceSlots; ++i) {
        CoalesceSlot& s = coal_slots_[i];
        if (!s.active) {
            if (free_idx == kMaxCoalesceSlots) free_idx = i;
            continue;
        }
        if (s.tick < lru_tick) {
            lru_tick = s.tick;
            lru_idx = i;
        }
        uint64_t s_end = s.start + s.buf.size();
        if (s_end == offset) {
            append_idx = i;
        } else if (!(end <= s.start || offset >= s_end)) {
            if (!flush_slot_locked(s, err)) return false;
            if (free_idx == kMaxCoalesceSlots) free_idx = i;
        }
    }

    if (append_idx < kMaxCoalesceSlots) {
        CoalesceSlot& s = coal_slots_[append_idx];
        s.tick = clock_tick_;
        if (s.buf.size() + len <= kCoalesceLimit) {
            s.buf.insert(s.buf.end(), bytes, bytes + len);
            if (s.buf.size() == kCoalesceLimit) {
                return flush_slot_locked(s, err);
            }
            return true;
        }
        if (!flush_slot_locked(s, err)) return false;
        if (free_idx == kMaxCoalesceSlots) free_idx = append_idx;
    }

    if (!drain_overlapping_inflight_locked(offset, len, err)) return false;

    // 2. Large writes bypass coalescing using a pooled buffer (assign avoids zero-fill)
    if (len >= kCoalesceLimit) {
        std::vector<uint8_t> buf = acquire_buf_locked(len);
        buf.assign(bytes, bytes + len);
        return submit_buf_locked(offset, std::move(buf), err);
    }

    // 3. Buffer into a free slot (or evict LRU slot)
    size_t target = (free_idx < kMaxCoalesceSlots) ? free_idx : lru_idx;
    CoalesceSlot& s = coal_slots_[target];
    if (s.active && !flush_slot_locked(s, err)) return false;
    s.buf = acquire_buf_locked(kCoalesceLimit);
    s.buf.assign(bytes, bytes + len);
    s.start = offset;
    s.tick = clock_tick_;
    s.active = true;
    return true;
}

bool DiskWriter::flush(std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return true;
    if (!flush_all_coalesce_locked(err)) return false;
    return drain_cqes_locked(true, err);
}

bool DiskWriter::close(std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return true;
    bool ok = flush_all_coalesce_locked(err);
    if (ok) ok = drain_cqes_locked(true, err);
#ifdef FLOWINGSIDE_HAVE_URING
    if (ring_) {
        ::io_uring_queue_exit(ring_.get());
        ring_.reset();
    }
    in_flight_ = 0;
    unsubmitted_ = 0;
#endif
    uring_ok_ = false;
    if (ok) {
#if defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__)
        ::fdatasync(fd_);
#else
        ::fsync(fd_);
#endif
    }
    ::close(fd_);
    fd_ = -1;
    free_bufs_.clear();
    return ok;
}

}  // namespace fs_app
