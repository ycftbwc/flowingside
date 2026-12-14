#include "ipc.hpp"
#include "common.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace fs_app {

namespace {
bool fill_sockaddr(const std::filesystem::path& p, sockaddr_un& addr) {
    std::string s = p.string();
    if (s.size() >= sizeof(addr.sun_path)) return false;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, s.c_str(), s.size() + 1);
    return true;
}

bool send_all(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}
}  // namespace

IpcServer::IpcServer(std::filesystem::path sock_path, Handler handler)
    : sock_path_(std::move(sock_path)), handler_(std::move(handler)) {}

IpcServer::~IpcServer() {
    stop();
}

bool IpcServer::start() {
    std::error_code ec;
    std::filesystem::create_directories(sock_path_.parent_path(), ec);
    ::unlink(sock_path_.c_str());

    listen_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) return false;

    sockaddr_un addr {};
    if (!fill_sockaddr(sock_path_, addr)) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    ::chmod(sock_path_.c_str(), 0600);
    if (::listen(listen_fd_, 32) != 0) {
        ::close(listen_fd_);
        ::unlink(sock_path_.c_str());
        listen_fd_ = -1;
        return false;
    }

    running_.store(true);
    accept_thread_ = std::thread([this] { accept_loop(); });
    return true;
}

void IpcServer::stop() {
    if (!running_.exchange(false)) return;
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    ::unlink(sock_path_.c_str());
}

void IpcServer::accept_loop() {
    while (running_.load()) {
        pollfd pfd {listen_fd_, POLLIN, 0};
        int prc = ::poll(&pfd, 1, 250);
        if (prc <= 0) continue;

        int cfd = ::accept(listen_fd_, nullptr, nullptr);
        if (cfd < 0) continue;
        int dflags = ::fcntl(cfd, F_GETFD, 0);
        if (dflags >= 0) ::fcntl(cfd, F_SETFD, dflags | FD_CLOEXEC);

        std::string req_line;
        char buf[4096];
        while (true) {
            ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req_line.append(buf, static_cast<size_t>(n));
            if (req_line.find('\n') != std::string::npos) break;
        }
        size_t nl = req_line.find('\n');
        if (nl != std::string::npos) req_line.resize(nl);

        Json resp = Json::object();
        try {
            Json req = Json::parse(req_line);
            resp = handler_(req);
        } catch (const std::exception& e) {
            resp["ok"] = false;
            resp["error"] = e.what();
        }
        std::string out = resp.dump() + "\n";
        send_all(cfd, out);
        ::close(cfd);
    }
}

bool IpcClient::is_daemon_reachable(const std::filesystem::path& sock_path) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_un addr {};
    if (!fill_sockaddr(sock_path, addr)) {
        ::close(fd);
        return false;
    }
    bool ok = (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    ::close(fd);
    return ok;
}

bool IpcClient::request(const std::filesystem::path& sock_path, const Json& req, Json& resp, std::string& err) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        err = "socket() failed";
        return false;
    }
    sockaddr_un addr {};
    if (!fill_sockaddr(sock_path, addr)) {
        ::close(fd);
        err = "socket path too long";
        return false;
    }
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        err = std::string("connect failed: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }
    std::string payload = req.dump() + "\n";
    if (!send_all(fd, payload)) {
        err = "IPC send failed";
        ::close(fd);
        return false;
    }

    std::string raw;
    char buf[4096];
    while (true) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        raw.append(buf, static_cast<size_t>(n));
        if (raw.find('\n') != std::string::npos) break;
    }
    ::close(fd);

    size_t nl = raw.find('\n');
    if (nl != std::string::npos) raw.resize(nl);
    if (raw.empty()) {
        err = "Empty IPC response";
        return false;
    }
    try {
        resp = Json::parse(raw);
        return true;
    } catch (const std::exception& e) {
        err = std::string("Invalid IPC JSON: ") + e.what();
        return false;
    }
}

}  // namespace fs_app
