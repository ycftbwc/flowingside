#include "remote_api.hpp"
#include "common.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sstream>
#include <vector>

namespace fs_app {

namespace {
constexpr size_t kMaxRequestBodyBytes = 32ULL * 1024 * 1024;

bool ct_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    if (a.empty()) return false;
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string http_reason(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        default: return "Internal Server Error";
    }
}

void set_nonblock_cloexec(int fd) {
    int f = ::fcntl(fd, F_GETFL, 0);
    if (f >= 0) ::fcntl(fd, F_SETFL, f | O_NONBLOCK);
    int d = ::fcntl(fd, F_GETFD, 0);
    if (d >= 0) ::fcntl(fd, F_SETFD, d | FD_CLOEXEC);
}

std::string build_http_response_bytes(const HttpResponse& resp) {
    std::ostringstream res;
    res << "HTTP/1.1 " << resp.status_code << " " << http_reason(resp.status_code) << "\r\n";
    if (!resp.body.empty() || resp.status_code != 204) {
        res << "Content-Type: " << resp.content_type << "\r\n";
    }
    res << "Content-Length: " << resp.body.size() << "\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Access-Control-Expose-Headers: X-Transmission-Session-Id\r\n"
        << "Connection: close\r\n";
    for (const auto& [k, v] : resp.extra_headers) {
        res << k << ": " << v << "\r\n";
    }
    res << "\r\n" << resp.body;
    return res.str();
}
}  // namespace

bool decode_http_chunked(std::string_view raw, std::string& decoded, bool& incomplete) {
    decoded.clear();
    incomplete = false;
    size_t pos = 0;

    while (true) {
        size_t crlf = raw.find("\r\n", pos);
        if (crlf == std::string_view::npos) {
            incomplete = true;
            return false;
        }
        std::string_view size_line = raw.substr(pos, crlf - pos);
        size_t semi = size_line.find(';');
        if (semi != std::string_view::npos) size_line = size_line.substr(0, semi);
        std::string size_str = trim(size_line);
        if (size_str.empty()) return false;

        size_t chunk_len = 0;
        for (unsigned char c : size_str) {
            size_t digit = 0;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            else return false;
            if (chunk_len > (kMaxRequestBodyBytes / 16)) return false;
            chunk_len = (chunk_len << 4) | digit;
        }
        if (chunk_len > kMaxRequestBodyBytes || decoded.size() + chunk_len > kMaxRequestBodyBytes) {
            return false;
        }

        pos = crlf + 2;
        if (chunk_len == 0) {
            // Consume optional trailer lines ending with empty CRLF
            if (pos + 2 <= raw.size() && raw.substr(pos, 2) == "\r\n") {
                return true;
            }
            size_t end_trailers = raw.find("\r\n\r\n", pos);
            if (end_trailers == std::string_view::npos) {
                incomplete = true;
                return false;
            }
            return true;
        }
        if (pos + chunk_len + 2 > raw.size()) {
            incomplete = true;
            return false;
        }
        decoded.append(raw.data() + pos, chunk_len);
        pos += chunk_len;
        if (raw.substr(pos, 2) != "\r\n") return false;
        pos += 2;
    }
}

RemoteApi::RemoteApi(const Config& cfg, DispatchFn dispatch)
    : cfg_(cfg), dispatch_(std::move(dispatch)) {}

RemoteApi::~RemoteApi() {
    stop();
}

bool RemoteApi::check_secret_token(const std::string& tok) const {
    if (tok.empty()) return false;
    if (!cfg_.remote.token.empty()) return ct_equal(tok, cfg_.remote.token);
    if (!cfg_.remote.password.empty()) return ct_equal(tok, cfg_.remote.password);
    return false;
}

bool RemoteApi::check_auth(const std::string& auth_header) const {
    std::string h = trim(auth_header);
    if (h.empty()) return false;
    if (starts_with_icase(h, "Bearer ") && !cfg_.remote.token.empty()) {
        return ct_equal(trim(h.substr(7)), cfg_.remote.token);
    }
    if (starts_with_icase(h, "Basic ")) {
        std::string decoded = base64_decode(trim(h.substr(6)));
        if (!cfg_.remote.username.empty() && !cfg_.remote.password.empty()) {
            std::string expected = cfg_.remote.username + ":" + cfg_.remote.password;
            if (ct_equal(decoded, expected)) return true;
        }
        if (!cfg_.remote.token.empty()) {
            size_t colon = decoded.find(':');
            if (colon != std::string::npos) {
                std::string pass = decoded.substr(colon + 1);
                if (ct_equal(pass, cfg_.remote.token)) return true;
            }
        }
    }
    return false;
}

bool RemoteApi::start() {
    if (!cfg_.remote_is_active()) return false;
    if (running_.load()) return true;

    session_id_ = sha256_hex("fs-tr-" + std::to_string(::getpid()) + "-" + std::to_string(now_ms())).substr(0, 48);

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return false;

    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    set_nonblock_cloexec(listen_fd_);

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

    if (::pipe(wake_pipe_) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    set_nonblock_cloexec(wake_pipe_[0]);
    set_nonblock_cloexec(wake_pipe_[1]);

    running_.store(true);
    server_thread_ = std::thread([this] { serve_loop(); });
    log_info("RemoteApi listening on " + cfg_.remote.bind + ":" + std::to_string(bound_port_) +
             " (/api/v1, /transmission/rpc, /jsonrpc)");
    return true;
}

void RemoteApi::stop() {
    if (!running_.exchange(false)) return;
    if (wake_pipe_[1] >= 0) {
        char b = 1;
        ssize_t ignored = ::write(wake_pipe_[1], &b, 1);
        (void)ignored;
    }
    if (server_thread_.joinable()) server_thread_.join();
    if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }
    if (wake_pipe_[0] >= 0) { ::close(wake_pipe_[0]); wake_pipe_[0] = -1; }
    if (wake_pipe_[1] >= 0) { ::close(wake_pipe_[1]); wake_pipe_[1] = -1; }
}

void RemoteApi::serve_loop() {
    struct Conn {
        std::string in_buf;
        std::string out_buf;
        size_t out_off = 0;
        bool want_write = false;
        bool sent_continue = false;
    };
    std::map<int, Conn> conns;

    auto close_conn = [&](int fd) {
        ::close(fd);
        conns.erase(fd);
    };

    while (running_.load()) {
        std::vector<pollfd> pfds;
        pfds.reserve(2 + conns.size());
        pfds.push_back({listen_fd_, POLLIN, 0});
        pfds.push_back({wake_pipe_[0], POLLIN, 0});
        for (const auto& [fd, c] : conns) {
            pfds.push_back({fd, static_cast<short>(c.want_write ? POLLOUT : POLLIN), 0});
        }

        int nfds = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 500);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (nfds == 0) continue;

        if (pfds[1].revents & POLLIN) {
            char drain[64];
            while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
        }

        if (pfds[0].revents & POLLIN) {
            while (true) {
                int cfd = ::accept(listen_fd_, nullptr, nullptr);
                if (cfd < 0) break;
                set_nonblock_cloexec(cfd);
                conns[cfd] = Conn{};
            }
        }

        for (size_t i = 2; i < pfds.size(); ++i) {
            int fd = pfds[i].fd;
            short rev = pfds[i].revents;
            if (rev == 0) continue;

            auto it = conns.find(fd);
            if (it == conns.end()) continue;
            Conn& c = it->second;

            if (rev & (POLLERR | POLLNVAL)) {
                close_conn(fd);
                continue;
            }
            if ((rev & POLLHUP) && !(rev & POLLIN) && !c.want_write) {
                close_conn(fd);
                continue;
            }
            if ((rev & POLLIN) && !c.want_write) {
                char buf[8192];
                bool eof_or_err = false;
                while (true) {
                    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                    if (n > 0) {
                        c.in_buf.append(buf, static_cast<size_t>(n));
                        if (c.in_buf.size() > kMaxRequestBodyBytes + 65536) break;
                    } else if (n == 0) {
                        eof_or_err = true;
                        break;
                    } else {
                        if (errno != EAGAIN && errno != EWOULDBLOCK) eof_or_err = true;
                        break;
                    }
                }

                if (c.in_buf.size() > kMaxRequestBodyBytes + 65536) {
                    HttpResponse resp;
                    resp.status_code = 413;
                    resp.body = R"({"error":"Payload too large"})";
                    c.out_buf = build_http_response_bytes(resp);
                    c.out_off = 0;
                    c.want_write = true;
                } else if (size_t hdr_end = c.in_buf.find("\r\n\r\n"); hdr_end != std::string::npos) {
                    std::string hdr_part = c.in_buf.substr(0, hdr_end);
                    std::istringstream iss(hdr_part);
                    std::string req_line;
                    std::getline(iss, req_line);
                    std::istringstream rls(req_line);
                    std::string method, raw_target, proto;
                    rls >> method >> raw_target >> proto;

                    std::string path = raw_target;
                    std::string query;
                    if (size_t qpos = raw_target.find('?'); qpos != std::string::npos) {
                        path = raw_target.substr(0, qpos);
                        query = raw_target.substr(qpos + 1);
                    }

                    std::map<std::string, std::string> hdrs;
                    std::string hline;
                    while (std::getline(iss, hline)) {
                        size_t col = hline.find(':');
                        if (col != std::string::npos) {
                            hdrs[to_lower(trim(hline.substr(0, col)))] = trim(hline.substr(col + 1));
                        }
                    }

                    bool is_chunked = false;
                    if (auto te = hdrs.find("transfer-encoding"); te != hdrs.end()) {
                        is_chunked = to_lower(te->second).find("chunked") != std::string::npos;
                    }

                    bool body_ready = false;
                    bool body_too_large = false;
                    bool bad_chunked = false;
                    std::string body_str;
                    std::string_view raw_after_hdrs(c.in_buf.data() + hdr_end + 4, c.in_buf.size() - (hdr_end + 4));

                    if (is_chunked) {
                        bool incomplete = false;
                        if (decode_http_chunked(raw_after_hdrs, body_str, incomplete)) {
                            body_ready = true;
                        } else if (!incomplete) {
                            bad_chunked = true;
                        }
                    } else {
                        size_t content_len = 0;
                        if (auto cl = hdrs.find("content-length"); cl != hdrs.end()) {
                            try { content_len = std::stoull(cl->second); } catch (...) {}
                        }
                        if (content_len > kMaxRequestBodyBytes) {
                            body_too_large = true;
                        } else if (raw_after_hdrs.size() >= content_len) {
                            body_str.assign(raw_after_hdrs.data(), content_len);
                            body_ready = true;
                        }
                    }

                    if (!body_ready && !body_too_large && !bad_chunked) {
                        auto exp = hdrs.find("expect");
                        if (!c.sent_continue && exp != hdrs.end() &&
                            to_lower(exp->second).find("100-continue") != std::string::npos) {
                            const char* cont = "HTTP/1.1 100 Continue\r\n\r\n";
                            ssize_t ign = ::send(fd, cont, std::strlen(cont), 0);
                            (void)ign;
                            c.sent_continue = true;
                        }
                        if (eof_or_err) {
                            close_conn(fd);
                            continue;
                        }
                    } else {
                        HttpResponse resp;
                        bool is_aria2 = (path == "/jsonrpc" || path == "/jsonrpc/" || path == "/rpc");
                        bool is_tr = (path == "/transmission/rpc" || path == "/transmission/rpc/");

                        if (body_too_large) {
                            resp.status_code = 413;
                            resp.body = R"({"error":"Payload too large"})";
                        } else if (bad_chunked) {
                            resp.status_code = 400;
                            resp.body = R"({"error":"Invalid chunked encoding"})";
                        } else if (method == "OPTIONS") {
                            resp.status_code = 204;
                            resp.extra_headers["Access-Control-Allow-Methods"] = "GET, POST, PATCH, DELETE, OPTIONS";
                            resp.extra_headers["Access-Control-Allow-Headers"] =
                                "Authorization, Content-Type, X-Transmission-Session-Id";
                        } else {
                            bool authed = false;
                            if (auto ah = hdrs.find("authorization"); ah != hdrs.end()) {
                                authed = check_auth(ah->second);
                            }

                            if (!is_aria2 && !authed) {
                                resp.status_code = 401;
                                resp.body = R"({"error":"Unauthorized"})";
                                resp.extra_headers["WWW-Authenticate"] =
                                    is_tr ? R"(Basic realm="flowingside")"
                                          : R"(Bearer realm="flowingside", Basic realm="flowingside")";
                            } else if (is_tr &&
                                       (!hdrs.contains("x-transmission-session-id") ||
                                        hdrs["x-transmission-session-id"] != session_id_)) {
                                resp.status_code = 409;
                                resp.content_type = "text/html; charset=UTF-8";
                                resp.extra_headers["X-Transmission-Session-Id"] = session_id_;
                                resp.body = "<h1>409: Conflict</h1><p>X-Transmission-Session-Id: " +
                                            session_id_ + "</p>";
                            } else {
                                HttpRequest req;
                                req.method = std::move(method);
                                req.path = std::move(path);
                                req.query = std::move(query);
                                req.headers = std::move(hdrs);
                                req.raw_body = std::move(body_str);
                                req.http_authed = authed;
                                resp = dispatch_(req);
                                if (is_tr) {
                                    resp.extra_headers["X-Transmission-Session-Id"] = session_id_;
                                }
                            }
                        }

                        c.out_buf = build_http_response_bytes(resp);
                        c.out_off = 0;
                        c.want_write = true;
                    }
                } else if (eof_or_err) {
                    close_conn(fd);
                    continue;
                }
            }
            if (conns.contains(fd) && c.want_write) {
                bool fatal_err = false;
                while (c.out_off < c.out_buf.size()) {
                    ssize_t w = ::send(fd, c.out_buf.data() + c.out_off, c.out_buf.size() - c.out_off, 0);
                    if (w > 0) {
                        c.out_off += static_cast<size_t>(w);
                    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                        break;
                    } else {
                        fatal_err = true;
                        break;
                    }
                }
                if (fatal_err || c.out_off >= c.out_buf.size()) {
                    close_conn(fd);
                }
            }
        }
    }
    for (auto& [fd, _] : conns) ::close(fd);
}

}  // namespace fs_app
