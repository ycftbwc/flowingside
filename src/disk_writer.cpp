#include "disk_writer.hpp"

#include <fcntl.h>
#ifdef FLOWINGSIDE_HAVE_URING
#include <liburing.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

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

    if (total_size > 0) {
        bool allocated = false;
#if defined(__linux__)
        allocated = (::fallocate(fd_, 0, 0, static_cast<off_t>(total_size)) == 0);
#elif defined(__FreeBSD__) || defined(__NetBSD__)
        allocated = (::posix_fallocate(fd_, 0, static_cast<off_t>(total_size)) == 0);
#endif
        if (!allocated) {
            struct stat st {};
            if (::fstat(fd_, &st) == 0 && static_cast<uint64_t>(st.st_size) < total_size) {
                if (::ftruncate(fd_, static_cast<off_t>(total_size)) != 0) {
                    err = std::string("ftruncate failed: ") + std::strerror(errno);
                    ::close(fd_);
                    fd_ = -1;
                    return false;
                }
            }
        }
    }

#ifdef FLOWINGSIDE_HAVE_URING
    ring_.reset(new io_uring());
    if (::io_uring_queue_init(64, ring_.get(), 0) == 0) {
        uring_ok_ = true;
    } else {
        ring_.reset();
        uring_ok_ = false;
    }
#else
    uring_ok_ = false;
#endif
    return true;
}

bool DiskWriter::preallocate(uint64_t total_size) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0 || total_size == 0) return false;
#if defined(__linux__)
    if (::fallocate(fd_, FALLOC_FL_KEEP_SIZE, 0, static_cast<off_t>(total_size)) == 0) return true;
#elif defined(__FreeBSD__) || defined(__NetBSD__)
    if (::posix_fallocate(fd_, 0, static_cast<off_t>(total_size)) == 0) return true;
#endif
    struct stat st {};
    if (::fstat(fd_, &st) == 0 && static_cast<uint64_t>(st.st_size) < total_size) {
        return ::ftruncate(fd_, static_cast<off_t>(total_size)) == 0;
    }
    return true;
}

bool DiskWriter::drain_cqes_locked(bool wait_all, std::string& err) {
#ifdef FLOWINGSIDE_HAVE_URING
    if (!uring_ok_ || !ring_) return true;
    while (in_flight_ > 0) {
        struct io_uring_cqe* cqe = nullptr;
        int rc = wait_all ? ::io_uring_wait_cqe(ring_.get(), &cqe)
                          : ::io_uring_peek_cqe(ring_.get(), &cqe);
        if (rc == -EAGAIN) break;
        if (rc < 0) {
            err = std::string("io_uring_cqe error: ") + std::strerror(-rc);
            return false;
        }
        auto* raw_ptr = static_cast<PendingBuf*>(::io_uring_cqe_get_data(cqe));
        int res = cqe->res;
        ::io_uring_cqe_seen(ring_.get(), cqe);
        --in_flight_;

        std::unique_ptr<PendingBuf> owned;
        for (auto it = inflight_bufs_.begin(); it != inflight_bufs_.end(); ++it) {
            if (it->get() == raw_ptr) {
                owned = std::move(*it);
                inflight_bufs_.erase(it);
                break;
            }
        }
        if (res < 0) {
            err = std::string("io_uring write failed: ") + std::strerror(-res);
            return false;
        }
        if (owned && static_cast<size_t>(res) < owned->data.size()) {
            size_t done = static_cast<size_t>(res);
            while (done < owned->data.size()) {
                ssize_t w = ::pwrite(fd_, owned->data.data() + done, owned->data.size() - done,
                                     static_cast<off_t>(owned->offset + done));
                if (w < 0) {
                    if (errno == EINTR) continue;
                    err = std::string("pwrite remainder failed: ") + std::strerror(errno);
                    return false;
                }
                done += static_cast<size_t>(w);
            }
        }
    }
#else
    (void)wait_all;
    (void)err;
#endif
    return true;
}

bool DiskWriter::submit_buf_locked(std::unique_ptr<PendingBuf> buf, std::string& err) {
    if (!buf || buf->data.empty()) return true;
#ifdef FLOWINGSIDE_HAVE_URING
    if (uring_ok_ && ring_) {
        if (!drain_cqes_locked(false, err)) return false;
        while (in_flight_ >= kMaxInFlight) {
            if (!drain_cqes_locked(true, err)) return false;
        }

        struct io_uring_sqe* sqe = ::io_uring_get_sqe(ring_.get());
        if (!sqe) {
            ::io_uring_submit(ring_.get());
            if (!drain_cqes_locked(true, err)) return false;
            sqe = ::io_uring_get_sqe(ring_.get());
        }
        if (sqe) {
            PendingBuf* raw = buf.get();
            ::io_uring_prep_write(sqe, fd_, raw->data.data(), static_cast<unsigned>(raw->data.size()),
                                  raw->offset);
            ::io_uring_sqe_set_data(sqe, raw);
            inflight_bufs_.push_back(std::move(buf));
            int submitted = ::io_uring_submit(ring_.get());
            if (submitted >= 0) {
                ++in_flight_;
                return true;
            }
            buf = std::move(inflight_bufs_.back());
            inflight_bufs_.pop_back();
        }
        uring_ok_ = false;
    }
#endif
    size_t done = 0;
    while (done < buf->data.size()) {
        ssize_t w = ::pwrite(fd_, buf->data.data() + done, buf->data.size() - done,
                             static_cast<off_t>(buf->offset + done));
        if (w < 0) {
            if (errno == EINTR) continue;
            err = std::string("pwrite failed: ") + std::strerror(errno);
            return false;
        }
        done += static_cast<size_t>(w);
    }
    return true;
}

bool DiskWriter::flush_coalesce_locked(std::string& err) {
    if (coal_buf_.empty()) return true;
    auto pb = std::make_unique<PendingBuf>();
    pb->offset = coal_start_;
    pb->data = std::move(coal_buf_);
    coal_buf_.clear();
    coal_start_ = 0;
    return submit_buf_locked(std::move(pb), err);
}

bool DiskWriter::write_at(uint64_t offset, const void* data, size_t len, std::string& err) {
    if (len == 0) return true;
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) {
        err = "DiskWriter not open";
        return false;
    }

    const auto* bytes = static_cast<const uint8_t*>(data);
    if (!coal_buf_.empty() && coal_start_ + coal_buf_.size() == offset &&
        coal_buf_.size() + len <= kCoalesceLimit) {
        coal_buf_.insert(coal_buf_.end(), bytes, bytes + len);
        return true;
    }

    if (!flush_coalesce_locked(err)) return false;

    if (len < kCoalesceLimit) {
        coal_start_ = offset;
        coal_buf_.assign(bytes, bytes + len);
        return true;
    }

    auto pb = std::make_unique<PendingBuf>();
    pb->offset = offset;
    pb->data.assign(bytes, bytes + len);
    return submit_buf_locked(std::move(pb), err);
}

bool DiskWriter::flush(std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return true;
    if (!flush_coalesce_locked(err)) return false;
    return drain_cqes_locked(true, err);
}

bool DiskWriter::close(std::string& err) {
    std::lock_guard<std::mutex> lk(mu_);
    if (fd_ < 0) return true;
    bool ok = flush_coalesce_locked(err);
    if (ok) ok = drain_cqes_locked(true, err);
#ifdef FLOWINGSIDE_HAVE_URING
    if (ring_) {
        ::io_uring_queue_exit(ring_.get());
        ring_.reset();
    }
#endif
    uring_ok_ = false;
    if (ok) ::fsync(fd_);
    ::close(fd_);
    fd_ = -1;
    return ok;
}

}  // namespace fs_app
