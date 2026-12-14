#include "remote_api.hpp"
#include "common.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <map>
#include <sstream>

namespace fs_app {

namespace {
bool ct_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    if (a.empty()) return false;
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string http_reason(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 404: return "Not Found";
        default: return "Internal Server Error";
    }
}

void set_nonblock(int fd) {
    int f = ::fcntl(fd, F_GETFL, 0);
    if (f >= 0) ::fcntl(fd, F_SETFL, f | O_NONBLOCK);
}
}  // namespace

RemoteApi::RemoteApi(const Config& cfg, DispatchFn dispatch)
    : cfg_(cfg), dispatch_(std::move(dispatch)) {}

RemoteApi::~RemoteApi() {
    stop();
}

bool RemoteApi::check_auth(const std::string& auth_header) const {
    std::string h = trim(auth_header);
    if (h.empty()) return false;
    if (starts_with_icase(h, "Bearer ") && !cfg_.remote.token.empty()) {
        return ct_equal(trim(h.substr(7)), cfg_.remote.token);
    }
    if (starts_with_icase(h, "Basic ") && !cfg_.remote.username.empty() && !cfg_.remote.password.empty()) {
        std::string decoded = base64_decode(trim(h.substr(6)));
        std::string expected = cfg_.remote.username + ":" + cfg_.remote.password;
        return ct_equal(decoded, expected);
    }
    return false;
}

bool RemoteApi::start() {
    if (!cfg_.remote_is_active()) return false;
    if (running_.load()) return true;

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) return false;

    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    set_nonblock(listen_fd_);

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(cfg_.remote.port));
    if (::inet_pton(AF_INET, cfg_.remote.bind.c_str(), &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 64) != 0) {
        log_error("RemoteApi bind/listen failed on " + cfg_.remote.bind + ":" + std::to_string(cfg_.remote.port));
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    socklen_t alen = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
        bound_port_ = ntohs(addr.sin_port);
    } else {
        bound_port_ = cfg_.remote.port;
    }

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    epoll_event ev {};
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd_;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &ev);

    ev.events = EPOLLIN;
    ev.data.fd = wake_fd_;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &ev);

    running_.store(true);
    server_thread_ = std::thread([this] { serve_loop(); });
    log_info("RemoteApi listening on " + cfg_.remote.bind + ":" + std::to_string(bound_port_));
    return true;
}

void RemoteApi::stop() {
    if (!running_.exchange(false)) return;
    if (wake_fd_ >= 0) {
        uint64_t one = 1;
        ::write(wake_fd_, &one, sizeof(one));
    }
    if (server_thread_.joinable()) server_thread_.join();
    if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }
    if (wake_fd_ >= 0) { ::close(wake_fd_); wake_fd_ = -1; }
    if (epoll_fd_ >= 0) { ::close(epoll_fd_); epoll_fd_ = -1; }
}

void RemoteApi::serve_loop() {
    struct Conn {
        std::string in_buf;
        std::string out_buf;
        size_t out_off = 0;
        bool close_after = true;
    };
    std::map<int, Conn> conns;
    epoll_event events[32];

    auto close_conn = [&](int fd) {
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
        ::close(fd);
        conns.erase(fd);
    };

    while (running_.load()) {
        int nfds = ::epoll_wait(epoll_fd_, events, 32, 500);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < nfds; ++i) {
            int fd = events[i].data.fd;
            if (fd == wake_fd_) {
                uint64_t v = 0;
                ::read(wake_fd_, &v, sizeof(v));
                continue;
            }
            if (fd == listen_fd_) {
                while (true) {
                    int cfd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (cfd < 0) break;
                    epoll_event cev {};
                    cev.events = EPOLLIN;
                    cev.data.fd = cfd;
                    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, cfd, &cev);
                    conns[cfd] = Conn{};
                }
                continue;
            }

            auto it = conns.find(fd);
            if (it == conns.end()) continue;
            Conn& c = it->second;

            if (events[i].events & (EPOLLERR | EPOLLHUP)) {
                close_conn(fd);
                continue;
            }
            if (events[i].events & EPOLLIN) {
                char buf[4096];
                while (true) {
                    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                    if (n > 0) c.in_buf.append(buf, static_cast<size_t>(n));
                    else if (n == 0) { close_conn(fd); break; }
                    else { break; }
                }
                if (!conns.contains(fd)) continue;

                size_t hdr_end = c.in_buf.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    std::string hdr_part = c.in_buf.substr(0, hdr_end);
                    std::istringstream iss(hdr_part);
                    std::string req_line;
                    std::getline(iss, req_line);
                    std::istringstream rls(req_line);
                    std::string method, path, proto;
                    rls >> method >> path >> proto;

                    std::map<std::string, std::string> hdrs;
                    std::string hline;
                    while (std::getline(iss, hline)) {
                        size_t col = hline.find(':');
                        if (col != std::string::npos) {
                            hdrs[to_lower(trim(hline.substr(0, col)))] = trim(hline.substr(col + 1));
                        }
                    }

                    size_t content_len = 0;
                    if (hdrs.contains("content-length")) {
                        try { content_len = std::stoull(hdrs["content-length"]); } catch (...) {}
                    }
                    if (c.in_buf.size() >= hdr_end + 4 + content_len) {
                        std::string body_str = c.in_buf.substr(hdr_end + 4, content_len);
                        int status_code = 200;
                        Json resp_json = Json::object();

                        if (!check_auth(hdrs["authorization"])) {
                            status_code = 401;
                            resp_json["error"] = "Unauthorized";
                        } else {
                            Json req_json = Json::object();
                            if (!trim(body_str).empty()) {
                                try {
                                    req_json = Json::parse(body_str);
                                } catch (const std::exception& e) {
                                    status_code = 400;
                                    resp_json["error"] = std::string("Invalid JSON: ") + e.what();
                                }
                            }
                            if (status_code == 200) {
                                resp_json = dispatch_(method, path, req_json);
                                if (resp_json.contains("_http_status")) {
                                    status_code = static_cast<int>(resp_json.get("_http_status").as_int(200));
                                    resp_json.as_object_mut().erase("_http_status");
                                }
                            }
                        }

                        std::string payload = resp_json.dump();
                        std::ostringstream res;
                        res << "HTTP/1.1 " << status_code << " " << http_reason(status_code) << "\r\n"
                            << "Content-Type: application/json\r\n"
                            << "Content-Length: " << payload.size() << "\r\n"
                            << "Connection: close\r\n";
                        if (status_code == 401) {
                            res << "WWW-Authenticate: Bearer realm=\"flowingside\", Basic realm=\"flowingside\"\r\n";
                        }
                        res << "\r\n" << payload;
                        c.out_buf = res.str();
                        c.out_off = 0;

                        epoll_event wev {};
                        wev.events = EPOLLOUT;
                        wev.data.fd = fd;
                        ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &wev);
                    }
                }
            }
            if (conns.contains(fd) && (events[i].events & EPOLLOUT)) {
                while (c.out_off < c.out_buf.size()) {
                    ssize_t w = ::send(fd, c.out_buf.data() + c.out_off, c.out_buf.size() - c.out_off, 0);
                    if (w > 0) c.out_off += static_cast<size_t>(w);
                    else break;
                }
                if (c.out_off >= c.out_buf.size()) {
                    close_conn(fd);
                }
            }
        }
    }
    for (auto& [fd, _] : conns) ::close(fd);
}

}  // namespace fs_app
