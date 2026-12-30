#include "disk_writer.hpp"
#include "common.hpp"

#include <fcntl.h>
#ifdef FLOWINGSIDE_HAVE_URING
#include <liburing.h>
#endif
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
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

DiskWriter::RawBuf DiskWriter::acquire_buf_locked(size_t min_size) {
    for (size_t i = free_bufs_.size(); i > 0; --i) {
        if (free_bufs_[i - 1].cap >= min_size) {
            RawBuf b = std::move(free_bufs_[i - 1]);
            if (i != free_bufs_.size()) free_bufs_[i - 1] = std::move(free_bufs_.back());
            free_bufs_.pop_back();
            return b;
        }
    }
    size_t cap = std::max(min_size, kCoalesceLimit);
    return RawBuf{std::make_unique<uint8_t[]>(cap), cap};
}

void DiskWriter::release_buf_locked(RawBuf&& buf) {
    if (buf.ptr && free_bufs_.size() < 48 && buf.cap <= kCoalesceLimit * 2) {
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
        if (w == 0) {
            err = "pwrite wrote nothing";
            return false;
        }
        done += static_cast<size_t>(w);
    }
    return true;
}

bool DiskWriter::pwritev2_all_locked(uint64_t offset, const uint8_t* a, size_t alen,
                                     const uint8_t* b, size_t blen, std::string& err) {
    size_t total = alen + blen;
    size_t done = 0;
    while (done < total) {
        struct iovec iov[2];
        int iovcnt = 0;
        if (done < alen) {
            iov[iovcnt].iov_base = const_cast<uint8_t*>(a + done);
            iov[iovcnt].iov_len = alen - done;
            ++iovcnt;
            if (blen > 0) {
                iov[iovcnt].iov_base = const_cast<uint8_t*>(b);
                iov[iovcnt].iov_len = blen;
                ++iovcnt;
            }
        } else {
            size_t bd = done - alen;
            iov[iovcnt].iov_base = const_cast<uint8_t*>(b + bd);
            iov[iovcnt].iov_len = blen - bd;
            ++iovcnt;
        }
        ssize_t w = ::pwritev(fd_, iov, iovcnt, static_cast<off_t>(offset + done));
        if (w < 0) {
            if (errno == EINTR) continue;
            err = std::string("pwritev failed: ") + std::strerror(errno);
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
        if (::io_uring_register_files(ring_.get(), &fd_, 1) == 0) {
            uring_fixed_file_ = true;
        }
        if (total_size >= 2ULL * 1024 * 1024) {
            fixed_slab_ = std::make_unique<uint8_t[]>(kFixedBufCount * kFixedBufSize);
            std::array<struct iovec, kFixedBufCount> iovs{};
            for (size_t i = 0; i < kFixedBufCount; ++i) {
                iovs[i].iov_base = fixed_slab_.get() + i * kFixedBufSize;
                iovs[i].iov_len = kFixedBufSize;
            }
            if (::io_uring_register_buffers(ring_.get(), iovs.data(), static_cast<unsigned>(kFixedBufCount)) == 0) {
                uring_fixed_bufs_ = true;
                fixed_buf_free_mask_ = 0xFFFFFFFFu;
            } else {
                fixed_slab_.reset();
                uring_fixed_bufs_ = false;
                fixed_buf_free_mask_ = 0;
            }
        }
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
        size_t len = slot.len;
        int fidx = slot.fixed_buf_idx;
        RawBuf data = std::move(slot.buf);
        const uint8_t* ptr = (fidx >= 0) ? (fixed_slab_.get() + static_cast<size_t>(fidx) * kFixedBufSize)
                                         : data.ptr.get();
        slot.in_use = false;
        slot.fixed_buf_idx = -1;
        slot.len = 0;

        bool ok = true;
        if (res < 0) {
            err = std::string("io_uring write failed: ") + std::strerror(-res);
            ok = false;
        } else if (static_cast<size_t>(res) < len) {
            size_t done = static_cast<size_t>(res);
            ok = pwrite_all_locked(off + done, ptr + done, len - done, err);
        }

        if (fidx >= 0) {
            fixed_buf_free_mask_ |= (1u << fidx);
        } else {
            release_buf_locked(std::move(data));
        }
        if (!ok) return false;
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
        uint64_t send = s.offset + s.len;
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

bool DiskWriter::submit_raw_locked(uint64_t offset, const uint8_t* data, size_t len, std::string& err) {
    if (len == 0) return true;
#ifdef FLOWINGSIDE_HAVE_URING
    if (uring_ok_ && ring_) {
        if (!drain_cqes_locked(false, err)) return false;
        while (in_flight_ + unsubmitted_ >= static_cast<int>(kMaxInFlight)) {
            if (!drain_cqes_locked(true, err)) return false;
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
            if (!submit_uring_locked(err)) return false;
            sqe = ::io_uring_get_sqe(ring_.get());
        }
        if (sqe && slot_idx < kMaxInFlight) {
            PendingSlot& ps = inflight_slots_[slot_idx];
            ps.offset = offset;
            ps.len = len;
            ps.in_use = true;
            int target_fd = uring_fixed_file_ ? 0 : fd_;

            if (uring_fixed_bufs_ && len <= kFixedBufSize && fixed_buf_free_mask_ != 0) {
                int fidx = std::countr_zero(fixed_buf_free_mask_);
                fixed_buf_free_mask_ &= ~(1u << fidx);
                uint8_t* dst = fixed_slab_.get() + static_cast<size_t>(fidx) * kFixedBufSize;
                std::memcpy(dst, data, len);
                ps.fixed_buf_idx = fidx;
                ::io_uring_prep_write_fixed(sqe, target_fd, dst, static_cast<unsigned>(len), offset, fidx);
            } else {
                RawBuf buf = acquire_buf_locked(len);
                std::memcpy(buf.ptr.get(), data, len);
                ps.buf = std::move(buf);
                ps.fixed_buf_idx = -1;
                ::io_uring_prep_write(sqe, target_fd, ps.buf.ptr.get(), static_cast<unsigned>(len), offset);
            }
            if (uring_fixed_file_) sqe->flags |= IOSQE_FIXED_FILE;
            ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(static_cast<uintptr_t>(slot_idx + 1)));
            ++unsubmitted_;
            if (unsubmitted_ >= kSubmitBatchThreshold) {
                return submit_uring_locked(err);
            }
            return true;
        }
        if (unsubmitted_ > 0 && !submit_uring_locked(err)) return false;
        if (!drain_cqes_locked(true, err)) return false;
        uring_ok_ = false;
    }
#endif
    return pwrite_all_locked(offset, data, len, err);
}

bool DiskWriter::flush_slot_locked(size_t idx, std::string& err) {
    CoalesceSlot& slot = coal_slots_[idx];
    const uint32_t bit = (1u << idx);
    if ((active_mask_ & bit) == 0 || slot.len == 0) {
        active_mask_ &= ~bit;
        slot.start = 0;
        slot.len = 0;
        return true;
    }
    uint64_t off = slot.start;
    size_t len = slot.len;
    slot.start = 0;
    slot.len = 0;
    active_mask_ &= ~bit;
    if (!uring_ok_) {
        return pwrite_all_locked(off, slot.buf.get(), len, err);
    }
    return submit_raw_locked(off, slot.buf.get(), len, err);
}

bool DiskWriter::flush_all_coalesce_locked(std::string& err) {
    if (active_mask_ == 0) return true;
    std::array<size_t, kMaxCoalesceSlots> active_idx{};
    size_t count = 0;
    uint32_t m = active_mask_;
    while (m != 0) {
        size_t i = static_cast<size_t>(std::countr_zero(m));
        m &= (m - 1);
        active_idx[count++] = i;
    }
    std::sort(active_idx.begin(), active_idx.begin() + static_cast<std::ptrdiff_t>(count),
              [&](size_t a, size_t b) { return coal_slots_[a].start < coal_slots_[b].start; });
    for (size_t i = 0; i < count; ++i) {
        if (!flush_slot_locked(active_idx[i], err)) return false;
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
    if (!io_err_.empty()) {
        err = io_err_;
        return false;
    }
    if (write_at_locked(offset, data, len, err)) return true;
    io_err_ = err.empty() ? "disk write failed" : err;
    return false;
}

bool DiskWriter::write_at_locked(uint64_t offset, const void* data, size_t len, std::string& err) {

    const auto* bytes = static_cast<const uint8_t*>(data);
    const uint64_t end = offset + len;
    ++clock_tick_;

    // 1. Scan only active coalesce slots via bitmask
    size_t append_idx = kMaxCoalesceSlots;
    size_t lru_idx = 0;
    uint64_t lru_tick = UINT64_MAX;

    uint32_t m = active_mask_;
    while (m != 0) {
        size_t i = static_cast<size_t>(std::countr_zero(m));
        m &= (m - 1);
        CoalesceSlot& s = coal_slots_[i];
        if (s.tick < lru_tick) {
            lru_tick = s.tick;
            lru_idx = i;
        }
        uint64_t s_end = s.start + s.len;
        if (s_end == offset) {
            append_idx = i;
        } else if (!(end <= s.start || offset >= s_end)) {
            if (!flush_slot_locked(i, err)) return false;
        }
    }

    const size_t active_cnt = static_cast<size_t>(std::popcount(active_mask_));
    const size_t flush_limit = (active_cnt > 4) ? kMultiStreamFlushLimit : kCoalesceLimit;

    if (append_idx < kMaxCoalesceSlots) {
        CoalesceSlot& s = coal_slots_[append_idx];
        s.tick = clock_tick_;
        if (s.len + len < flush_limit) {
            std::memcpy(s.buf.get() + s.len, bytes, len);
            s.len += len;
            return true;
        }
        if (!uring_ok_) {
            // Single zero-copy scatter-gather pwritev syscall for buffered prefix + incoming tail
            uint64_t off = s.start;
            size_t slen = s.len;
            s.start = 0;
            s.len = 0;
            active_mask_ &= ~(1u << append_idx);
            return pwritev2_all_locked(off, s.buf.get(), slen, bytes, len, err);
        }
        if (s.len + len <= kCoalesceLimit) {
            std::memcpy(s.buf.get() + s.len, bytes, len);
            s.len += len;
            return flush_slot_locked(append_idx, err);
        }
        if (!flush_slot_locked(append_idx, err)) return false;
    }

    if (!drain_overlapping_inflight_locked(offset, len, err)) return false;

    // 2. Large writes bypass coalescing completely (zero-copy pwrite when !uring_ok_)
    if (len >= flush_limit) {
        return submit_raw_locked(offset, bytes, len, err);
    }

    // 3. Buffer into a free slot (O(1) countr_zero) or evict LRU slot
    size_t target = (active_mask_ != 0xFFFFFFFFu)
                        ? static_cast<size_t>(std::countr_zero(~active_mask_))
                        : lru_idx;
    if ((active_mask_ & (1u << target)) != 0) {
        if (!flush_slot_locked(target, err)) return false;
    }
    CoalesceSlot& s = coal_slots_[target];
    if (!s.buf) s.buf = std::make_unique<uint8_t[]>(kCoalesceLimit);
    std::memcpy(s.buf.get(), bytes, len);
    s.start = offset;
    s.len = len;
    s.tick = clock_tick_;
    active_mask_ |= (1u << target);
    return true;
}

bool DiskWriter::flush_locked(std::string& err) {
    if (!io_err_.empty()) {
        err = io_err_;
        return false;
    }
    if (flush_all_coalesce_locked(err) && drain_cqes_locked(true, err)) return true;
    io_err_ = err.empty() ? "disk write failed" : err;
    return false;
}

bool DiskWriter::flush(std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return true;
    return flush_locked(err);
}

namespace {
bool sync_fd(int fd) {
#if defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__)
    return ::fdatasync(fd) == 0;
#else
    return ::fsync(fd) == 0;
#endif
}
}  // namespace

bool DiskWriter::sync(std::string& err) {
    int fd = -1;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (fd_ < 0) return true;
        if (!flush_locked(err)) return false;
        fd = ::fcntl(fd_, F_DUPFD_CLOEXEC, 0);  // stays valid even if close() runs meanwhile
    }
    if (fd < 0) {
        err = std::string("dup failed: ") + std::strerror(errno);
        return false;
    }
    bool ok = sync_fd(fd);
    if (!ok) err = std::string("fdatasync failed: ") + std::strerror(errno);
    ::close(fd);
    if (!ok) {
        std::lock_guard<std::mutex> lk(mu_);
        if (io_err_.empty()) io_err_ = err;
    }
    return ok;
}

bool DiskWriter::close(std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return true;
    bool ok = flush_locked(err);
#ifdef FLOWINGSIDE_HAVE_URING
    if (ring_) {
        if (uring_fixed_bufs_) {
            ::io_uring_unregister_buffers(ring_.get());
            uring_fixed_bufs_ = false;
            fixed_buf_free_mask_ = 0;
        }
        if (uring_fixed_file_) {
            ::io_uring_unregister_files(ring_.get());
            uring_fixed_file_ = false;
        }
        ::io_uring_queue_exit(ring_.get());
        ring_.reset();
    }
    fixed_slab_.reset();
    in_flight_ = 0;
    unsubmitted_ = 0;
#endif
    uring_ok_ = false;
    if (ok && !sync_fd(fd_)) {
        err = std::string("fdatasync failed: ") + std::strerror(errno);
        ok = false;
    }
    ::close(fd_);
    fd_ = -1;
    active_mask_ = 0;
    io_err_.clear();
    free_bufs_.clear();
    return ok;
}

}  // namespace fs_app
