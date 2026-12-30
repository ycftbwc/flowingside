#include "sftp_engine.hpp"
#include "common.hpp"
#include "disk_writer.hpp"
#include "segment_checkpointer.hpp"

#include <arpa/inet.h>
#include <libssh2.h>
#include <libssh2_sftp.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace fs_app {

namespace {

struct SftpUrl {
    std::string user;
    std::string pass;
    std::string host;
    int port = 22;
    std::string remote_path;
    bool valid = false;
};

SftpUrl parse_sftp_url(const std::string& url) {
    SftpUrl u;
    if (!starts_with_icase(url, "sftp://")) return u;
    std::string rest = url.substr(7);
    size_t slash = rest.find('/');
    if (slash == std::string::npos) return u;
    std::string auth = rest.substr(0, slash);
    u.remote_path = url_decode(rest.substr(slash));

    size_t at = auth.rfind('@');
    std::string hostport = auth;
    if (at != std::string::npos) {
        std::string userpass = auth.substr(0, at);
        hostport = auth.substr(at + 1);
        size_t colon = userpass.find(':');
        if (colon != std::string::npos) {
            u.user = url_decode(userpass.substr(0, colon));
            u.pass = url_decode(userpass.substr(colon + 1));
        } else {
            u.user = url_decode(userpass);
        }
    }
    if (u.user.empty()) {
        if (const char* env_u = std::getenv("USER"); env_u && *env_u) u.user = env_u;
        else u.user = "anonymous";
    }

    if (!hostport.empty() && hostport.front() == '[') {
        size_t close = hostport.find(']');
        if (close == std::string::npos) return u;
        u.host = hostport.substr(1, close - 1);
        if (close + 1 < hostport.size() && hostport[close + 1] == ':') {
            u.port = std::stoi(hostport.substr(close + 2));
        }
    } else {
        size_t colon = hostport.rfind(':');
        if (colon != std::string::npos) {
            u.host = hostport.substr(0, colon);
            try {
                u.port = std::stoi(hostport.substr(colon + 1));
            } catch (...) {
                return u;
            }
        } else {
            u.host = hostport;
        }
    }
    u.valid = !u.host.empty() && !u.remote_path.empty() && u.port > 0 && u.port <= 65535;
    return u;
}

struct ResolvedEndpoint {
    sockaddr_storage addr {};
    socklen_t addrlen = 0;
    int family = AF_UNSPEC;
    int socktype = SOCK_STREAM;
    int protocol = 0;
    std::string ip;
    bool valid = false;
};

ResolvedEndpoint resolve_tcp_endpoint(const std::string& host, int port, std::string& err) {
    ResolvedEndpoint ep;
    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    std::string port_s = std::to_string(port);
    int rc = ::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
    if (rc != 0 || !res) {
        err = std::string("DNS failed: ") + gai_strerror(rc);
        return ep;
    }
    std::memcpy(&ep.addr, res->ai_addr, res->ai_addrlen);
    ep.addrlen = res->ai_addrlen;
    ep.family = res->ai_family;
    ep.socktype = res->ai_socktype;
    ep.protocol = res->ai_protocol;
    char buf[INET6_ADDRSTRLEN] = {};
    ::getnameinfo(res->ai_addr, res->ai_addrlen, buf, sizeof(buf), nullptr, 0, NI_NUMERICHOST);
    ep.ip = buf;
    ep.valid = true;
    ::freeaddrinfo(res);
    return ep;
}

int connect_tcp_resolved(const ResolvedEndpoint& ep, const std::string& host, int port, std::string& err) {
    int sock = ::socket(ep.family, ep.socktype, ep.protocol);
    if (sock >= 0 && ::connect(sock, reinterpret_cast<const sockaddr*>(&ep.addr), ep.addrlen) == 0) {
        return sock;
    }
    if (sock >= 0) ::close(sock);
    err = "TCP connect failed to " + host + ":" + std::to_string(port);
    return -1;
}

int connect_tcp(const std::string& host, int port, std::string& resolved_ip, std::string& err) {
    ResolvedEndpoint ep = resolve_tcp_endpoint(host, port, err);
    if (!ep.valid) return -1;
    resolved_ip = ep.ip;
    return connect_tcp_resolved(ep, host, port, err);
}

struct SftpConn {
    int sock = -1;
    LIBSSH2_SESSION* session = nullptr;
    LIBSSH2_SFTP* sftp = nullptr;
    std::string resolved_ip;

    ~SftpConn() { close(); }
    void close() {
        if (sftp) { libssh2_sftp_shutdown(sftp); sftp = nullptr; }
        if (session) {
            libssh2_session_disconnect(session, "Normal Shutdown");
            libssh2_session_free(session);
            session = nullptr;
        }
        if (sock >= 0) { ::close(sock); sock = -1; }
    }
};

bool open_sftp_conn(const SftpUrl& u, SftpConn& c, std::string& err, const ResolvedEndpoint* cached_ep = nullptr) {
    if (cached_ep && cached_ep->valid) {
        c.resolved_ip = cached_ep->ip;
        c.sock = connect_tcp_resolved(*cached_ep, u.host, u.port, err);
    } else {
        c.sock = connect_tcp(u.host, u.port, c.resolved_ip, err);
    }
    if (c.sock < 0) return false;
    tune_tcp_socket(c.sock, 4 * 1024 * 1024, 0);

    c.session = libssh2_session_init();
    if (!c.session) { err = "libssh2_session_init failed"; return false; }
    libssh2_session_set_blocking(c.session, 1);
    libssh2_session_set_timeout(c.session, 30000);
    libssh2_session_flag(c.session, LIBSSH2_FLAG_COMPRESS, 0);
    static constexpr const char kFastCiphers[] =
        "aes128-gcm@openssh.com,chacha20-poly1305@openssh.com,aes128-ctr,aes256-gcm@openssh.com,aes256-ctr";
    libssh2_session_method_pref(c.session, LIBSSH2_METHOD_CRYPT_CS, kFastCiphers);
    libssh2_session_method_pref(c.session, LIBSSH2_METHOD_CRYPT_SC, kFastCiphers);

    if (libssh2_session_handshake(c.session, c.sock) != 0) {
        char* msg = nullptr;
        libssh2_session_last_error(c.session, &msg, nullptr, 0);
        err = std::string("SSH handshake failed: ") + (msg ? msg : "unknown");
        return false;
    }

    bool authed = false;
    if (!u.pass.empty()) {
        if (libssh2_userauth_password(c.session, u.user.c_str(), u.pass.c_str()) == 0) {
            authed = true;
        }
    }

    if (!authed) {
        LIBSSH2_AGENT* agent = libssh2_agent_init(c.session);
        if (agent && libssh2_agent_connect(agent) == 0) {
            if (libssh2_agent_list_identities(agent) == 0) {
                struct libssh2_agent_publickey* id = nullptr;
                struct libssh2_agent_publickey* prev = nullptr;
                while (libssh2_agent_get_identity(agent, &id, prev) == 0) {
                    if (libssh2_agent_userauth(agent, u.user.c_str(), id) == 0) {
                        authed = true;
                        break;
                    }
                    prev = id;
                }
            }
            libssh2_agent_disconnect(agent);
        }
        if (agent) libssh2_agent_free(agent);
    }

    if (!authed) {
        if (const char* home = std::getenv("HOME"); home && *home) {
            std::filesystem::path ssh_dir = std::filesystem::path(home) / ".ssh";
            for (const char* key_name : {"id_ed25519", "id_ecdsa", "id_rsa"}) {
                auto priv = ssh_dir / key_name;
                auto pub = ssh_dir / (std::string(key_name) + ".pub");
                if (std::filesystem::exists(priv)) {
                    const char* pub_c = std::filesystem::exists(pub) ? pub.c_str() : nullptr;
                    if (libssh2_userauth_publickey_fromfile(c.session, u.user.c_str(),
                                                            pub_c, priv.c_str(), nullptr) == 0) {
                        authed = true;
                        break;
                    }
                }
            }
        }
    }

    if (!authed && u.pass.empty()) {
        if (libssh2_userauth_password(c.session, u.user.c_str(), "") == 0) authed = true;
    }

    if (!authed) {
        err = "SFTP authentication failed";
        return false;
    }

    c.sftp = libssh2_sftp_init(c.session);
    if (!c.sftp) {
        err = "libssh2_sftp_init failed";
        return false;
    }
    return true;
}

}  // namespace

SftpEngine::SftpEngine(CacheDB& db) : db_(db) {
    static std::once_flag once;
    std::call_once(once, [] { libssh2_init(0); });
}

SftpEngine::~SftpEngine() = default;

Json SftpEngine::probe(const std::string& url, bool force_live) {
    if (!force_live) {
        if (auto cached = db_.get_url_meta(url)) {
            Json j = Json::object();
            j["kind"] = "sftp";
            j["url"] = cached->url;
            j["protocol"] = "sftp";
            j["content_length"] = cached->content_length;
            j["accept_ranges"] = cached->accept_ranges;
            j["filename"] = cached->filename;
            j["resolved_ips"] = cached->resolved_ips;
            j["rtt_ms"] = cached->rtt_ms;
            j["probed_at"] = cached->probed_at;
            j["cache_hit"] = true;
            return j;
        }
    }

    SftpUrl su = parse_sftp_url(url);
    if (!su.valid) {
        Json e = Json::object();
        e["error"] = "Invalid SFTP URL";
        return e;
    }

    int64_t t0 = now_ms();
    SftpConn conn;
    std::string err;
    if (!open_sftp_conn(su, conn, err)) {
        Json e = Json::object();
        e["error"] = err;
        return e;
    }

    LIBSSH2_SFTP_ATTRIBUTES attrs {};
    if (libssh2_sftp_stat(conn.sftp, su.remote_path.c_str(), &attrs) != 0) {
        Json e = Json::object();
        e["error"] = "SFTP stat failed for " + su.remote_path;
        return e;
    }

    double rtt = static_cast<double>(now_ms() - t0);
    std::string fname = std::filesystem::path(su.remote_path).filename().string();
    if (fname.empty()) fname = "download";

    UrlMetaRecord rec;
    rec.url = url;
    rec.final_url = url;
    rec.protocol = "sftp";
    rec.status_code = 200;
    rec.content_length = (attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) ? static_cast<int64_t>(attrs.filesize) : -1;
    rec.accept_ranges = true;
    rec.filename = sanitize_name(fname);
    rec.resolved_ips = conn.resolved_ip;
    rec.rtt_ms = rtt;
    rec.probed_at = now_unix();
    db_.upsert_url_meta(rec);

    Json j = Json::object();
    j["kind"] = "sftp";
    j["url"] = url;
    j["protocol"] = "sftp";
    j["content_length"] = rec.content_length;
    j["accept_ranges"] = true;
    j["filename"] = rec.filename;
    j["resolved_ips"] = rec.resolved_ips;
    j["rtt_ms"] = rec.rtt_ms;
    j["probed_at"] = rec.probed_at;
    j["cache_hit"] = false;
    return j;
}

bool SftpEngine::download(const TaskRecord& task,
                          const std::filesystem::path& output_dir,
                          std::atomic<bool>& pause_flag,
                          std::atomic<bool>& cancel_flag,
                          const std::function<void(const DirectProgress&)>& on_progress,
                          std::string& err) {
    SftpUrl su = parse_sftp_url(task.source);
    if (!su.valid) {
        err = "Invalid SFTP URL";
        return false;
    }

    Json pinfo = probe(task.source, false);
    if (pinfo.contains("error") || (now_unix() - pinfo.get("probed_at").as_int(0)) > 60) {
        pinfo = probe(task.source, true);
    }
    if (pinfo.contains("error")) {
        err = pinfo.get("error").as_string();
        return false;
    }
    int64_t cl = pinfo.get("content_length").as_int(-1);
    uint64_t total_size = cl > 0 ? static_cast<uint64_t>(cl) : 0;
    std::string fname = !task.output_filename.empty()
                            ? sanitize_name(task.output_filename)
                            : pinfo.get("filename").as_string_or("download");
    std::filesystem::path out_file = output_dir / fname;

    auto existing = db_.get_segments(task.id);
    bool is_resume = !existing.empty() && total_size > 0 && std::filesystem::exists(out_file);
    if (is_resume) {
        uint64_t saved_total = 0;
        for (const auto& s : existing) saved_total = std::max(saved_total, s.end_byte + 1);
        if (saved_total != total_size) is_resume = false;  // remote file changed: never splice versions
    }

    DiskWriter writer;
    if (!writer.open(out_file, total_size, !is_resume, err)) {
        return false;
    }

    struct SegState {
        int idx = 0;
        uint64_t start = 0;
        std::atomic<uint64_t> pos{0};
        std::atomic<uint64_t> end{0};
        std::atomic<bool> done{false};

        SegState(int i, uint64_t s, uint64_t p, uint64_t e, bool d)
            : idx(i), start(s), pos(p), end(e), done(d) {}
    };

    std::mutex seg_mu;
    std::deque<SegState> segs;
    constexpr int kMaxConns = 8;
    constexpr uint64_t kMultiThreshold = 512ULL * 1024;
    if (is_resume) {
        for (const auto& s : existing) {
            segs.emplace_back(s.seg_idx, s.start_byte, s.pos_byte, s.end_byte, s.status == "done");
        }
    } else if (total_size >= kMultiThreshold) {
        int n = std::min<int>(kMaxConns, std::max<int>(1, static_cast<int>(total_size / (256 * 1024))));
        uint64_t chunk = total_size / static_cast<uint64_t>(n);
        for (int i = 0; i < n; ++i) {
            uint64_t st = static_cast<uint64_t>(i) * chunk;
            uint64_t en = (i == n - 1) ? (total_size - 1) : (st + chunk - 1);
            segs.emplace_back(i, st, st, en, false);
        }
    } else {
        segs.emplace_back(0, 0, 0, total_size > 0 ? total_size - 1 : UINT64_MAX, false);
    }

    std::string dns_err;
    ResolvedEndpoint resolved_ep = resolve_tcp_endpoint(su.host, su.port, dns_err);

    std::atomic<bool> failed{false};
    std::string fail_msg;
    std::mutex err_mu;
    std::mutex done_mu;
    std::condition_variable done_cv;

    int num_workers = (total_size >= kMultiThreshold) ? std::min<int>(kMaxConns, static_cast<int>(segs.size())) : 1;
    std::atomic<int> active_workers{num_workers};
    std::vector<std::thread> threads;

    auto worker_fn = [&](int worker_idx) {
        struct WorkerFinishGuard {
            std::atomic<int>& active;
            std::mutex& mu;
            std::condition_variable& cv;
            ~WorkerFinishGuard() {
                if (active.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::lock_guard<std::mutex> lk(mu);
                    cv.notify_all();
                }
            }
        } finish_guard{active_workers, done_mu, done_cv};

        SftpConn conn;
        std::string werr;
        // Servers commonly drop some of several parallel logins (sshd MaxStartups): the others take over
        // the work, and the coverage check at the end catches the case where nobody could
        if (!open_sftp_conn(su, conn, werr, resolved_ep.valid ? &resolved_ep : nullptr)) {
            std::lock_guard<std::mutex> lk(err_mu);
            if (fail_msg.empty()) fail_msg = werr;
            return;
        }
        LIBSSH2_SFTP_HANDLE* fh = libssh2_sftp_open(conn.sftp, su.remote_path.c_str(), LIBSSH2_FXF_READ, 0);
        if (!fh) {
            std::lock_guard<std::mutex> lk(err_mu);
            if (fail_msg.empty()) fail_msg = "libssh2_sftp_open failed";
            return;
        }

        // 1,020,000 bytes = 34 * 30,000 (aligned to libssh2 MAX_SFTP_READ_SIZE)
        std::vector<char> buf(1020000);
        while (!pause_flag.load() && !cancel_flag.load() && !failed.load()) {
            SegState* seg = nullptr;
            uint64_t cur_pos = 0;
            uint64_t cur_end = 0;
            {
                std::lock_guard<std::mutex> lk(seg_mu);
                if (worker_idx < static_cast<int>(segs.size()) && !segs[worker_idx].done.load(std::memory_order_relaxed) &&
                    segs[worker_idx].pos.load(std::memory_order_relaxed) <= segs[worker_idx].end.load(std::memory_order_relaxed)) {
                    seg = &segs[worker_idx];
                } else {
                    SegState* best = nullptr;
                    uint64_t best_rem = 0;
                    for (auto& s : segs) {
                        uint64_t sp = s.pos.load(std::memory_order_relaxed);
                        uint64_t se = s.end.load(std::memory_order_relaxed);
                        if (!s.done.load(std::memory_order_relaxed) && se >= sp) {
                            uint64_t rem = se - sp + 1;
                            if (rem > best_rem) {
                                best_rem = rem;
                                best = &s;
                            }
                        }
                    }
                    if (best && best_rem >= 512 * 1024) {
                        uint64_t bp = best->pos.load(std::memory_order_relaxed);
                        uint64_t old_end = best->end.load(std::memory_order_relaxed);
                        uint64_t mid = bp + best_rem / 2;
                        best->end.store(mid, std::memory_order_release);
                        int new_idx = static_cast<int>(segs.size());
                        segs.emplace_back(new_idx, mid + 1, mid + 1, old_end, false);
                        seg = &segs.back();
                    } else if (best && best->pos.load(std::memory_order_relaxed) == best->start) {
                        seg = best;
                    }
                }
                if (!seg) break;
                cur_pos = seg->pos.load(std::memory_order_relaxed);
                cur_end = seg->end.load(std::memory_order_relaxed);
            }

            libssh2_sftp_seek64(fh, cur_pos);
            while (!pause_flag.load() && !cancel_flag.load() && !failed.load()) {
                uint64_t limit = (cur_end == UINT64_MAX) ? buf.size() : std::min<uint64_t>(buf.size(), cur_end - cur_pos + 1);
                if (limit == 0) break;
                ssize_t n = libssh2_sftp_read(fh, buf.data(), static_cast<size_t>(limit));
                if (n == 0) {
                    if (cur_end != UINT64_MAX) {
                        std::lock_guard<std::mutex> lk(err_mu);
                        fail_msg = "Remote file ended early";
                        failed.store(true);
                        break;
                    }
                    seg->done.store(true, std::memory_order_release);
                    break;
                }
                if (n < 0) {
                    std::lock_guard<std::mutex> lk(err_mu);
                    fail_msg = "libssh2_sftp_read failed";
                    failed.store(true);
                    break;
                }
                std::string w_err;
                if (!writer.write_at(cur_pos, buf.data(), static_cast<size_t>(n), w_err)) {
                    std::lock_guard<std::mutex> lk(err_mu);
                    fail_msg = w_err;
                    failed.store(true);
                    break;
                }
                cur_pos += static_cast<uint64_t>(n);
                seg->pos.store(cur_pos, std::memory_order_release);
                cur_end = seg->end.load(std::memory_order_acquire);
                if (cur_end != UINT64_MAX && cur_pos > cur_end) {
                    seg->done.store(true, std::memory_order_release);
                    break;
                }
            }
        }
        libssh2_sftp_close(fh);
    };

    auto snapshot_segments = [&]() {
        std::vector<SegmentRecord> recs;
        std::lock_guard<std::mutex> lk(seg_mu);
        recs.reserve(segs.size());
        for (const auto& s : segs) {
            recs.push_back({task.id, s.idx, task.source, s.start,
                            s.pos.load(std::memory_order_acquire),
                            s.end.load(std::memory_order_relaxed),
                            s.done.load(std::memory_order_relaxed) ? "done" : "active", 0});
        }
        return recs;
    };
    std::optional<SegmentCheckpointer> checkpointer;
    if (total_size > 0) checkpointer.emplace(db_, writer, task.id);

    for (int i = 0; i < num_workers; ++i) {
        threads.emplace_back(worker_fn, i);
    }

    auto last_report = std::chrono::steady_clock::now();
    auto last_ckpt = last_report;
    uint64_t last_bytes = 0;
    uint64_t last_ckpt_bytes = 0;
    while (true) {
        bool any_alive = false;
        uint64_t dl = 0;
        {
            std::lock_guard<std::mutex> lk(seg_mu);
            for (const auto& s : segs) {
                uint64_t sp = s.pos.load(std::memory_order_relaxed);
                uint64_t se = s.end.load(std::memory_order_relaxed);
                dl += (sp > s.start) ? (sp - s.start) : 0;
                if (!s.done.load(std::memory_order_relaxed) && sp <= se) any_alive = true;
            }
        }
        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - last_report).count();
        if (dt >= 0.5) {
            double spd = (dl >= last_bytes && dt > 0.0) ? (dl - last_bytes) / dt : 0.0;
            last_bytes = dl;
            last_report = now;
            if (on_progress) {
                DirectProgress dp;
                dp.task_id = task.id;
                dp.status = "downloading";
                dp.total_bytes = total_size;
                dp.downloaded_bytes = dl;
                dp.speed_bps = spd;
                dp.eta_seconds = (spd > 1.0 && total_size > dl) ? static_cast<int64_t>((total_size - dl) / spd) : -1;
                dp.final_filename = fname;
                on_progress(dp);
            }
        }
        if (std::chrono::duration<double>(now - last_ckpt).count() >= 2.0) {
            if (dl != last_ckpt_bytes && checkpointer && checkpointer->submit(snapshot_segments())) {
                last_ckpt_bytes = dl;
            }
            last_ckpt = now;
        }
        if (!any_alive || pause_flag.load() || cancel_flag.load() || failed.load() ||
            active_workers.load(std::memory_order_acquire) <= 0) break;
        std::unique_lock<std::mutex> dlk(done_mu);
        done_cv.wait_for(dlk, std::chrono::milliseconds(100), [&] {
            return active_workers.load(std::memory_order_acquire) <= 0 ||
                   pause_flag.load() || cancel_flag.load() || failed.load();
        });
    }

    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }

    if (checkpointer) checkpointer->stop();
    std::string flush_err;
    const bool close_ok = writer.close(flush_err);
    const bool interrupted = pause_flag.load() || cancel_flag.load();
    uint64_t missing = 0;
    for (const auto& s : segs) {
        const uint64_t sp = s.pos.load();
        const uint64_t se = s.end.load();
        if (!s.done.load() && sp <= se) missing += (se == UINT64_MAX) ? 1 : se - sp + 1;
    }
    if (!close_ok) {
        err = flush_err;
        return false;  // saved positions may cover lost bytes: the last synced checkpoint stays valid
    }
    if (failed.load() || interrupted || missing > 0) {
        if (total_size > 0) db_.replace_segments(task.id, snapshot_segments());
        if (!interrupted || failed.load()) err = fail_msg.empty() ? "SFTP download incomplete" : fail_msg;
        return false;
    }

    db_.clear_segments(task.id);
    if (on_progress) {
        DirectProgress dp;
        dp.task_id = task.id;
        dp.status = "completed";
        dp.total_bytes = total_size ? total_size : last_bytes;
        dp.downloaded_bytes = dp.total_bytes;
        dp.speed_bps = 0.0;
        dp.eta_seconds = 0;
        dp.final_filename = fname;
        on_progress(dp);
    }
    return true;
}

}  // namespace fs_app
