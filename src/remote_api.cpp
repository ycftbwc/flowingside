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
#include <charconv>
#include <cstring>
#include <vector>

namespace fs_app {

namespace {
constexpr size_t kMaxRequestBodyBytes = 32ULL * 1024 * 1024;
constexpr int64_t kKeepAliveIdleMs = 30000;
constexpr int kKeepAliveMaxReqs = 1000;

bool ct_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size() || a.empty()) return false;
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::string_view http_reason(int code) {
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

void append_usize(std::string& out, size_t v) {
    char buf[32];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) out.append(buf, static_cast<size_t>(ptr - buf));
}

void append_int(std::string& out, int v) {
    char buf[16];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
    if (ec == std::errc{}) out.append(buf, static_cast<size_t>(ptr - buf));
}

std::string build_http_response_bytes(const HttpResponse& resp, bool keep_alive) {
    std::string res;
    res.reserve(resp.body.size() + 256);
    res.append("HTTP/1.1 ", 9);
    append_int(res, resp.status_code);
    res.push_back(' ');
    res.append(http_reason(resp.status_code));
    res.append("\r\n", 2);
    if (!resp.body.empty() || resp.status_code != 204) {
        res.append("Content-Type: ", 14);
        res.append(resp.content_type);
        res.append("\r\n", 2);
    }
    res.append("Content-Length: ", 16);
    append_usize(res, resp.body.size());
    res.append("\r\nAccess-Control-Allow-Origin: *\r\n"
               "Access-Control-Expose-Headers: X-Transmission-Session-Id\r\n");
    if (keep_alive) {
        res.append("Connection: keep-alive\r\nKeep-Alive: timeout=30, max=1000\r\n");
    } else {
        res.append("Connection: close\r\n");
    }
    for (const auto& [k, v] : resp.extra_headers) {
        res.append(k);
        res.append(": ", 2);
        res.append(v);
        res.append("\r\n", 2);
    }
    res.append("\r\n", 2);
    res.append(resp.body);
    return res;
}

bool parse_request_head(std::string_view head,
                        std::string& method,
                        std::string& path,
                        std::string& query,
                        std::string& proto,
                        std::map<std::string, std::string>& hdrs) {
    size_t line_end = head.find("\r\n");
    std::string_view req_line = (line_end == std::string_view::npos) ? head : head.substr(0, line_end);
    size_t sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos) return false;
    size_t sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) return false;

    method.assign(req_line.substr(0, sp1));
    std::string_view target = req_line.substr(sp1 + 1, sp2 - (sp1 + 1));
    proto.assign(req_line.substr(sp2 + 1));
    if (size_t qpos = target.find('?'); qpos != std::string_view::npos) {
        path.assign(target.substr(0, qpos));
        query.assign(target.substr(qpos + 1));
    } else {
        path.assign(target);
        query.clear();
    }

    size_t pos = (line_end == std::string_view::npos) ? head.size() : line_end + 2;
    while (pos < head.size()) {
        size_t next = head.find("\r\n", pos);
        std::string_view hline = (next == std::string_view::npos) ? head.substr(pos) : head.substr(pos, next - pos);
        std::string k, v;
        if (parse_http_header_line(hline, k, v)) {
            hdrs[std::move(k)] = std::move(v);
        }
        if (next == std::string_view::npos) break;
        pos = next + 2;
    }
    return true;
}

bool wants_keep_alive(const std::string& proto, const std::map<std::string, std::string>& hdrs) {
    auto it = hdrs.find("connection");
    if (it != hdrs.end()) {
        std::string val = to_lower(it->second);
        if (val.find("close") != std::string::npos) return false;
        if (val.find("keep-alive") != std::string::npos) return true;
    }
    return proto != "HTTP/1.0";
}
}  // namespace

bool decode_http_chunked(std::string_view raw, std::string& decoded, bool& incomplete,
                         size_t* bytes_consumed) {
    decoded.clear();
    incomplete = false;
    if (bytes_consumed) *bytes_consumed = 0;
    size_t pos = 0;

    while (true) {
        size_t crlf = raw.find("\r\n", pos);
        if (crlf == std::string_view::npos) {
            incomplete = true;
            return false;
        }
        std::string_view size_line = raw.substr(pos, crlf - pos);
        if (size_t semi = size_line.find(';'); semi != std::string_view::npos) {
            size_line = size_line.substr(0, semi);
        }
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
            if (pos + 2 <= raw.size() && raw.substr(pos, 2) == "\r\n") {
                if (bytes_consumed) *bytes_consumed = pos + 2;
                return true;
            }
            size_t end_trailers = raw.find("\r\n\r\n", pos);
            if (end_trailers == std::string_view::npos) {
                incomplete = true;
                return false;
            }
            if (bytes_consumed) *bytes_consumed = end_trailers + 4;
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
        size_t in_off = 0;
        std::string out_buf;
        size_t out_off = 0;
        bool want_write = false;
        bool keep_alive = false;
        bool sent_continue = false;
        int req_count = 0;
        int64_t last_active_ms = 0;

        size_t in_avail() const { return in_buf.size() - in_off; }
        std::string_view in_view() const { return std::string_view(in_buf.data() + in_off, in_avail()); }
        void consume_in(size_t n) {
            in_off += n;
            if (in_off >= in_buf.size()) {
                in_buf.clear();
                in_off = 0;
            } else if (in_off >= 65536 || in_off * 2 >= in_buf.size()) {
                in_buf.erase(0, in_off);
                in_off = 0;
            }
        }
    };
    std::map<int, Conn> conns;
    std::vector<pollfd> pfds;
    std::vector<int> idle_close;

    auto close_conn = [&](int fd) {
        ::close(fd);
        conns.erase(fd);
    };

    auto try_process_request = [&](int fd, Conn& c, bool eof_or_err) -> bool {
        std::string_view view = c.in_view();
        if (view.size() > kMaxRequestBodyBytes + 65536) {
            HttpResponse resp;
            resp.status_code = 413;
            resp.body = R"({"error":"Payload too large"})";
            c.keep_alive = false;
            c.out_buf = build_http_response_bytes(resp, false);
            c.out_off = 0;
            c.want_write = true;
            return true;
        }
        size_t hdr_end = view.find("\r\n\r\n");
        if (hdr_end == std::string_view::npos) {
            if (eof_or_err) return false;
            return true;
        }

        std::string method, path, query, proto;
        std::map<std::string, std::string> hdrs;
        if (!parse_request_head(view.substr(0, hdr_end), method, path, query, proto, hdrs)) {
            HttpResponse resp;
            resp.status_code = 400;
            resp.body = R"({"error":"Malformed HTTP request"})";
            c.keep_alive = false;
            c.out_buf = build_http_response_bytes(resp, false);
            c.out_off = 0;
            c.want_write = true;
            return true;
        }

        bool is_chunked = false;
        if (auto te = hdrs.find("transfer-encoding"); te != hdrs.end()) {
            is_chunked = to_lower(te->second).find("chunked") != std::string::npos;
        }

        bool body_ready = false;
        bool body_too_large = false;
        bool bad_chunked = false;
        size_t req_wire_len = 0;
        std::string body_str;
        std::string_view raw_after_hdrs = view.substr(hdr_end + 4);

        if (is_chunked) {
            bool incomplete = false;
            size_t consumed = 0;
            if (decode_http_chunked(raw_after_hdrs, body_str, incomplete, &consumed)) {
                body_ready = true;
                req_wire_len = hdr_end + 4 + consumed;
            } else if (!incomplete) {
                bad_chunked = true;
            }
        } else {
            size_t content_len = 0;
            if (auto cl = hdrs.find("content-length"); cl != hdrs.end()) {
                std::string cls = trim(cl->second);
                size_t parsed = 0;
                auto [p, ec] = std::from_chars(cls.data(), cls.data() + cls.size(), parsed);
                if (ec == std::errc{} && p == cls.data() + cls.size()) content_len = parsed;
            }
            if (content_len > kMaxRequestBodyBytes) {
                body_too_large = true;
            } else if (raw_after_hdrs.size() >= content_len) {
                body_str.assign(raw_after_hdrs.data(), content_len);
                body_ready = true;
                req_wire_len = hdr_end + 4 + content_len;
            }
        }

        if (!body_ready && !body_too_large && !bad_chunked) {
            auto exp = hdrs.find("expect");
            if (!c.sent_continue && exp != hdrs.end() &&
                to_lower(exp->second).find("100-continue") != std::string::npos) {
                static constexpr char kCont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                ssize_t ign = safe_send(fd, kCont, sizeof(kCont) - 1);
                (void)ign;
                c.sent_continue = true;
            }
            return !eof_or_err;
        }

        HttpResponse resp;
        bool is_aria2 = (path == "/jsonrpc" || path == "/jsonrpc/" || path == "/rpc");
        bool is_tr = (path == "/transmission/rpc" || path == "/transmission/rpc/");
        bool keep = !body_too_large && !bad_chunked && !eof_or_err &&
                    (c.req_count + 1 < kKeepAliveMaxReqs) && wants_keep_alive(proto, hdrs);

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

        if (req_wire_len > 0) c.consume_in(req_wire_len);
        c.sent_continue = false;
        c.keep_alive = keep;
        ++c.req_count;
        c.out_buf = build_http_response_bytes(resp, keep);
        c.out_off = 0;
        c.want_write = true;
        return true;
    };

    char recv_buf[16384];
    while (running_.load()) {
        pfds.clear();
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

        int64_t now = now_ms();
        if (nfds > 0) {
            if (pfds[1].revents & POLLIN) {
                char drain[64];
                while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
            }

            if (pfds[0].revents & POLLIN) {
                while (true) {
                    int cfd = ::accept(listen_fd_, nullptr, nullptr);
                    if (cfd < 0) break;
                    set_nonblock_cloexec(cfd);
                    tune_tcp_socket(cfd);
                    Conn nc;
                    nc.last_active_ms = now;
                    conns[cfd] = std::move(nc);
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
                    bool eof_or_err = false;
                    while (true) {
                        ssize_t n = ::recv(fd, recv_buf, sizeof(recv_buf), 0);
                        if (n > 0) {
                            c.in_buf.append(recv_buf, static_cast<size_t>(n));
                            c.last_active_ms = now;
                            if (c.in_avail() > kMaxRequestBodyBytes + 65536) break;
                        } else if (n == 0) {
                            eof_or_err = true;
                            break;
                        } else {
                            if (errno != EAGAIN && errno != EWOULDBLOCK) eof_or_err = true;
                            break;
                        }
                    }
                    if (!try_process_request(fd, c, eof_or_err)) {
                        close_conn(fd);
                        continue;
                    }
                }
                if (auto wit = conns.find(fd); wit != conns.end() && wit->second.want_write) {
                    Conn& wc = wit->second;
                    bool fatal_err = false;
                    while (wc.out_off < wc.out_buf.size()) {
                        ssize_t w = safe_send(fd, wc.out_buf.data() + wc.out_off, wc.out_buf.size() - wc.out_off);
                        if (w > 0) {
                            wc.out_off += static_cast<size_t>(w);
                            wc.last_active_ms = now;
                        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                            break;
                        } else {
                            fatal_err = true;
                            break;
                        }
                    }
                    if (fatal_err) {
                        close_conn(fd);
                    } else if (wc.out_off >= wc.out_buf.size()) {
                        wc.out_buf.clear();
                        wc.out_off = 0;
                        wc.want_write = false;
                        if (!wc.keep_alive) {
                            close_conn(fd);
                        } else if (wc.in_avail() > 0) {
                            if (!try_process_request(fd, wc, false)) {
                                close_conn(fd);
                            }
                        }
                    }
                }
            }
        }

        idle_close.clear();
        for (const auto& [fd, c] : conns) {
            if (now - c.last_active_ms >= kKeepAliveIdleMs) {
                idle_close.push_back(fd);
            }
        }
        for (int fd : idle_close) close_conn(fd);
    }
    for (auto& [fd, _] : conns) ::close(fd);
}

}  // namespace fs_app
