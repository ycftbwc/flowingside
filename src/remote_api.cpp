#include "remote_api.hpp"
#include "common.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/crypto.h>
#if defined(__linux__)
#include <sys/epoll.h>
#else
#include <poll.h>
#endif
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <unordered_map>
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

size_t format_usize(char* out, size_t v) {
    auto [ptr, ec] = std::to_chars(out, out + 32, v);
    return (ec == std::errc{}) ? static_cast<size_t>(ptr - out) : 0;
}

size_t format_int(char* out, int v) {
    auto [ptr, ec] = std::to_chars(out, out + 16, v);
    return (ec == std::errc{}) ? static_cast<size_t>(ptr - out) : 0;
}

void append_usize(std::string& out, size_t v) {
    char buf[32];
    out.append(buf, format_usize(buf, v));
}

void append_int(std::string& out, int v) {
    char buf[16];
    out.append(buf, format_int(buf, v));
}

std::string_view format_http_headers(const HttpResponse& resp, bool keep_alive,
                                     char* stack_buf, size_t stack_cap, std::string& overflow) {
    auto append_raw = [&](const char* p, size_t n, size_t& pos) -> bool {
        if (pos + n <= stack_cap) {
            std::memcpy(stack_buf + pos, p, n);
            pos += n;
            return true;
        }
        return false;
    };

    if (resp.extra_headers.empty()) {
        size_t pos = 0;
        char num[32];
        bool fits = append_raw("HTTP/1.1 ", 9, pos);
        size_t nl = format_int(num, resp.status_code);
        fits = fits && append_raw(num, nl, pos);
        fits = fits && append_raw(" ", 1, pos);
        std::string_view reason = http_reason(resp.status_code);
        fits = fits && append_raw(reason.data(), reason.size(), pos);
        fits = fits && append_raw("\r\n", 2, pos);
        if (!resp.body.empty() || resp.status_code != 204) {
            std::string_view ct = resp.content_type.empty() ? std::string_view("application/json")
                                                            : std::string_view(resp.content_type);
            fits = fits && append_raw("Content-Type: ", 14, pos);
            fits = fits && append_raw(ct.data(), ct.size(), pos);
            fits = fits && append_raw("\r\n", 2, pos);
        }
        fits = fits && append_raw("Content-Length: ", 16, pos);
        nl = format_usize(num, resp.body.size());
        fits = fits && append_raw(num, nl, pos);
        static constexpr char kCors[] =
            "\r\nAccess-Control-Allow-Origin: *\r\n"
            "Access-Control-Expose-Headers: X-Transmission-Session-Id\r\n";
        fits = fits && append_raw(kCors, sizeof(kCors) - 1, pos);
        if (keep_alive) {
            static constexpr char kKa[] = "Connection: keep-alive\r\nKeep-Alive: timeout=30, max=1000\r\n\r\n";
            fits = fits && append_raw(kKa, sizeof(kKa) - 1, pos);
        } else {
            static constexpr char kCl[] = "Connection: close\r\n\r\n";
            fits = fits && append_raw(kCl, sizeof(kCl) - 1, pos);
        }
        if (fits) return std::string_view(stack_buf, pos);
    }

    overflow.clear();
    overflow.reserve(256);
    overflow.append("HTTP/1.1 ", 9);
    append_int(overflow, resp.status_code);
    overflow.push_back(' ');
    overflow.append(http_reason(resp.status_code));
    overflow.append("\r\n", 2);
    if (!resp.body.empty() || resp.status_code != 204) {
        std::string_view ct = resp.content_type.empty() ? std::string_view("application/json")
                                                        : std::string_view(resp.content_type);
        overflow.append("Content-Type: ", 14);
        overflow.append(ct);
        overflow.append("\r\n", 2);
    }
    overflow.append("Content-Length: ", 16);
    append_usize(overflow, resp.body.size());
    overflow.append("\r\nAccess-Control-Allow-Origin: *\r\n"
                    "Access-Control-Expose-Headers: X-Transmission-Session-Id\r\n");
    if (keep_alive) {
        overflow.append("Connection: keep-alive\r\nKeep-Alive: timeout=30, max=1000\r\n");
    } else {
        overflow.append("Connection: close\r\n");
    }
    for (const auto& [k, v] : resp.extra_headers) {
        overflow.append(k);
        overflow.append(": ", 2);
        overflow.append(v);
        overflow.append("\r\n", 2);
    }
    overflow.append("\r\n", 2);
    return std::string_view(overflow);
}

std::string_view trim_sv(std::string_view s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool contains_icase(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    auto low = [](unsigned char c) -> unsigned char {
        return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
    };
    const size_t limit = hay.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        size_t j = 0;
        while (j < needle.size() &&
               low(static_cast<unsigned char>(hay[i + j])) ==
                   low(static_cast<unsigned char>(needle[j]))) {
            ++j;
        }
        if (j == needle.size()) return true;
    }
    return false;
}

bool parse_request_head(std::string_view head,
                        std::string& method,
                        std::string& path,
                        std::string& query,
                        std::string& proto,
                        FlatHeaderMap& hdrs,
                        std::string& tmp_k,
                        std::string& tmp_v) {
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
        tmp_k.clear();
        tmp_v.clear();
        if (parse_http_header_line(hline, tmp_k, tmp_v)) {
            hdrs.set(tmp_k, tmp_v);
        }
        if (next == std::string_view::npos) break;
        pos = next + 2;
    }
    return true;
}

bool wants_keep_alive(const std::string& proto, const FlatHeaderMap& hdrs) {
    auto it = hdrs.find("connection");
    if (it != hdrs.end()) {
        if (contains_icase(it->second, "close")) return false;
        if (contains_icase(it->second, "keep-alive")) return true;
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
#if defined(__linux__)
        uint32_t ep_mask = 0;
#endif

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
    std::unordered_map<int, Conn> conns;
    std::vector<int> idle_close;
    HttpRequest reused_req;
    reused_req.headers.reserve(16);
    std::string reused_proto;
    std::string tmp_k;
    std::string tmp_v;
    char hdr_stack[1536];
    std::string hdr_overflow;

#if defined(__linux__)
    int epfd = ::epoll_create1(EPOLL_CLOEXEC);
    auto ep_add = [&](int fd, uint32_t ev) {
        if (epfd < 0) return;
        epoll_event ee {};
        ee.events = ev;
        ee.data.fd = fd;
        ::epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ee);
    };
    auto ep_sync = [&](int fd, Conn& c) {
        if (epfd < 0) return;
        uint32_t want = static_cast<uint32_t>((c.want_write ? EPOLLOUT : EPOLLIN) | EPOLLERR | EPOLLHUP);
        if (want == c.ep_mask) return;
        epoll_event ee {};
        ee.events = want;
        ee.data.fd = fd;
        if (c.ep_mask == 0) ::epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ee);
        else ::epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ee);
        c.ep_mask = want;
    };
    ep_add(listen_fd_, EPOLLIN);
    ep_add(wake_pipe_[0], EPOLLIN);
    std::vector<epoll_event> events(64);
#else
    std::vector<pollfd> pfds;
#endif

    auto close_conn = [&](int fd) {
#if defined(__linux__)
        if (epfd >= 0) ::epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr);
#endif
        ::close(fd);
        conns.erase(fd);
    };

    auto send_response_fast = [&](int fd, Conn& c, const HttpResponse& resp, bool keep) {
        std::string_view hdr = format_http_headers(resp, keep, hdr_stack, sizeof(hdr_stack), hdr_overflow);
        size_t total = hdr.size() + resp.body.size();
        ssize_t sent = 0;
        if (hdr.data() == hdr_stack && total <= sizeof(hdr_stack)) {
            if (!resp.body.empty()) {
                std::memcpy(hdr_stack + hdr.size(), resp.body.data(), resp.body.size());
            }
            sent = safe_send(fd, hdr_stack, total);
        } else {
            struct iovec iov[2];
            int iovcnt = 1;
            iov[0].iov_base = const_cast<char*>(hdr.data());
            iov[0].iov_len = hdr.size();
            if (!resp.body.empty()) {
                iov[1].iov_base = const_cast<char*>(resp.body.data());
                iov[1].iov_len = resp.body.size();
                iovcnt = 2;
            }
            sent = ::writev(fd, iov, iovcnt);
        }
        if (sent == static_cast<ssize_t>(total)) {
            c.out_buf.clear();
            c.out_off = 0;
            c.want_write = false;
            c.keep_alive = keep;
            return;
        }
        size_t written = (sent > 0) ? static_cast<size_t>(sent) : 0;
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            c.keep_alive = false;
            c.out_buf.clear();
            c.out_off = 0;
            c.want_write = false;
            return;
        }
        c.out_buf.clear();
        c.out_buf.reserve(total - written);
        if (written < hdr.size()) {
            c.out_buf.append(hdr.data() + written, hdr.size() - written);
            if (!resp.body.empty()) c.out_buf.append(resp.body.data(), resp.body.size());
        } else {
            size_t boff = written - hdr.size();
            if (boff < resp.body.size()) c.out_buf.append(resp.body.data() + boff, resp.body.size() - boff);
        }
        c.out_off = 0;
        c.keep_alive = keep;
        c.want_write = true;
    };

    auto try_process_request = [&](int fd, Conn& c, bool eof_or_err) -> bool {
        std::string_view view = c.in_view();
        if (view.size() > kMaxRequestBodyBytes + 65536) {
            HttpResponse resp;
            resp.status_code = 413;
            resp.body = R"({"error":"Payload too large"})";
            send_response_fast(fd, c, resp, false);
            return c.want_write;
        }
        size_t hdr_end = view.find("\r\n\r\n");
        if (hdr_end == std::string_view::npos) {
            return !eof_or_err;
        }

        reused_req.method.clear();
        reused_req.path.clear();
        reused_req.query.clear();
        reused_req.headers.clear();
        reused_req.raw_body.clear();
        reused_req.http_authed = false;
        reused_proto.clear();
        if (!parse_request_head(view.substr(0, hdr_end), reused_req.method, reused_req.path,
                                reused_req.query, reused_proto, reused_req.headers, tmp_k, tmp_v)) {
            HttpResponse resp;
            resp.status_code = 400;
            resp.body = R"({"error":"Malformed HTTP request"})";
            send_response_fast(fd, c, resp, false);
            return c.want_write;
        }

        bool is_chunked = false;
        if (auto te = reused_req.headers.find("transfer-encoding"); te != reused_req.headers.end()) {
            is_chunked = contains_icase(te->second, "chunked");
        }

        bool body_ready = false;
        bool body_too_large = false;
        bool bad_chunked = false;
        size_t req_wire_len = 0;
        std::string_view raw_after_hdrs = view.substr(hdr_end + 4);

        if (is_chunked) {
            bool incomplete = false;
            size_t consumed = 0;
            if (decode_http_chunked(raw_after_hdrs, reused_req.raw_body, incomplete, &consumed)) {
                body_ready = true;
                req_wire_len = hdr_end + 4 + consumed;
            } else if (!incomplete) {
                bad_chunked = true;
            }
        } else {
            size_t content_len = 0;
            if (auto cl = reused_req.headers.find("content-length"); cl != reused_req.headers.end()) {
                std::string_view cls = trim_sv(cl->second);
                size_t parsed = 0;
                auto [p, ec] = std::from_chars(cls.data(), cls.data() + cls.size(), parsed);
                if (ec == std::errc{} && p == cls.data() + cls.size()) content_len = parsed;
            }
            if (content_len > kMaxRequestBodyBytes) {
                body_too_large = true;
            } else if (raw_after_hdrs.size() >= content_len) {
                reused_req.raw_body.assign(raw_after_hdrs.data(), content_len);
                body_ready = true;
                req_wire_len = hdr_end + 4 + content_len;
            }
        }

        if (!body_ready && !body_too_large && !bad_chunked) {
            auto exp = reused_req.headers.find("expect");
            if (!c.sent_continue && exp != reused_req.headers.end() &&
                contains_icase(exp->second, "100-continue")) {
                static constexpr char kCont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                ssize_t ign = safe_send(fd, kCont, sizeof(kCont) - 1);
                (void)ign;
                c.sent_continue = true;
            }
            return !eof_or_err;
        }

        HttpResponse resp;
        bool is_aria2 = (reused_req.path == "/jsonrpc" || reused_req.path == "/jsonrpc/" || reused_req.path == "/rpc");
        bool is_tr = (reused_req.path == "/transmission/rpc" || reused_req.path == "/transmission/rpc/");
        bool keep = !body_too_large && !bad_chunked && !eof_or_err &&
                    (c.req_count + 1 < kKeepAliveMaxReqs) && wants_keep_alive(reused_proto, reused_req.headers);

        if (body_too_large) {
            resp.status_code = 413;
            resp.body = R"({"error":"Payload too large"})";
        } else if (bad_chunked) {
            resp.status_code = 400;
            resp.body = R"({"error":"Invalid chunked encoding"})";
        } else if (reused_req.method == "OPTIONS") {
            resp.status_code = 204;
            resp.extra_headers["Access-Control-Allow-Methods"] = "GET, POST, PATCH, DELETE, OPTIONS";
            resp.extra_headers["Access-Control-Allow-Headers"] =
                "Authorization, Content-Type, X-Transmission-Session-Id";
        } else {
            bool authed = false;
            if (auto ah = reused_req.headers.find("authorization"); ah != reused_req.headers.end()) {
                authed = check_auth(ah->second);
            }

            if (!is_aria2 && !authed) {
                resp.status_code = 401;
                resp.body = R"({"error":"Unauthorized"})";
                resp.extra_headers["WWW-Authenticate"] =
                    is_tr ? R"(Basic realm="flowingside")"
                          : R"(Bearer realm="flowingside", Basic realm="flowingside")";
            } else if (is_tr &&
                       (!reused_req.headers.contains("x-transmission-session-id") ||
                        reused_req.headers["x-transmission-session-id"] != session_id_)) {
                resp.status_code = 409;
                resp.content_type = "text/html; charset=UTF-8";
                resp.extra_headers["X-Transmission-Session-Id"] = session_id_;
                resp.body = "<h1>409: Conflict</h1><p>X-Transmission-Session-Id: " +
                            session_id_ + "</p>";
            } else {
                reused_req.http_authed = authed;
                resp = dispatch_(reused_req);
                if (is_tr) {
                    resp.extra_headers["X-Transmission-Session-Id"] = session_id_;
                }
            }
        }

        if (req_wire_len > 0) c.consume_in(req_wire_len);
        c.sent_continue = false;
        ++c.req_count;
        send_response_fast(fd, c, resp, keep);
        if (!c.want_write && !c.keep_alive) return false;
        return true;
    };

    auto handle_conn_io = [&](int fd, bool ev_in, bool ev_out, bool ev_err_hup, int64_t now) {
        auto it = conns.find(fd);
        if (it == conns.end()) return;
        Conn& c = it->second;

        if (ev_err_hup && !ev_in && !c.want_write) {
            close_conn(fd);
            return;
        }
        if (ev_in && !c.want_write) {
            char recv_buf[16384];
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
            while (true) {
                const size_t before = c.in_avail();
                if (!try_process_request(fd, c, eof_or_err)) {
                    close_conn(fd);
                    return;
                }
                if (c.want_write || c.in_avail() == 0 || c.in_avail() == before ||
                    c.in_view().find("\r\n\r\n") == std::string_view::npos) {
                    break;
                }
            }
        }
        if (auto wit = conns.find(fd); wit != conns.end() && wit->second.want_write && (ev_out || wit->second.out_off == 0)) {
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
                return;
            }
            if (wc.out_off >= wc.out_buf.size()) {
                wc.out_buf.clear();
                wc.out_off = 0;
                wc.want_write = false;
                if (!wc.keep_alive) {
                    close_conn(fd);
                    return;
                }
                while (wc.in_avail() > 0 && wc.in_view().find("\r\n\r\n") != std::string_view::npos) {
                    const size_t before = wc.in_avail();
                    if (!try_process_request(fd, wc, false)) {
                        close_conn(fd);
                        return;
                    }
                    if (wc.want_write || wc.in_avail() == before) break;
                }
            }
        }
#if defined(__linux__)
        if (auto sit = conns.find(fd); sit != conns.end()) ep_sync(fd, sit->second);
#endif
    };

    int64_t last_idle_check_ms = now_ms();
    while (running_.load()) {
#if defined(__linux__)
        if (epfd >= 0) {
            int n = ::epoll_wait(epfd, events.data(), static_cast<int>(events.size()), 500);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            int64_t now = now_ms();
            for (int i = 0; i < n; ++i) {
                int fd = events[i].data.fd;
                uint32_t ev = events[i].events;
                if (fd == wake_pipe_[0]) {
                    char drain[64];
                    while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
                } else if (fd == listen_fd_) {
                    while (true) {
                        int cfd = ::accept(listen_fd_, nullptr, nullptr);
                        if (cfd < 0) break;
                        set_nonblock_cloexec(cfd);
                        tune_tcp_socket(cfd);
                        Conn nc;
                        nc.last_active_ms = now;
                        auto [ins, _] = conns.emplace(cfd, std::move(nc));
                        ep_sync(cfd, ins->second);
                    }
                } else {
                    handle_conn_io(fd, (ev & EPOLLIN) != 0, (ev & EPOLLOUT) != 0,
                                   (ev & (EPOLLERR | EPOLLHUP)) != 0, now);
                }
            }
            if (now - last_idle_check_ms >= 1000) {
                last_idle_check_ms = now;
                idle_close.clear();
                for (const auto& [fd, c] : conns) {
                    if (now - c.last_active_ms >= kKeepAliveIdleMs) idle_close.push_back(fd);
                }
                for (int fd : idle_close) close_conn(fd);
            }
            continue;
        }
#else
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
                    conns.emplace(cfd, std::move(nc));
                }
            }
            for (size_t i = 2; i < pfds.size(); ++i) {
                short rev = pfds[i].revents;
                if (rev == 0) continue;
                handle_conn_io(pfds[i].fd, (rev & POLLIN) != 0, (rev & POLLOUT) != 0,
                               (rev & (POLLERR | POLLNVAL | POLLHUP)) != 0, now);
            }
        }

        if (now - last_idle_check_ms >= 1000) {
            last_idle_check_ms = now;
            idle_close.clear();
            for (const auto& [fd, c] : conns) {
                if (now - c.last_active_ms >= kKeepAliveIdleMs) idle_close.push_back(fd);
            }
            for (int fd : idle_close) close_conn(fd);
        }
#endif
    }
    for (auto& [fd, _] : conns) ::close(fd);
#if defined(__linux__)
    if (epfd >= 0) ::close(epfd);
#endif
}

}  // namespace fs_app
