#include "direct_engine.hpp"
#include "common.hpp"
#include "disk_writer.hpp"
#include "segment_checkpointer.hpp"
#include "version.hpp"

#include <curl/curl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

namespace fs_app {

namespace {

int curl_sockopt_cb(void*, curl_socket_t curlfd, curlsocktype) {
#ifdef TCP_QUICKACK
    int one = 1;
    ::setsockopt(curlfd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#else
    (void)curlfd;
#endif
    return CURL_SOCKOPT_OK;
}

std::string parse_content_disposition_filename(const std::string& cd) {
    // Look for filename*=UTF-8''... first, then filename="..."
    std::string lower = to_lower(cd);
    size_t pos = lower.find("filename*=");
    if (pos != std::string::npos) {
        std::string val = trim(cd.substr(pos + 10));
        size_t semi = val.find(';');
        if (semi != std::string::npos) val.resize(semi);
        size_t q2 = val.find("''");
        if (q2 != std::string::npos) val = val.substr(q2 + 2);
        val = url_decode(val);
        if (!val.empty()) return sanitize_name(val);
    }
    pos = lower.find("filename=");
    if (pos != std::string::npos) {
        std::string val = trim(cd.substr(pos + 9));
        size_t semi = val.find(';');
        if (semi != std::string::npos) val.resize(semi);
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
            val = val.substr(1, val.size() - 2);
        }
        val = url_decode(val);
        if (!val.empty()) return sanitize_name(val);
    }
    return "";
}

std::string http_version_string(long v) {
    switch (v) {
        case CURL_HTTP_VERSION_1_0: return "HTTP/1.0";
        case CURL_HTTP_VERSION_1_1: return "HTTP/1.1";
        case CURL_HTTP_VERSION_2_0: return "HTTP/2";
        case CURL_HTTP_VERSION_3: return "HTTP/3";
        default: return "HTTP";
    }
}

int default_port_for_scheme(const std::string& scheme) {
    if (scheme == "https") return 443;
    if (scheme == "http") return 80;
    if (scheme == "ftps") return 990;
    if (scheme == "ftp") return 21;
    return 80;
}

size_t probe_header_cb(char* buf, size_t size, size_t nitems, void* ud) {
    auto* hdrs = static_cast<Json*>(ud);
    size_t n = size * nitems;
    std::string k, v;
    if (parse_http_header_line(std::string_view(buf, n), k, v)) {
        (*hdrs)[k] = std::move(v);
    }
    return n;
}

size_t discard_write_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    return size * nmemb;
}

struct MemFetchCtx {
    std::string* body;
    std::string* etag;
    std::string* last_mod;
};

size_t mem_write_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* ctx = static_cast<MemFetchCtx*>(ud);
    size_t n = size * nmemb;
    if (ctx->body->size() + n > 64 * 1024 * 1024) return 0;
    ctx->body->append(ptr, n);
    return n;
}

size_t mem_hdr_cb(char* ptr, size_t size, size_t nitems, void* ud) {
    auto* ctx = static_cast<MemFetchCtx*>(ud);
    size_t n = size * nitems;
    std::string k, v;
    if (parse_http_header_line(std::string_view(ptr, n), k, v)) {
        if (k == "etag" && ctx->etag) *ctx->etag = std::move(v);
        else if (k == "last-modified" && ctx->last_mod) *ctx->last_mod = std::move(v);
    }
    return n;
}

}  // namespace

struct DirectEngine::Impl {
    CacheDB& db;
    CURLSH* share = nullptr;
    std::mutex share_dns_mu;
    std::mutex share_ssl_mu;
    std::mutex share_conn_mu;
    std::string altsvc_path;

    explicit Impl(CacheDB& d) : db(d) {
        static std::once_flag once;
        std::call_once(once, [] { curl_global_init(CURL_GLOBAL_ALL); });

        share = curl_share_init();
        curl_share_setopt(share, CURLSHOPT_USERDATA, this);
        curl_share_setopt(share, CURLSHOPT_LOCKFUNC, +[](CURL*, curl_lock_data data, curl_lock_access, void* ud) {
            auto* self = static_cast<Impl*>(ud);
            if (data == CURL_LOCK_DATA_DNS) self->share_dns_mu.lock();
            else if (data == CURL_LOCK_DATA_SSL_SESSION) self->share_ssl_mu.lock();
            else if (data == CURL_LOCK_DATA_CONNECT) self->share_conn_mu.lock();
        });
        curl_share_setopt(share, CURLSHOPT_UNLOCKFUNC, +[](CURL*, curl_lock_data data, void* ud) {
            auto* self = static_cast<Impl*>(ud);
            if (data == CURL_LOCK_DATA_DNS) self->share_dns_mu.unlock();
            else if (data == CURL_LOCK_DATA_SSL_SESSION) self->share_ssl_mu.unlock();
            else if (data == CURL_LOCK_DATA_CONNECT) self->share_conn_mu.unlock();
        });
        curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
        curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT);

        altsvc_path = (cache_dir() / "altsvc.txt").string();
    }

    ~Impl() {
        if (share) {
            curl_share_cleanup(share);
            share = nullptr;
        }
    }

    void configure_easy_common(CURL* easy, const std::string& url,
                               bool allow_compression = true, bool enable_altsvc = false) {
        curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
        curl_easy_setopt(easy, CURLOPT_SHARE, share);
        curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L);
        curl_easy_setopt(easy, CURLOPT_USERAGENT, kUserAgent);
        curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(easy, CURLOPT_BUFFERSIZE, 512L * 1024L);
        curl_easy_setopt(easy, CURLOPT_DNS_CACHE_TIMEOUT, 300L);
        curl_easy_setopt(easy, CURLOPT_TCP_NODELAY, 1L);
        curl_easy_setopt(easy, CURLOPT_TCP_KEEPALIVE, 1L);
#ifdef CURLOPT_TCP_KEEPIDLE
        curl_easy_setopt(easy, CURLOPT_TCP_KEEPIDLE, 30L);
#endif
#ifdef CURLOPT_TCP_KEEPINTVL
        curl_easy_setopt(easy, CURLOPT_TCP_KEEPINTVL, 15L);
#endif
        curl_easy_setopt(easy, CURLOPT_SOCKOPTFUNCTION, curl_sockopt_cb);
        curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, allow_compression ? "" : nullptr);
        if (starts_with_icase(url, "https://")) {
            static const bool has_h3 = []() {
#ifdef CURL_VERSION_HTTP3
                const curl_version_info_data* v = curl_version_info(CURLVERSION_NOW);
                return v && (v->features & CURL_VERSION_HTTP3) != 0;
#else
                return false;
#endif
            }();
            if (has_h3) {
                curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_3);
                if (enable_altsvc) {
                    curl_easy_setopt(easy, CURLOPT_ALTSVC, altsvc_path.c_str());
                    curl_easy_setopt(easy, CURLOPT_ALTSVC_CTRL,
                                     static_cast<long>(CURLALTSVC_H1 | CURLALTSVC_H2 | CURLALTSVC_H3));
                }
            } else {
                curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
                if (enable_altsvc) {
                    curl_easy_setopt(easy, CURLOPT_ALTSVC, altsvc_path.c_str());
                    curl_easy_setopt(easy, CURLOPT_ALTSVC_CTRL,
                                     static_cast<long>(CURLALTSVC_H1 | CURLALTSVC_H2));
                }
            }
        } else if (starts_with_icase(url, "http://")) {
            curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        }
    }
};

DirectEngine::DirectEngine(CacheDB& db) : impl_(std::make_unique<Impl>(db)) {}
DirectEngine::~DirectEngine() = default;

void DirectEngine::configure_easy(void* curl_easy, const std::string& url,
                                  bool allow_compression, bool enable_altsvc) const {
    impl_->configure_easy_common(static_cast<CURL*>(curl_easy), url, allow_compression, enable_altsvc);
}

std::vector<bool> DirectEngine::fetch_memory_batch(const std::vector<std::string>& urls,
                                                   std::vector<std::string>& out_bodies,
                                                   std::string* first_err) {
    out_bodies.assign(urls.size(), "");
    std::vector<bool> ok(urls.size(), false);
    if (urls.empty()) return ok;

    CURLM* multi = curl_multi_init();
    if (!multi) {
        if (first_err) *first_err = "curl_multi_init failed";
        return ok;
    }
    curl_multi_setopt(multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
    curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, 32L);

    struct BatchItem {
        size_t idx = 0;
        MemFetchCtx ctx{};
        CURL* easy = nullptr;
    };
    std::vector<BatchItem> items(urls.size());
    for (size_t i = 0; i < urls.size(); ++i) {
        items[i].idx = i;
        items[i].ctx = {&out_bodies[i], nullptr, nullptr};
        CURL* e = curl_easy_init();
        if (!e) continue;
        items[i].easy = e;
        impl_->configure_easy_common(e, urls[i], true);
        curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, 25000L);
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, mem_write_cb);
        curl_easy_setopt(e, CURLOPT_WRITEDATA, &items[i].ctx);
        curl_easy_setopt(e, CURLOPT_PRIVATE, &items[i]);
        curl_multi_add_handle(multi, e);
    }

    int still_running = 0;
    do {
        curl_multi_perform(multi, &still_running);
        int msgs = 0;
        while (CURLMsg* msg = curl_multi_info_read(multi, &msgs)) {
            if (msg->msg != CURLMSG_DONE) continue;
            BatchItem* bi = nullptr;
            curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &bi);
            long code = 0;
            curl_easy_getinfo(msg->easy_handle, CURLINFO_RESPONSE_CODE, &code);
            if (bi) {
                if (msg->data.result == CURLE_OK && code >= 200 && code < 400) {
                    ok[bi->idx] = true;
                } else if (first_err && first_err->empty()) {
                    *first_err = (msg->data.result != CURLE_OK)
                                     ? curl_easy_strerror(msg->data.result)
                                     : ("HTTP status " + std::to_string(code));
                }
            }
        }
        if (still_running > 0) curl_multi_poll(multi, nullptr, 0, 50, nullptr);
    } while (still_running > 0);

    for (auto& bi : items) {
        if (bi.easy) {
            curl_multi_remove_handle(multi, bi.easy);
            curl_easy_cleanup(bi.easy);
        }
    }
    curl_multi_cleanup(multi);
    return ok;
}

bool DirectEngine::fetch_memory(const std::string& url, std::string& out_body,
                                std::string* out_etag, std::string* out_last_mod,
                                long* out_status, const std::string& if_none_match,
                                const std::string& if_modified_since, std::string* err) {
    out_body.clear();
    CURL* easy = curl_easy_init();
    if (!easy) {
        if (err) *err = "curl_easy_init failed";
        return false;
    }
    impl_->configure_easy_common(easy, url);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 25000L);

    curl_slist* hdrs = nullptr;
    if (!if_none_match.empty()) {
        hdrs = curl_slist_append(hdrs, ("If-None-Match: " + if_none_match).c_str());
    }
    if (!if_modified_since.empty()) {
        hdrs = curl_slist_append(hdrs, ("If-Modified-Since: " + if_modified_since).c_str());
    }
    if (hdrs) curl_easy_setopt(easy, CURLOPT_HTTPHEADER, hdrs);

    MemFetchCtx ctx{&out_body, out_etag, out_last_mod};
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, mem_write_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, mem_hdr_cb);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &ctx);

    CURLcode rc = curl_easy_perform(easy);
    long code = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
    if (out_status) *out_status = code;

    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(easy);

    if (rc != CURLE_OK) {
        if (err) *err = curl_easy_strerror(rc);
        return false;
    }
    return code == 304 || (code >= 200 && code < 400);
}

Json DirectEngine::probe(const std::string& url, bool force_live) {
    if (!force_live) {
        if (auto cached = impl_->db.get_url_meta(url)) {
            Json j = Json::object();
            j["kind"] = "direct";
            j["url"] = cached->url;
            j["final_url"] = cached->final_url;
            j["protocol"] = cached->protocol;
            j["status_code"] = cached->status_code;
            j["content_length"] = cached->content_length;
            j["content_type"] = cached->content_type;
            j["accept_ranges"] = cached->accept_ranges;
            j["etag"] = cached->etag;
            j["last_modified"] = cached->last_modified;
            j["filename"] = cached->filename;
            j["http_version"] = cached->http_version;
            j["server"] = cached->server_header;
            j["resolved_ips"] = cached->resolved_ips;
            j["rtt_ms"] = cached->rtt_ms;
            try { j["headers"] = Json::parse(cached->headers_json); } catch (...) {}
            j["probed_at"] = cached->probed_at;
            j["cache_hit"] = true;
            return j;
        }
    }

    std::string scheme = extract_url_scheme(url);
    bool is_ftp = (scheme == "ftp" || scheme == "ftps");

    auto run_probe = [&](bool use_range_get, Json& hdrs, long& status, curl_off_t& cl,
                         std::string& final_url, std::string& ctype, std::string& ip,
                         long& http_ver, double& total_t) -> CURLcode {
        hdrs = Json::object();
        CURL* easy = curl_easy_init();
        if (!easy) return CURLE_FAILED_INIT;
        impl_->configure_easy_common(easy, url, true, true);
        curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, nullptr);  // accurate Content-Length
        curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 15000L);
        curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, probe_header_cb);
        curl_easy_setopt(easy, CURLOPT_HEADERDATA, &hdrs);
        curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, discard_write_cb);
        if (use_range_get) {
            curl_easy_setopt(easy, CURLOPT_RANGE, "0-0");
        } else {
            curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
        }

        CURLcode rc = curl_easy_perform(easy);
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(easy, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
        const char* eff = nullptr;
        curl_easy_getinfo(easy, CURLINFO_EFFECTIVE_URL, &eff);
        if (eff) final_url = eff;
        const char* ct = nullptr;
        curl_easy_getinfo(easy, CURLINFO_CONTENT_TYPE, &ct);
        if (ct) ctype = ct;
        const char* rip = nullptr;
        curl_easy_getinfo(easy, CURLINFO_PRIMARY_IP, &rip);
        if (rip) ip = rip;
        curl_easy_getinfo(easy, CURLINFO_HTTP_VERSION, &http_ver);
        curl_easy_getinfo(easy, CURLINFO_TOTAL_TIME, &total_t);
        curl_easy_cleanup(easy);
        return rc;
    };

    Json hdrs = Json::object();
    long status = 0;
    curl_off_t cl = -1;
    std::string final_url = url;
    std::string ctype;
    std::string ip;
    long http_ver = 0;
    double total_t = 0.0;

    CURLcode rc = run_probe(false, hdrs, status, cl, final_url, ctype, ip, http_ver, total_t);
    // Fallback to GET bytes=0-0 if HEAD rejected or missing length on HTTP
    if (!is_ftp && (rc != CURLE_OK || status == 405 || status == 501 || cl <= 0)) {
        Json hdrs2;
        long st2 = 0;
        curl_off_t cl2 = -1;
        std::string fu2, ct2, ip2;
        long hv2 = 0;
        double tt2 = 0.0;
        CURLcode rc2 = run_probe(true, hdrs2, st2, cl2, fu2, ct2, ip2, hv2, tt2);
        if (rc2 == CURLE_OK && (st2 == 206 || st2 == 200)) {
            rc = rc2;
            hdrs = std::move(hdrs2);
            status = st2;
            final_url = fu2;
            if (!ct2.empty()) ctype = ct2;
            if (!ip2.empty()) ip = ip2;
            http_ver = hv2;
            total_t = tt2;
            // Parse Content-Range: bytes 0-0/12345
            std::string cr = hdrs.get("content-range").as_string();
            size_t slash = cr.rfind('/');
            if (slash != std::string::npos) {
                std::string tot_s = trim(cr.substr(slash + 1));
                if (tot_s != "*") {
                    try { cl = std::stoll(tot_s); } catch (...) {}
                }
            } else if (st2 == 200 && cl2 > 0) {
                cl = cl2;
            }
        }
    }

    if (rc != CURLE_OK) {
        Json e = Json::object();
        e["error"] = curl_easy_strerror(rc);
        return e;
    }

    bool accept_ranges = is_ftp ||
                         (status == 206) ||
                         (to_lower(hdrs.get("accept-ranges").as_string()) == "bytes");

    std::string fname = parse_content_disposition_filename(hdrs.get("content-disposition").as_string());
    if (fname.empty()) {
        fname = derive_name_from_source(final_url.empty() ? url : final_url);
    }

    UrlMetaRecord rec;
    rec.url = url;
    rec.final_url = final_url.empty() ? url : final_url;
    rec.protocol = scheme;
    rec.status_code = static_cast<int>(status);
    rec.content_length = static_cast<int64_t>(cl);
    rec.content_type = ctype;
    rec.accept_ranges = accept_ranges;
    rec.etag = hdrs.get("etag").as_string();
    rec.last_modified = hdrs.get("last-modified").as_string();
    rec.filename = fname;
    rec.http_version = is_ftp ? to_lower(scheme) : http_version_string(http_ver);
    rec.server_header = hdrs.get("server").as_string();
    rec.resolved_ips = ip;
    rec.rtt_ms = total_t * 1000.0;
    rec.headers_json = hdrs.dump();
    rec.probed_at = now_unix();
    impl_->db.upsert_url_meta(rec);

    std::string host = extract_url_host(rec.final_url);
    int port = default_port_for_scheme(scheme);
    HostCapabilityRecord hc;
    if (auto prev = impl_->db.get_host_capability(host, port)) {
        hc = *prev;
    } else {
        hc.host = host;
        hc.port = port;
        hc.optimal_connections = is_ftp ? 4 : 16;
    }
    hc.resolved_ips = ip;
    hc.rtt_ms = rec.rtt_ms;
    hc.supports_h3 = (http_ver == CURL_HTTP_VERSION_3);
    hc.supports_h2 = (http_ver == CURL_HTTP_VERSION_2_0);
    hc.supports_range = accept_ranges;
    hc.alt_svc = hdrs.get("alt-svc").as_string();
    hc.updated_at = now_unix();
    impl_->db.upsert_host_capability(hc);

    Json j = Json::object();
    j["kind"] = "direct";
    j["url"] = rec.url;
    j["final_url"] = rec.final_url;
    j["protocol"] = rec.protocol;
    j["status_code"] = rec.status_code;
    j["content_length"] = rec.content_length;
    j["content_type"] = rec.content_type;
    j["accept_ranges"] = rec.accept_ranges;
    j["etag"] = rec.etag;
    j["last_modified"] = rec.last_modified;
    j["filename"] = rec.filename;
    j["http_version"] = rec.http_version;
    j["server"] = rec.server_header;
    j["resolved_ips"] = rec.resolved_ips;
    j["rtt_ms"] = rec.rtt_ms;
    j["headers"] = hdrs;
    j["probed_at"] = rec.probed_at;
    j["cache_hit"] = false;
    return j;
}

bool DirectEngine::download(const TaskRecord& task,
                            const std::filesystem::path& output_dir,
                            std::atomic<bool>& pause_flag,
                            std::atomic<bool>& cancel_flag,
                            const std::function<void(const DirectProgress&)>& on_progress,
                            std::string& err) {
    const auto prev_meta = impl_->db.get_url_meta(task.source);
    // Reuse fresh cached probe (<60s) to skip redundant round-trip after `info` or Daemon classification
    Json pinfo = probe(task.source, false);
    int64_t st0 = pinfo.get("status_code").as_int(0);
    int64_t pat = pinfo.get("probed_at").as_int(0);
    if (pinfo.contains("error") || (st0 != 200 && st0 != 206) || (now_unix() - pat) > 60) {
        pinfo = probe(task.source, true);
    }
    if (pinfo.contains("error")) {
        err = pinfo.get("error").as_string();
        return false;
    }

    int64_t status_code = pinfo.get("status_code").as_int(0);
    if (status_code >= 400) {
        err = "Server returned HTTP " + std::to_string(status_code);
        return false;
    }

    std::string download_url = pinfo.get("final_url").as_string_or(task.source);
    std::string scheme = extract_url_scheme(download_url);
    bool is_ftp = (scheme == "ftp" || scheme == "ftps");
    int64_t cl = pinfo.get("content_length").as_int(-1);
    uint64_t total_size = cl > 0 ? static_cast<uint64_t>(cl) : 0;
    bool accept_ranges = pinfo.get("accept_ranges").as_bool(false);

    std::string fname = !task.output_filename.empty()
                            ? sanitize_name(task.output_filename)
                            : pinfo.get("filename").as_string_or("download");
    std::filesystem::path out_file = output_dir / fname;

    auto saved_segs = impl_->db.get_segments(task.id);
    bool is_resume = accept_ranges && total_size > 0 && !saved_segs.empty() && std::filesystem::exists(out_file);
    if (is_resume) {
        // Never splice two versions of a file together
        uint64_t saved_total = 0;
        for (const auto& s : saved_segs) saved_total = std::max(saved_total, s.end_byte + 1);
        const std::string old_etag = prev_meta ? prev_meta->etag : std::string();
        const std::string old_mod = prev_meta ? prev_meta->last_modified : std::string();
        const std::string new_etag = pinfo.get("etag").as_string();
        const std::string new_mod = pinfo.get("last_modified").as_string();
        const bool etag_changed = !old_etag.empty() && !new_etag.empty() && old_etag != new_etag;
        // Mirrors behind one name often disagree on the ETag alone, so an equal date still counts as unchanged
        const bool same_date = !old_mod.empty() && old_mod == new_mod;
        if (saved_total != total_size || (etag_changed && !same_date)) {
            log_info("Remote file changed since the last run; restarting task #" + std::to_string(task.id));
            is_resume = false;
        }
    }

    DiskWriter writer;
    if (!writer.open(out_file, total_size, !is_resume, err)) {
        return false;
    }

    struct SegWorker {
        int seg_idx = 0;
        uint64_t start = 0;
        uint64_t pos = 0;
        uint64_t end = 0;
        uint64_t bytes_rx = 0;
        int64_t started_ms = 0;
        int64_t last_rx_ms = 0;
        bool done = false;
        bool active = false;
        bool stopped_by_boundary = false;
        bool write_failed = false;
        bool resp_checked = false;   // status line validated for the current request
        bool discard_body = false;   // error page or redirect body: never file content
        bool range_ignored = false;  // server sent bytes that do not start at `pos`
        bool ranged = false;
        bool sequential = false;     // sole connection: may skip forward through a full body
        uint64_t skip = 0;
        int64_t retry_at_ms = 0;     // 0 = not waiting for a retry
        uint64_t* round_bytes = nullptr;
        std::string write_err;
        std::string content_range;
        CURL* easy = nullptr;
        DiskWriter* writer = nullptr;
        int64_t* loop_now_ms = nullptr;
    };

    std::string host = extract_url_host(download_url);
    int port = default_port_for_scheme(scheme);
    const int max_conns_cap = is_ftp ? 4 : 16;
    int max_conns = max_conns_cap;
    if (auto hc = impl_->db.get_host_capability(host, port)) {
        if (hc->optimal_connections > 0) {
            max_conns = std::min(max_conns, hc->optimal_connections);
        }
    }

    std::vector<std::unique_ptr<SegWorker>> workers;
    if (is_resume) {
        for (const auto& s : saved_segs) {
            auto w = std::make_unique<SegWorker>();
            w->seg_idx = s.seg_idx;
            w->start = s.start_byte;
            w->pos = s.pos_byte;
            w->end = s.end_byte;
            w->done = (s.status == "done") || (s.pos_byte > s.end_byte);
            w->writer = &writer;
            workers.push_back(std::move(w));
        }
    } else if (accept_ranges && total_size >= 512ULL * 1024 && max_conns > 1) {
        int n = std::min<int>(max_conns, std::max<int>(2, static_cast<int>(total_size / (512 * 1024))));
        uint64_t chunk = total_size / static_cast<uint64_t>(n);
        for (int i = 0; i < n; ++i) {
            auto w = std::make_unique<SegWorker>();
            w->seg_idx = i;
            w->start = static_cast<uint64_t>(i) * chunk;
            w->pos = w->start;
            w->end = (i == n - 1) ? (total_size - 1) : (w->start + chunk - 1);
            w->writer = &writer;
            workers.push_back(std::move(w));
        }
    } else {
        auto w = std::make_unique<SegWorker>();
        w->seg_idx = 0;
        w->start = 0;
        w->pos = 0;
        w->end = (total_size > 0) ? (total_size - 1) : UINT64_MAX;
        w->writer = &writer;
        workers.push_back(std::move(w));
    }

    CURLM* multi = curl_multi_init();
    if (!multi) {
        err = "curl_multi_init failed";
        return false;
    }
    // Use separate TCP congestion windows for multi-range transfers to avoid H2 head-of-line throttling
    curl_multi_setopt(multi, CURLMOPT_PIPELINING,
                      (workers.size() > 1) ? CURLPIPE_NOTHING : CURLPIPE_MULTIPLEX);
    curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, 32L);

    auto seg_write_cb = +[](char* ptr, size_t size, size_t nmemb, void* ud) -> size_t {
        auto* w = static_cast<SegWorker*>(ud);
        const size_t n_in = size * nmemb;
        size_t n = n_in;
        if (n == 0) return 0;

        if (!w->resp_checked) {
            w->resp_checked = true;
            long code = 0;
            curl_easy_getinfo(w->easy, CURLINFO_RESPONSE_CODE, &code);
            if (code >= 300) {
                w->discard_body = true;
            } else if (code == 206) {
                const char* cr = w->content_range.c_str();
                if (starts_with_icase(w->content_range, "bytes ")) {
                    char* endp = nullptr;
                    const uint64_t got = std::strtoull(cr + 6, &endp, 10);
                    if (endp != cr + 6 && got != w->pos) w->range_ignored = true;
                }
            } else if (code == 200 && w->ranged && w->pos > 0) {
                // Range not honoured: the body starts at byte 0
                if (w->sequential) w->skip = w->pos;
                else w->range_ignored = true;
            }
        }
        if (w->range_ignored) return 0;
        if (w->round_bytes) *w->round_bytes += n_in;
        if (w->discard_body) return n_in;
        if (w->skip > 0) {
            const size_t s = static_cast<size_t>(std::min<uint64_t>(w->skip, n));
            w->skip -= s;
            ptr += s;
            n -= s;
            w->last_rx_ms = w->loop_now_ms ? *w->loop_now_ms : now_ms();
            if (n == 0) return n_in;
        }

        uint64_t max_allowed = (w->end == UINT64_MAX) ? n : (w->pos <= w->end ? (w->end - w->pos + 1) : 0);
        if (max_allowed == 0) {
            w->stopped_by_boundary = true;
            return 0;
        }
        size_t to_write = static_cast<size_t>(std::min<uint64_t>(n, max_allowed));
        std::string werr;
        if (!w->writer->write_at(w->pos, ptr, to_write, werr)) {
            w->write_failed = true;
            w->write_err = std::move(werr);
            return 0;
        }
        w->pos += to_write;
        w->bytes_rx += to_write;
        w->last_rx_ms = w->loop_now_ms ? *w->loop_now_ms : now_ms();
        if (w->end != UINT64_MAX && w->pos > w->end && to_write < n) {
            w->stopped_by_boundary = true;
            return 0;
        }
        return n_in;
    };

    auto seg_header_cb = +[](char* buf, size_t size, size_t nitems, void* ud) -> size_t {
        auto* w = static_cast<SegWorker*>(ud);
        const size_t n = size * nitems;
        std::string_view line(buf, n);
        if (line.starts_with("HTTP/")) {
            w->content_range.clear();  // new response, e.g. after a redirect
        } else if (n > 14 && (line[0] | 0x20) == 'c' && starts_with_icase(line, "content-range:")) {
            w->content_range = trim(line.substr(14));
        }
        return n;
    };

    int64_t loop_now = now_ms();
    uint64_t round_bytes = 0;

    auto attach_worker = [&](SegWorker* w) -> bool {
        if (w->done || (w->end != UINT64_MAX && w->pos > w->end)) {
            w->done = true;
            return false;
        }
        if (!w->easy) w->easy = curl_easy_init();
        else curl_easy_reset(w->easy);
        if (!w->easy) return false;

        impl_->configure_easy_common(w->easy, download_url, false, false);
        curl_easy_setopt(w->easy, CURLOPT_WRITEFUNCTION, seg_write_cb);
        curl_easy_setopt(w->easy, CURLOPT_WRITEDATA, w);
        curl_easy_setopt(w->easy, CURLOPT_PRIVATE, w);
        w->ranged = accept_ranges && total_size > 0;
        if (!w->ranged && w->pos > 0) {
            // No ranges here: a retry starts over from the first byte
            w->pos = w->start;
        }
        if (!is_ftp) {
            curl_easy_setopt(w->easy, CURLOPT_HEADERFUNCTION, seg_header_cb);
            curl_easy_setopt(w->easy, CURLOPT_HEADERDATA, w);
        }
        w->content_range.clear();
        w->resp_checked = is_ftp;
        w->discard_body = false;
        w->range_ignored = false;
        w->skip = 0;
        w->retry_at_ms = 0;
        w->round_bytes = &round_bytes;
        if (w->ranged) {
            std::string range = std::to_string(w->pos) + "-" + std::to_string(w->end);
            curl_easy_setopt(w->easy, CURLOPT_RANGE, range.c_str());
        }
        w->loop_now_ms = &loop_now;
        w->stopped_by_boundary = false;
        w->bytes_rx = 0;
        w->started_ms = loop_now;
        w->last_rx_ms = loop_now;
        w->active = true;
        curl_multi_add_handle(multi, w->easy);
        return true;
    };

    if (is_resume) {
        // Finished segments leave idle connections behind: split what is left across them up front
        int busy = 0;
        for (const auto& w : workers) busy += w->done ? 0 : 1;
        for (auto& idle : workers) {
            if (busy >= max_conns) break;
            if (!idle->done) continue;
            SegWorker* big = nullptr;
            for (auto& w : workers) {
                if (!w->done && (!big || w->end - w->pos > big->end - big->pos)) big = w.get();
            }
            if (!big || big->end - big->pos + 1 < 1024 * 1024) break;
            const uint64_t mid = big->pos + (big->end - big->pos) / 2;
            idle->start = idle->pos = mid + 1;
            idle->end = big->end;
            idle->done = false;
            big->end = mid;
            ++busy;
        }
    }
    for (auto& w : workers) {
        if (!w->done) attach_worker(w.get());
    }

    auto remaining_bytes = [&]() -> uint64_t {
        uint64_t rem = 0;
        for (const auto& w : workers) {
            if (!w->done && w->end != UINT64_MAX && w->pos <= w->end) rem += w->end - w->pos + 1;
        }
        return rem;
    };

    auto calc_downloaded = [&]() -> uint64_t {
        if (total_size > 0) {
            // Counted from what is missing: stealing re-targets workers, so their own spans do not add up
            const uint64_t rem = remaining_bytes();
            return total_size > rem ? total_size - rem : 0;
        }
        uint64_t sum = 0;
        for (const auto& w : workers) {
            if (w->pos > w->start) sum += (w->pos - w->start);
        }
        return sum;
    };

    auto snapshot_segments = [&]() {
        std::vector<SegmentRecord> recs;
        recs.reserve(workers.size());
        for (const auto& w : workers) {
            recs.push_back({task.id, w->seg_idx, download_url, w->start, w->pos, w->end,
                            w->done ? "done" : "active", 0});
        }
        return recs;
    };
    const bool can_checkpoint = accept_ranges && total_size > 0;
    std::optional<SegmentCheckpointer> checkpointer;
    if (can_checkpoint) checkpointer.emplace(impl_->db, writer, task.id);
    // Only valid once the writer is closed: positions must never run ahead of the disk
    auto save_final_checkpoint = [&]() {
        if (can_checkpoint) impl_->db.replace_segments(task.id, snapshot_segments());
    };

    bool single_stream = workers.size() == 1;
    bool range_broken = false;
    auto collapse_to_single = [&]() {
        // The server ignores Range: keep the contiguous prefix and read the rest over one connection
        uint64_t first_gap = total_size;
        for (auto& w : workers) {
            if (!w->done && w->pos <= w->end) first_gap = std::min(first_gap, w->pos);
            if (w->active) {
                curl_multi_remove_handle(multi, w->easy);
                w->active = false;
            }
            w->done = true;
            w->retry_at_ms = 0;
        }
        SegWorker* w = workers.front().get();
        w->start = 0;
        w->pos = first_gap;
        w->end = total_size - 1;
        w->done = false;
        w->sequential = true;
        single_stream = true;
        range_broken = true;
        attach_worker(w);
    };

    auto try_steal_work = [&](SegWorker* idle_w) -> bool {
        if (!accept_ranges || total_size == 0 || single_stream) return false;
        // First look for any unstarted non-active pending worker
        for (auto& cand : workers) {
            if (!cand->done && !cand->active && cand->pos <= cand->end) {
                idle_w->start = cand->pos;
                idle_w->pos = cand->pos;
                idle_w->end = cand->end;
                idle_w->done = false;
                cand->done = true;
                return attach_worker(idle_w);
            }
        }
        // Otherwise split the largest slow/stalled active segment in half (avoids RST thrash on fast links)
        constexpr uint64_t kMinStealBytes = 512ULL * 1024ULL;
        int64_t cur_ms = now_ms();
        SegWorker* best = nullptr;
        uint64_t best_rem = 0;
        for (auto& cand : workers) {
            if (cand->active && !cand->done && cand->end != UINT64_MAX && cand->end >= cand->pos) {
                uint64_t rem = cand->end - cand->pos + 1;
                if (rem < kMinStealBytes) continue;
                int64_t elapsed_ms = std::max<int64_t>(1, cur_ms - cand->started_ms);
                int64_t idle_ms = cur_ms - cand->last_rx_ms;
                if (cand->bytes_rx == 0 && elapsed_ms < 500) continue;  // only just requested: speed unknown
                double bps = (cand->bytes_rx * 1000.0) / static_cast<double>(elapsed_ms);
                double eta_sec = (bps > 1.0) ? (static_cast<double>(rem) / bps) : 999.0;
                if ((eta_sec > 0.5 || idle_ms > 1000) && rem > best_rem) {
                    best_rem = rem;
                    best = cand.get();
                }
            }
        }
        if (best) {
            uint64_t mid = best->pos + best_rem / 2;
            uint64_t old_end = best->end;
            best->end = mid;
            idle_w->start = mid + 1;
            idle_w->pos = mid + 1;
            idle_w->end = old_end;
            idle_w->done = false;
            return attach_worker(idle_w);
        }
        return false;
    };

    auto t_start = std::chrono::steady_clock::now();
    auto last_report = t_start;
    auto last_ckpt = t_start;
    uint64_t last_dl = calc_downloaded();
    uint64_t last_ckpt_dl = last_dl;
    double max_speed = 0.0;
    bool failed = false;
    constexpr int kMaxRetries = 12;
    int retries_left = kMaxRetries;
    bool rate_limited = false;
    // Waits per worker instead of sleeping, so the other connections keep running
    auto schedule_retry = [&](SegWorker* w, int64_t delay_ms) { w->retry_at_ms = now_ms() + delay_ms; };
    auto backoff_ms = [&]() -> int64_t { return std::min<int64_t>(5000, 100LL << std::clamp(kMaxRetries - 1 - retries_left, 0, 6)); };

    auto active_count = [&]() {
        return std::count_if(workers.begin(), workers.end(), [](const auto& w) { return w->active; });
    };
    int64_t last_refusal_ms = 0;
    int64_t ramp_interval_ms = 2000;
    int ramp_batch = 1;    // probes per round; doubles while accepted, like TCP slow start
    bool probing = false;  // a ramp-up probe is out and has not been refused so far
    auto note_refusal = [&]() {
        last_refusal_ms = loop_now;
        if (probing) ramp_interval_ms = std::min<int64_t>(ramp_interval_ms * 2, 60000);
        probing = false;
        ramp_batch = 1;
    };
    auto is_refusal = [](const SegWorker* w, CURLcode result, long code) {
        return code == 429 || code == 503 || (result != CURLE_OK && code == 0 && w->bytes_rx == 0);
    };
    auto note_rate_limit = [&]() {
        // One burst of refusals counts once, or 16 parallel ones would drive the host down to 1
        if (rate_limited || workers.size() <= 1) return;
        rate_limited = true;
        if (auto hc = impl_->db.get_host_capability(host, port)) {
            HostCapabilityRecord upd = *hc;
            upd.optimal_connections = std::clamp(static_cast<int>(active_count()), 1,
                                                 std::max(1, upd.optimal_connections));
            upd.updated_at = now_unix();
            impl_->db.upsert_host_capability(upd);
        }
    };

    int still_running = 0;
    while (!pause_flag.load() && !cancel_flag.load() && !failed) {
        loop_now = now_ms();
        CURLMcode mc = curl_multi_perform(multi, &still_running);
        if (mc != CURLM_OK) {
            err = curl_multi_strerror(mc);
            failed = true;
            break;
        }

        int msgs = 0;
        while (CURLMsg* msg = curl_multi_info_read(multi, &msgs)) {
            if (msg->msg != CURLMSG_DONE) continue;
            CURL* eh = msg->easy_handle;
            SegWorker* w = nullptr;
            curl_easy_getinfo(eh, CURLINFO_PRIVATE, &w);
            long resp_code = 0;
            curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &resp_code);
            CURLcode result = msg->data.result;
            curl_multi_remove_handle(multi, eh);
            if (!w) continue;
            w->active = false;

            if (w->write_failed) {
                err = w->write_err;
                failed = true;
                break;
            }
            if (w->range_ignored) {
                log_info("Server ignored a Range request; continuing over one connection for task #" +
                         std::to_string(task.id));
                if (single_stream && retries_left-- <= 0) {
                    err = "Server returned the wrong byte range";
                    failed = true;
                    break;
                }
                collapse_to_single();
                break;  // every other handle was just detached; pending messages are gone with them
            }
            if (result == CURLE_WRITE_ERROR && w->stopped_by_boundary) {
                result = CURLE_OK;  // Cleanly reached stolen boundary
            }
            const bool code_ok = resp_code == 0 || resp_code == 200 || resp_code == 206 ||
                                 (is_ftp && resp_code >= 200 && resp_code < 300);
            const bool complete = w->end == UINT64_MAX || w->pos > w->end;
            if (w->bytes_rx > 0) retries_left = kMaxRetries;  // progress: only consecutive failures count
            if (result == CURLE_OK && code_ok && complete) {
                w->done = true;
                try_steal_work(w);
            } else if (is_refusal(w, result, resp_code) && active_count() > 0) {
                // Over the server's connection limit: park this range, the running ones carry on. It is
                // taken over by the next connection that finishes, or probed again by the ramp-up below.
                note_refusal();
                note_rate_limit();
            } else if (retries_left-- <= 0) {
                err = (result != CURLE_OK) ? curl_easy_strerror(result)
                      : code_ok            ? "Server closed the connection early"
                                           : ("HTTP/FTP error " + std::to_string(resp_code));
                failed = true;
            } else if (resp_code == 429 || resp_code == 503) {
                note_refusal();
                note_rate_limit();
                curl_off_t retry_after = 0;
                curl_easy_getinfo(eh, CURLINFO_RETRY_AFTER, &retry_after);
                schedule_retry(w, retry_after > 0 ? std::min<int64_t>(retry_after * 1000, 60000)
                                                  : std::max<int64_t>(300, backoff_ms()));
            } else {
                // Refusals such as 403/404/410 rarely heal: give up on them after a few tries
                if (resp_code >= 400 && resp_code < 500 && resp_code != 408 && resp_code != 425) retries_left -= 3;
                schedule_retry(w, w->bytes_rx > 0 ? 0 : backoff_ms());
            }
        }

        bool waiting = false;
        SegWorker* parked = nullptr;
        for (auto& w : workers) {
            if (!parked && !w->active && !w->done && w->retry_at_ms == 0) parked = w.get();
            if (failed || w->active || w->done || w->retry_at_ms == 0) continue;
            if (w->retry_at_ms <= now_ms()) attach_worker(w.get());
            else waiting = true;
        }

        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - last_report).count();
        if (dt >= 0.4) {
            uint64_t dl = calc_downloaded();
            double spd = (dl >= last_dl && dt > 0.0) ? (dl - last_dl) / dt : 0.0;
            max_speed = std::max(max_speed, spd);
            last_dl = dl;
            last_report = now;
            if (on_progress) {
                DirectProgress dp;
                dp.task_id = task.id;
                dp.status = "downloading";
                dp.total_bytes = total_size;
                dp.downloaded_bytes = dl;
                dp.speed_bps = spd;
                dp.eta_seconds = (spd > 1.0 && total_size > dl)
                                     ? static_cast<int64_t>((total_size - dl) / spd)
                                     : -1;
                dp.final_filename = fname;
                on_progress(dp);
            }
        }
        if (std::chrono::duration<double>(now - last_ckpt).count() >= 2.0) {
            uint64_t cur_dl = calc_downloaded();
            if (cur_dl != last_ckpt_dl && checkpointer && checkpointer->submit(snapshot_segments())) {
                last_ckpt_dl = cur_dl;
            }
            last_ckpt = now;
        }

        if (parked && !failed) {
            if (active_count() == 0 && !waiting) {
                attach_worker(parked);
            } else if (loop_now - last_refusal_ms > ramp_interval_ms) {
                // Probe for a free slot: quicker while probes are accepted (a burst limit that has passed),
                // ever slower while they are refused (a hard limit that must not be hammered)
                if (probing) {
                    ramp_interval_ms = std::max<int64_t>(250, ramp_interval_ms / 2);
                    ramp_batch = std::min(ramp_batch * 2, 16);
                }
                probing = true;
                last_refusal_ms = loop_now;
                int left = ramp_batch;
                for (auto& w : workers) {
                    if (left == 0) break;
                    if (!w->active && !w->done && w->retry_at_ms == 0 && attach_worker(w.get())) --left;
                }
            }
        }
        const bool any_active = active_count() > 0;
        if (!any_active && !waiting) break;

        // A link slower than the CPU delivers a packet or two per wakeup. Letting them pile up for a
        // moment costs no throughput (the socket buffers hold far more) and saves most of the syscalls.
        // Large rounds mean the link is fast or a window is full: go straight back to reading then.
        constexpr uint64_t kSmallRound = 64 * 1024;
        if (round_bytes > 0 && round_bytes < kSmallRound) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        round_bytes = 0;
        curl_multi_poll(multi, nullptr, 0, 50, nullptr);
    }

    for (auto& w : workers) {
        if (w->easy) {
            if (w->active) curl_multi_remove_handle(multi, w->easy);
            curl_easy_cleanup(w->easy);
            w->easy = nullptr;
        }
    }
    curl_multi_cleanup(multi);

    if (checkpointer) checkpointer->stop();
    std::string close_err;
    bool close_ok = writer.close(close_err);
    if (!close_ok && !failed) {
        err = close_err;
        failed = true;
    }

    const bool interrupted = pause_flag.load() || cancel_flag.load();
    if (!failed && !interrupted && total_size > 0 && remaining_bytes() > 0) {
        err = "Download incomplete: " + std::to_string(remaining_bytes()) + " bytes missing";
        failed = true;
    }
    if (failed || interrupted) {
        // After a disk error the saved positions may cover lost bytes: keep the last synced checkpoint
        if (close_ok) save_final_checkpoint();
        return false;
    }

    impl_->db.clear_segments(task.id);
    uint64_t final_bytes = total_size > 0 ? total_size : calc_downloaded();
    double elapsed = std::max(0.01, std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count());
    double avg_spd = final_bytes / elapsed;
    if (auto hc = impl_->db.get_host_capability(host, port)) {
        HostCapabilityRecord upd = *hc;
        if (!rate_limited && !range_broken && accept_ranges && upd.optimal_connections < max_conns_cap) {
            // Earn connections back after a clean run; a single 503 must not slow a host down forever
            upd.optimal_connections = std::min(max_conns_cap, upd.optimal_connections * 2);
        }
        upd.max_observed_bps = std::max(upd.max_observed_bps, std::max(max_speed, avg_spd));
        upd.updated_at = now_unix();
        impl_->db.upsert_host_capability(upd);
    }

    if (on_progress) {
        DirectProgress dp;
        dp.task_id = task.id;
        dp.status = "completed";
        dp.total_bytes = final_bytes;
        dp.downloaded_bytes = final_bytes;
        dp.speed_bps = 0.0;
        dp.eta_seconds = 0;
        dp.final_filename = fname;
        on_progress(dp);
    }
    return true;
}

}  // namespace fs_app
