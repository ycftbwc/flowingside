#include "torrent_engine.hpp"
#include "common.hpp"
#include "version.hpp"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/announce_entry.hpp>
#include <libtorrent/bdecode.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/download_priority.hpp>
#include <libtorrent/info_hash.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/mmap_disk_io.hpp>
#include <libtorrent/peer_info.hpp>
#include <libtorrent/version.hpp>
#if LIBTORRENT_VERSION_NUM >= 20100
#include <libtorrent/pread_disk_io.hpp>
#else
#include <libtorrent/posix_disk_io.hpp>
#endif
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_flags.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>
#include <libtorrent/write_resume_data.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace fs_app {

namespace {

bool is_port_free_tcp_udp(int port) {
    auto try_bind = [port](int type) {
        int fd = ::socket(AF_INET, type, 0);
        if (fd < 0) return false;
        int opt = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(port));
        bool ok = (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        ::close(fd);
        return ok;
    };
    return try_bind(SOCK_STREAM) && try_bind(SOCK_DGRAM);
}

int choose_listen_port(CacheDB& db) {
    if (auto kv = db.get_kv("listen_port"); kv && kv->size() == sizeof(int32_t)) {
        int32_t saved = 0;
        std::memcpy(&saved, kv->data(), sizeof(saved));
        if (saved >= 1024 && saved <= 65535 && is_port_free_tcp_udp(saved)) {
            return saved;
        }
    }
    std::random_device rd;
    std::mt19937 rng(rd());
    std::uniform_int_distribution<int> dist(49152, 65000);
    for (int i = 0; i < 64; ++i) {
        int candidate = dist(rng);
        if (is_port_free_tcp_udp(candidate)) {
            int32_t p32 = candidate;
            std::vector<uint8_t> raw(sizeof(p32));
            std::memcpy(raw.data(), &p32, sizeof(p32));
            db.set_kv("listen_port", raw);
            return candidate;
        }
    }
    return 51413;
}

template <typename Hash>
std::string hash_to_hex(const Hash& h) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(h.size() * 2);
    for (unsigned char b : h) {
        out.push_back(hex[(b >> 4) & 0xF]);
        out.push_back(hex[b & 0xF]);
    }
    return out;
}

std::string primary_hash_hex(const lt::info_hash_t& ih) {
    if (ih.has_v2()) return hash_to_hex(ih.v2);
    if (ih.has_v1()) return hash_to_hex(ih.v1);
    return "";
}

std::string torrent_version_str(const lt::info_hash_t& ih) {
    if (ih.has_v1() && ih.has_v2()) return "hybrid";
    if (ih.has_v2()) return "v2";
    if (ih.has_v1()) return "v1";
    return "unknown";
}

size_t curl_vec_write(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* buf = static_cast<std::vector<char>*>(userdata);
    size_t n = size * nmemb;
    if (buf->size() + n > 64 * 1024 * 1024) return 0;
    buf->insert(buf->end(), ptr, ptr + n);
    return n;
}

bool download_torrent_url(const std::string& url, std::vector<char>& out, std::string& err) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        err = "curl_easy_init failed";
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 20000L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, kUserAgent);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_vec_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        err = curl_easy_strerror(rc);
        return false;
    }
    if (code < 200 || code >= 300) {
        err = "HTTP status " + std::to_string(code);
        return false;
    }
    return !out.empty();
}

const lt::file_storage& ti_files(const lt::torrent_info& ti) {
#if LIBTORRENT_VERSION_NUM >= 20100
    return ti.layout();
#else
    return ti.files();
#endif
}

lt::tcp::endpoint peer_remote_ep(const lt::peer_info& pi) {
#if LIBTORRENT_VERSION_NUM >= 20100
    return pi.remote_endpoint();
#else
    return pi.ip;
#endif
}

constexpr lt::peer_flags_t kPeerOutgoingFlag =
#if LIBTORRENT_VERSION_NUM >= 20100
    lt::peer_info::outgoing_connection;
#else
    lt::peer_info::local_connection;
#endif

std::string make_magnet_uri_from_ti(const lt::torrent_info& ti) {
    lt::add_torrent_params m;
    m.info_hashes = ti.info_hashes();
    m.name = ti.name();
    return lt::make_magnet_uri(m);
}

TorrentMetaRecord build_meta_record(const lt::torrent_info& ti, const std::string& source_key,
                                    const std::vector<uint8_t>& raw_torrent,
                                    const lt::add_torrent_params* atp = nullptr,
                                    const lt::torrent_handle* handle = nullptr) {
    TorrentMetaRecord r;
    const auto& ih = ti.info_hashes();
    if (ih.has_v1()) r.info_hash_v1 = hash_to_hex(ih.v1);
    if (ih.has_v2()) r.info_hash_v2 = hash_to_hex(ih.v2);
    r.source_key = source_key;
    r.name = ti.name();
    r.version = torrent_version_str(ih);
    r.total_size = static_cast<uint64_t>(ti.total_size());
    r.piece_length = ti.piece_length();
    r.num_pieces = ti.num_pieces();
    r.is_private = ti.priv();
    r.magnet_uri = make_magnet_uri_from_ti(ti);
    r.raw_torrent = raw_torrent;
    r.updated_at = now_unix();

    Json files = Json::array();
    const auto& fs = ti_files(ti);
    for (int i = 0; i < fs.num_files(); ++i) {
        lt::file_index_t idx(i);
        if (fs.pad_file_at(idx)) continue;
        Json fj = Json::object();
        fj["index"] = i;
        fj["path"] = fs.file_path(idx);
        fj["size"] = static_cast<int64_t>(fs.file_size(idx));
        files.push_back(std::move(fj));
    }
    r.files_json = files.dump();

    Json trks = Json::array();
    if (handle && handle->is_valid()) {
        for (const auto& ae : handle->trackers()) {
            Json tj = Json::object();
            tj["url"] = ae.url;
            tj["tier"] = static_cast<int>(ae.tier);
            trks.push_back(std::move(tj));
        }
    } else if (atp) {
        for (size_t i = 0; i < atp->trackers.size(); ++i) {
            Json tj = Json::object();
            tj["url"] = atp->trackers[i];
            tj["tier"] = (i < atp->tracker_tiers.size()) ? atp->tracker_tiers[i] : 0;
            trks.push_back(std::move(tj));
        }
    }
    r.trackers_json = trks.dump();

    Json ws = Json::array();
    if (handle && handle->is_valid()) {
        for (const auto& u : handle->url_seeds()) ws.push_back(u);
    } else if (atp) {
        for (const auto& u : atp->url_seeds) ws.push_back(u);
    }
    r.web_seeds_json = ws.dump();
    return r;
}

Json meta_record_to_json(const TorrentMetaRecord& r, const std::vector<PeerRecord>& peers) {
    Json j = Json::object();
    j["kind"] = "torrent";
    j["info_hash_v1"] = r.info_hash_v1;
    j["info_hash_v2"] = r.info_hash_v2;
    j["version"] = r.version;
    j["name"] = r.name;
    j["total_size"] = static_cast<int64_t>(r.total_size);
    j["piece_length"] = r.piece_length;
    j["num_pieces"] = r.num_pieces;
    j["is_private"] = r.is_private;
    j["magnet_uri"] = r.magnet_uri;
    j["cached_at"] = r.updated_at;
    try { j["files"] = Json::parse(r.files_json); } catch (...) { j["files"] = Json::array(); }
    try { j["trackers"] = Json::parse(r.trackers_json); } catch (...) { j["trackers"] = Json::array(); }
    try { j["web_seeds"] = Json::parse(r.web_seeds_json); } catch (...) { j["web_seeds"] = Json::array(); }
    Json pj = Json::array();
    for (const auto& p : peers) {
        Json o = Json::object();
        o["ip"] = p.ip;
        o["port"] = p.port;
        o["source"] = p.source;
        o["avg_speed_bps"] = p.avg_speed_bps;
        pj.push_back(std::move(o));
    }
    j["cached_peers"] = std::move(pj);
    return j;
}

std::vector<uint8_t> serialize_torrent_from_handle(const lt::torrent_handle& h) {
    auto tf = h.torrent_file();
    if (!tf) return {};
    lt::add_torrent_params atp;
    atp.ti = std::const_pointer_cast<lt::torrent_info>(tf);
    try {
        auto buf = lt::write_torrent_file_buf(atp, {});
        return std::vector<uint8_t>(buf.begin(), buf.end());
    } catch (...) {
        return {};
    }
}

void apply_selection_to_handle(const lt::torrent_handle& h, const std::string& spec) {
    auto tf = h.torrent_file();
    if (!tf) return;
    const auto& fs = ti_files(*tf);
    int n = fs.num_files();
    if (n <= 0) return;

    std::vector<std::string> paths;
    paths.reserve(n);
    for (int i = 0; i < n; ++i) {
        paths.push_back(fs.file_path(lt::file_index_t(i)));
    }
    auto sel = parse_file_selection(spec, paths);
    std::vector<lt::download_priority_t> prios(n, lt::dont_download);
    for (int i = 0; i < n; ++i) {
        if (fs.pad_file_at(lt::file_index_t(i))) {
            prios[i] = lt::dont_download;
        } else if (sel[i]) {
            prios[i] = lt::default_priority;
        }
    }
    h.prioritize_files(prios);
}

}  // namespace

struct TorrentEngine::Impl {
    struct ActiveTorrent {
        int64_t task_id = 0;
        lt::torrent_handle handle;
        std::string selected_files;
        std::string location_base;
        std::string info_hash;
        std::string output_filename;
        int64_t creation_date = 0;
        std::string comment;
        std::string creator;
        double upload_speed_bps = 0.0;
        int num_peers = 0;
        int num_seeds = 0;
        bool has_live_stats = false;
        bool completion_reported = false;
    };

    struct ProbeWaiter {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        TorrentMetaRecord meta;
    };

    CacheDB& db;
    TrackerManager& trackers;
    ProgressCallback cb;

    std::unique_ptr<lt::session> session;
    int listen_port = 0;
    std::string disk_backend_name = "pread";
    bool dht_enabled = true;
    int mapped_port_tcp = 0;
    int mapped_port_udp = 0;

    std::atomic<bool> running{false};
    std::thread alert_thread;
    std::chrono::steady_clock::time_point last_peer_harvest_{};
    std::mutex mu;
    std::condition_variable resume_cv;
    int pending_resumes = 0;
    std::unordered_map<lt::torrent_handle, ActiveTorrent> by_handle;
    std::unordered_map<int64_t, lt::torrent_handle> by_task_id;
    std::unordered_map<lt::torrent_handle, std::shared_ptr<ProbeWaiter>> probe_waiters;

    Impl(CacheDB& d, TrackerManager& tm, ProgressCallback c)
        : db(d), trackers(tm), cb(std::move(c)) {}

    void alert_loop();
    void handle_alert(lt::alert* a);
    void inject_trackers_and_peers(const lt::torrent_handle& h, const std::string& ih_hex, bool is_private);
};

void TorrentEngine::Impl::inject_trackers_and_peers(const lt::torrent_handle& h,
                                                    const std::string& ih_hex, bool is_private) {
    if (!is_private) {
        auto best = trackers.get_best_trackers(60);
        int tier = 10;
        for (const auto& u : best) {
            lt::announce_entry ae(u);
            ae.tier = static_cast<uint8_t>(std::min(tier, 250));
            h.add_tracker(ae);
        }
    }
    if (!ih_hex.empty()) {
        auto peers = db.get_peers_for_hash(ih_hex, 64);
        for (const auto& p : peers) {
            lt::error_code ec;
            auto addr = lt::make_address(p.ip, ec);
            if (!ec && p.port > 0 && p.port <= 65535) {
                h.connect_peer(lt::tcp::endpoint(addr, static_cast<uint16_t>(p.port)));
            }
        }
    }
}

void TorrentEngine::Impl::handle_alert(lt::alert* a) {
    if (auto* mra = lt::alert_cast<lt::metadata_received_alert>(a)) {
        lt::torrent_handle h = mra->handle;
        auto tf = h.torrent_file();
        if (!tf) return;

        auto raw = serialize_torrent_from_handle(h);
        auto meta = build_meta_record(*tf, "", raw, nullptr, &h);
        db.upsert_torrent_meta(meta);

        std::shared_ptr<ProbeWaiter> waiter;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (auto wit = probe_waiters.find(h); wit != probe_waiters.end()) {
                waiter = wit->second;
            }
            if (auto it = by_handle.find(h); it != by_handle.end()) {
                it->second.info_hash = primary_hash_hex(tf->info_hashes());
                if (!it->second.selected_files.empty()) {
                    apply_selection_to_handle(h, it->second.selected_files);
                }
                if (tf->num_files() == 1 && !it->second.output_filename.empty()) {
                    h.rename_file(lt::file_index_t(0), sanitize_name(it->second.output_filename));
                }
            }
        }
        if (waiter) {
            std::lock_guard<std::mutex> wlk(waiter->mu);
            waiter->meta = meta;
            waiter->done = true;
            waiter->cv.notify_all();
        }
        return;
    }

    if (auto* tra = lt::alert_cast<lt::tracker_reply_alert>(a)) {
        trackers.record_success(tra->tracker_url(), 50, tra->num_peers);
        return;
    }

    if (auto* tea = lt::alert_cast<lt::tracker_error_alert>(a)) {
        trackers.record_failure(tea->tracker_url());
        return;
    }

    if (auto* pma = lt::alert_cast<lt::portmap_alert>(a)) {
        std::lock_guard<std::mutex> lk(mu);
        if (pma->map_protocol == lt::portmap_protocol::tcp) mapped_port_tcp = pma->external_port;
        else mapped_port_udp = pma->external_port;
        return;
    }

    if (auto* sra = lt::alert_cast<lt::save_resume_data_alert>(a)) {
        auto buf = lt::write_resume_data_buf(sra->params);
        std::vector<uint8_t> raw(buf.begin(), buf.end());
        std::string ih = primary_hash_hex(sra->params.info_hashes);
        if (!ih.empty() && !raw.empty()) {
            db.update_torrent_resume_data(ih, raw);
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            if (pending_resumes > 0) --pending_resumes;
        }
        resume_cv.notify_all();
        return;
    }

    if (lt::alert_cast<lt::save_resume_data_failed_alert>(a)) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (pending_resumes > 0) --pending_resumes;
        }
        resume_cv.notify_all();
        return;
    }

    if (auto* tfa = lt::alert_cast<lt::torrent_finished_alert>(a)) {
        lt::torrent_handle h = tfa->handle;
        if (h.is_valid()) {
            h.save_resume_data(lt::torrent_handle::save_info_dict);
            // Stop seeding automatically once download finishes (per CLI download manager lifecycle)
            h.pause();
        }
        ActiveTorrent copy;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (auto it = by_handle.find(h); it != by_handle.end() && !it->second.completion_reported) {
                it->second.completion_reported = true;
                copy = it->second;
                found = true;
            }
        }
        if (found && cb) {
            lt::torrent_status st = h.status();
            TorrentStatusUpdate upd;
            upd.task_id = copy.task_id;
            upd.name = st.name;
            upd.status = "completed";
            upd.total_bytes = static_cast<uint64_t>(std::max<int64_t>(0, st.total_wanted));
            upd.downloaded_bytes = static_cast<uint64_t>(std::max<int64_t>(0, st.total_wanted_done));
            upd.uploaded_bytes = static_cast<uint64_t>(std::max<int64_t>(0, st.all_time_upload));
            upd.speed_bps = 0.0;
            upd.eta_seconds = 0;
            upd.info_hash = copy.info_hash;
            cb(upd);
        }
        return;
    }

    if (auto* erra = lt::alert_cast<lt::torrent_error_alert>(a)) {
        ActiveTorrent copy;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (auto it = by_handle.find(erra->handle); it != by_handle.end()) {
                copy = it->second;
                found = true;
            }
        }
        if (found && cb) {
            TorrentStatusUpdate upd;
            upd.task_id = copy.task_id;
            upd.status = "failed";
            upd.error_msg = erra->error.message();
            cb(upd);
        }
        return;
    }

    if (auto* sua = lt::alert_cast<lt::state_update_alert>(a)) {
        auto now_sc = std::chrono::steady_clock::now();
        bool do_harvest = (now_sc - last_peer_harvest_) >= std::chrono::seconds(10);
        if (do_harvest) last_peer_harvest_ = now_sc;
        std::vector<PeerRecord> peer_batch;
        int64_t harvest_ts = do_harvest ? now_unix() : 0;

        for (const auto& st : sua->status) {
            ActiveTorrent copy;
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (auto it = by_handle.find(st.handle); it != by_handle.end()) {
                    if (it->second.info_hash.empty()) {
                        it->second.info_hash = primary_hash_hex(st.info_hashes);
                    }
                    it->second.upload_speed_bps = static_cast<double>(st.upload_payload_rate);
                    it->second.num_peers = st.num_peers;
                    it->second.num_seeds = st.num_seeds;
                    it->second.has_live_stats = true;
                    copy = it->second;
                    found = true;
                }
            }
            if (!found) continue;

            // Harvest active peers into discovered_peers cache in a single batched transaction every 10s
            if (do_harvest && st.num_peers > 0 && st.handle.is_valid()) {
                std::vector<lt::peer_info> peers;
                st.handle.get_peer_info(peers);
                int harvested = 0;
                for (const auto& pi : peers) {
                    if (harvested >= 16) break;
                    if (pi.down_speed > 4096 || (pi.flags & lt::peer_info::interesting)) {
                        auto ep = peer_remote_ep(pi);
                        PeerRecord pr;
                        pr.info_hash = copy.info_hash;
                        pr.ip = ep.address().to_string();
                        pr.port = ep.port();
                        pr.client = pi.client;
                        pr.avg_speed_bps = static_cast<double>(pi.down_speed);
                        pr.success_count = 1;
                        pr.last_seen = harvest_ts;
                        peer_batch.push_back(std::move(pr));
                        ++harvested;
                    }
                }
            }

            if (copy.completion_reported) continue;
            if (!cb) continue;

            TorrentStatusUpdate upd;
            upd.task_id = copy.task_id;
            upd.name = st.name;
            bool is_paused = static_cast<bool>(st.flags & lt::torrent_flags::paused);
            if (st.errc) {
                upd.status = "failed";
                upd.error_msg = st.errc.message();
            } else if (st.is_seeding || (st.total_wanted > 0 && st.total_wanted_done >= st.total_wanted &&
                                       st.state == lt::torrent_status::seeding)) {
                upd.status = "completed";
                {
                    std::lock_guard<std::mutex> lk(mu);
                    if (auto it = by_handle.find(st.handle); it != by_handle.end()) {
                        it->second.completion_reported = true;
                    }
                }
                st.handle.pause();
            } else if (is_paused) {
                upd.status = "paused";
            } else {
                upd.status = "downloading";
            }
            upd.total_bytes = static_cast<uint64_t>(std::max<int64_t>(0, st.total_wanted));
            upd.downloaded_bytes = static_cast<uint64_t>(std::max<int64_t>(0, st.total_wanted_done));
            upd.uploaded_bytes = static_cast<uint64_t>(std::max<int64_t>(0, st.all_time_upload));
            upd.speed_bps = static_cast<double>(st.download_payload_rate);
            if (upd.status == "completed") {
                upd.eta_seconds = 0;
            } else if (upd.speed_bps > 1.0 && upd.total_bytes > upd.downloaded_bytes) {
                upd.eta_seconds = static_cast<int64_t>((upd.total_bytes - upd.downloaded_bytes) / upd.speed_bps);
            } else {
                upd.eta_seconds = -1;
            }
            upd.peers = st.num_peers;
            upd.seeds = st.num_seeds;
            upd.info_hash = copy.info_hash;
            cb(upd);
        }
        if (!peer_batch.empty()) {
            db.upsert_peers_batch(peer_batch);
        }
    }
}

void TorrentEngine::Impl::alert_loop() {
    auto last_poll = std::chrono::steady_clock::now();
    auto last_resume = std::chrono::steady_clock::now();
    while (running.load()) {
        session->wait_for_alert(std::chrono::milliseconds(250));
        std::vector<lt::alert*> alerts;
        session->pop_alerts(&alerts);
        for (lt::alert* a : alerts) {
            handle_alert(a);
        }

        auto now = std::chrono::steady_clock::now();
        if (now - last_poll >= std::chrono::milliseconds(500)) {
            session->post_torrent_updates();
            last_poll = now;
        }
        if (now - last_resume >= std::chrono::seconds(20)) {
            std::lock_guard<std::mutex> lk(mu);
            for (const auto& [h, info] : by_handle) {
                if (h.is_valid() && h.need_save_resume_data()) {
                    h.save_resume_data(lt::torrent_handle::save_info_dict);
                }
            }
            last_resume = now;
        }
    }
}

TorrentEngine::TorrentEngine(CacheDB& db, TrackerManager& trackers, ProgressCallback cb)
    : impl_(std::make_unique<Impl>(db, trackers, std::move(cb))) {}

TorrentEngine::~TorrentEngine() {
    shutdown();
}

bool TorrentEngine::start(const std::filesystem::path& probe_storage_path) {
    if (impl_->session) return true;

    lt::session_params params;
    if (auto saved = impl_->db.get_kv("dht_session_params"); saved && !saved->empty()) {
        try {
            lt::span<const char> sp(reinterpret_cast<const char*>(saved->data()), saved->size());
            params = lt::read_session_params(sp);
        } catch (...) {
            params = lt::session_params();
        }
    }

    bool rotational = detect_storage_is_rotational(probe_storage_path);
    uint64_t ram = total_ram_bytes();
    if (rotational || ram < 6ULL * 1024 * 1024 * 1024) {
#if LIBTORRENT_VERSION_NUM >= 20100
        params.disk_io_constructor = lt::pread_disk_io_constructor;
        impl_->disk_backend_name = "pread";
#else
        params.disk_io_constructor = lt::posix_disk_io_constructor;
        impl_->disk_backend_name = "posix";
#endif
    } else {
        params.disk_io_constructor = lt::mmap_disk_io_constructor;
        impl_->disk_backend_name = "mmap";
    }

    impl_->listen_port = choose_listen_port(impl_->db);
    std::string ifaces = "0.0.0.0:" + std::to_string(impl_->listen_port) +
                         ",[::]:" + std::to_string(impl_->listen_port);

    auto& sp = params.settings;
    sp.set_str(lt::settings_pack::user_agent, std::string(kUserAgent) + " libtorrent/" LIBTORRENT_VERSION);
    sp.set_str(lt::settings_pack::listen_interfaces, ifaces);
    sp.set_str(lt::settings_pack::dht_bootstrap_nodes,
               "router.bittorrent.com:6881,dht.transmissionbt.com:6881,"
               "router.utorrent.com:6881,dht.aelitis.com:6881");
#if LIBTORRENT_VERSION_NUM >= 20102 && defined(TORRENT_USE_RTC)
    sp.set_str(lt::settings_pack::webtorrent_stun_server, "stun.l.google.com:19302");
#endif

    // Discovery & NAT traversal
    sp.set_bool(lt::settings_pack::enable_dht, true);
    sp.set_bool(lt::settings_pack::dht_aggressive_lookups, true);
    sp.set_bool(lt::settings_pack::dht_extended_routing_table, true);
    sp.set_int(lt::settings_pack::dht_search_branching, 8);
    sp.set_int(lt::settings_pack::dht_max_peers_reply, 100);
    sp.set_int(lt::settings_pack::dht_announce_interval, 300);
    sp.set_bool(lt::settings_pack::enable_lsd, true);
    sp.set_int(lt::settings_pack::max_pex_peers, 200);
    sp.set_bool(lt::settings_pack::enable_upnp, true);
    sp.set_bool(lt::settings_pack::enable_natpmp, true);
    sp.set_bool(lt::settings_pack::upnp_ignore_nonrouters, true);

    // Transports: TCP + uTP + WebTorrent
    sp.set_bool(lt::settings_pack::enable_outgoing_tcp, true);
    sp.set_bool(lt::settings_pack::enable_incoming_tcp, true);
    sp.set_bool(lt::settings_pack::enable_outgoing_utp, true);
    sp.set_bool(lt::settings_pack::enable_incoming_utp, true);
    sp.set_int(lt::settings_pack::mixed_mode_algorithm, lt::settings_pack::prefer_tcp);
#if LIBTORRENT_VERSION_NUM >= 20102 && defined(TORRENT_USE_RTC)
    sp.set_int(lt::settings_pack::max_webtorrent_offers, 16);
#endif

    // Protocol encryption with fallback to normal
    sp.set_int(lt::settings_pack::out_enc_policy, lt::settings_pack::pe_enabled);
    sp.set_int(lt::settings_pack::in_enc_policy, lt::settings_pack::pe_enabled);
    sp.set_int(lt::settings_pack::allowed_enc_level, lt::settings_pack::pe_both);
    sp.set_bool(lt::settings_pack::prefer_rc4, true);

    // Tracker & swarm speed maximization
    sp.set_bool(lt::settings_pack::announce_to_all_tiers, true);
    sp.set_bool(lt::settings_pack::announce_to_all_trackers, true);
    sp.set_int(lt::settings_pack::connections_limit, 800);
    sp.set_int(lt::settings_pack::connection_speed, 100);
    sp.set_bool(lt::settings_pack::smooth_connects, false);
    sp.set_bool(lt::settings_pack::allow_multiple_connections_per_ip, true);
    sp.set_int(lt::settings_pack::active_downloads, 64);
    sp.set_int(lt::settings_pack::active_seeds, 64);
    sp.set_int(lt::settings_pack::active_limit, 128);
    sp.set_int(lt::settings_pack::active_checking, 4);
    sp.set_int(lt::settings_pack::max_out_request_queue, 3000);
    sp.set_int(lt::settings_pack::max_allowed_in_request_queue, 1000);
    sp.set_int(lt::settings_pack::request_queue_time, 3);
    sp.set_int(lt::settings_pack::unchoke_slots_limit, 16);
    sp.set_int(lt::settings_pack::choking_algorithm, lt::settings_pack::rate_based_choker);
    sp.set_int(lt::settings_pack::seed_choking_algorithm, lt::settings_pack::fastest_upload);
    sp.set_bool(lt::settings_pack::piece_extent_affinity, true);
    sp.set_int(lt::settings_pack::whole_pieces_threshold, 20);
    sp.set_int(lt::settings_pack::peer_connect_timeout, 7);
    sp.set_int(lt::settings_pack::handshake_timeout, 8);
    sp.set_int(lt::settings_pack::inactivity_timeout, 60);
    sp.set_bool(lt::settings_pack::strict_end_game_mode, false);
    sp.set_int(lt::settings_pack::peer_turnover, 8);
    sp.set_int(lt::settings_pack::peer_turnover_cutoff, 80);
    sp.set_int(lt::settings_pack::peer_turnover_interval, 120);
    sp.set_int(lt::settings_pack::file_pool_size, 500);
    sp.set_int(lt::settings_pack::checking_mem_usage,
               (ram <= 4ULL * 1024 * 1024 * 1024) ? 2048 : 8192);
    sp.set_int(lt::settings_pack::max_peerlist_size, 4000);
    sp.set_int(lt::settings_pack::max_paused_peerlist_size, 2000);
    sp.set_int(lt::settings_pack::max_failcount, 2);
    sp.set_int(lt::settings_pack::min_reconnect_time, 2);
    sp.set_bool(lt::settings_pack::rate_limit_ip_overhead, false);
    sp.set_bool(lt::settings_pack::no_atime_storage, true);
    sp.set_int(lt::settings_pack::utp_gain_factor, 3000);
    sp.set_bool(lt::settings_pack::close_redundant_connections, true);
    sp.set_int(lt::settings_pack::suggest_mode, lt::settings_pack::suggest_read_cache);

    if (const char* allow_local = std::getenv("FLOWINGSIDE_ALLOW_LOCAL_TRACKERS");
        allow_local && *allow_local == '1') {
        sp.set_bool(lt::settings_pack::ssrf_mitigation, false);
    }

    int cores = cpu_count();
    sp.set_int(lt::settings_pack::aio_threads, std::max(4, cores * 2));
    sp.set_int(lt::settings_pack::hashing_threads, std::max(2, cores));
    int max_disk_q = (ram <= 4ULL * 1024 * 1024 * 1024) ? (32 * 1024 * 1024) : (128 * 1024 * 1024);
    sp.set_int(lt::settings_pack::max_queued_disk_bytes, max_disk_q);
    sp.set_int(lt::settings_pack::send_buffer_watermark, 8 * 1024 * 1024);
    sp.set_int(lt::settings_pack::send_buffer_low_watermark, 1 * 1024 * 1024);
    sp.set_int(lt::settings_pack::send_buffer_watermark_factor, 150);

    sp.set_int(lt::settings_pack::alert_queue_size, 4096);
    sp.set_int(lt::settings_pack::alert_mask,
               static_cast<int>(static_cast<unsigned int>(
                   lt::alert_category::error | lt::alert_category::status |
                   lt::alert_category::tracker | lt::alert_category::port_mapping |
                   lt::alert_category::storage)));

    impl_->session = std::make_unique<lt::session>(std::move(params));
    impl_->running.store(true);
    impl_->alert_thread = std::thread([this] { impl_->alert_loop(); });
    log_info("TorrentEngine started on port " + std::to_string(impl_->listen_port) +
             " disk_io=" + impl_->disk_backend_name);
    return true;
}

void TorrentEngine::shutdown() {
    if (!impl_->session) return;

    int requested = 0;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        for (const auto& [h, info] : impl_->by_handle) {
            if (h.is_valid()) {
                h.save_resume_data(lt::torrent_handle::save_info_dict);
                ++requested;
            }
        }
        impl_->pending_resumes = requested;
    }

    // Wait only as long as active resume writes actually need (instant exit when 0 torrents)
    if (requested > 0) {
        std::unique_lock<std::mutex> lk(impl_->mu);
        // Generous cap: with many torrents on a busy disk a short one would drop resume data
        impl_->resume_cv.wait_for(lk, std::chrono::seconds(10),
                                  [&] { return impl_->pending_resumes <= 0; });
    }
    impl_->running.store(false);
    impl_->session->post_session_stats();  // any alert ends the loop's wait immediately
    if (impl_->alert_thread.joinable()) impl_->alert_thread.join();

    std::vector<lt::alert*> tail;
    impl_->session->pop_alerts(&tail);
    for (lt::alert* a : tail) impl_->handle_alert(a);

    try {
        auto state = impl_->session->session_state();
        auto buf = lt::write_session_params_buf(state);
        std::vector<uint8_t> raw(buf.begin(), buf.end());
        impl_->db.set_kv("dht_session_params", raw);
    } catch (...) {
    }

    impl_->session.reset();
    log_info("TorrentEngine shut down cleanly");
}

bool TorrentEngine::add_task(const TaskRecord& task, std::string& err) {
    if (!impl_->session) {
        err = "TorrentEngine not started";
        return false;
    }

    lt::add_torrent_params atp;
    std::vector<uint8_t> raw_torrent;
    std::string ih_hex;
    bool is_private = false;

    SourceKind kind = classify_source(task.source);
    if (kind == SourceKind::Magnet) {
        lt::error_code ec;
        atp = lt::parse_magnet_uri(task.source, ec);
        if (ec) {
            err = "Invalid magnet URI: " + ec.message();
            return false;
        }
        ih_hex = primary_hash_hex(atp.info_hashes);
        // Check if we already cached metadata + resume data
        if (auto cached = impl_->db.find_torrent_meta_by_hash(ih_hex)) {
            if (!cached->resume_data.empty()) {
                lt::error_code rec;
                lt::span<const char> sp(reinterpret_cast<const char*>(cached->resume_data.data()),
                                        cached->resume_data.size());
                auto r_atp = lt::read_resume_data(sp, rec);
                if (!rec) atp = std::move(r_atp);
            } else if (!cached->raw_torrent.empty()) {
                lt::error_code lec;
                lt::span<const char> sp(reinterpret_cast<const char*>(cached->raw_torrent.data()),
                                        cached->raw_torrent.size());
                auto ti = std::make_shared<lt::torrent_info>(sp, lec, lt::from_span);
                if (!lec) atp.ti = ti;
            }
        }
    } else {
        std::vector<char> file_bytes;
        if (kind == SourceKind::TorrentUrl) {
            if (auto cached = impl_->db.find_torrent_meta_by_source(task.source);
                cached && !cached->raw_torrent.empty()) {
                file_bytes.assign(cached->raw_torrent.begin(), cached->raw_torrent.end());
            } else {
                if (!download_torrent_url(task.source, file_bytes, err)) {
                    err = "Failed to download .torrent: " + err;
                    return false;
                }
            }
        } else {
            std::ifstream in(task.source, std::ios::binary);
            if (!in.is_open()) {
                err = "Cannot open .torrent file: " + task.source;
                return false;
            }
            file_bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        raw_torrent.assign(file_bytes.begin(), file_bytes.end());
        lt::span<const char> sp(file_bytes.data(), file_bytes.size());
        lt::load_torrent_limits lim;
        lim.max_pieces = 1000000;
        try {
            atp = lt::load_torrent_buffer(sp, lim);
        } catch (const std::exception& e) {
            err = std::string("Invalid .torrent data: ") + e.what();
            return false;
        }
        if (!atp.ti) {
            err = "Invalid .torrent data: missing torrent_info";
            return false;
        }
        ih_hex = primary_hash_hex(atp.ti->info_hashes());
        is_private = atp.ti->priv();
        impl_->db.upsert_torrent_meta(build_meta_record(*atp.ti, task.source, raw_torrent, &atp));

        if (auto cached = impl_->db.find_torrent_meta_by_hash(ih_hex);
            cached && !cached->resume_data.empty()) {
            lt::error_code rec;
            lt::span<const char> rsp(reinterpret_cast<const char*>(cached->resume_data.data()),
                                     cached->resume_data.size());
            auto r_atp = lt::read_resume_data(rsp, rec);
            if (!rec) {
                r_atp.ti = atp.ti;
                atp = std::move(r_atp);
            }
        }
    }

    // Single-file torrents save directly into save_path/<file>; multi-file torrents create save_path/<torrent_name>/
    std::optional<std::string> loc_opt;
    if (!task.location.empty()) loc_opt = task.location;
    std::filesystem::path save_path = resolve_base_dir(loc_opt, task.caller_cwd);
    std::string base = save_path.string();
    std::error_code fsec;
    std::filesystem::create_directories(save_path, fsec);
    atp.save_path = save_path.string();
    if (atp.ti && atp.ti->num_files() == 1 && !task.output_filename.empty()) {
        atp.renamed_files[lt::file_index_t(0)] = sanitize_name(task.output_filename);
    }

    if (task.status == "paused") {
        atp.flags |= lt::torrent_flags::paused;
    } else {
        atp.flags &= ~lt::torrent_flags::paused;
    }
    atp.flags &= ~lt::torrent_flags::auto_managed;

    if (atp.ti && !task.selected_files.empty()) {
        const auto& fs = ti_files(*atp.ti);
        std::vector<std::string> paths;
        paths.reserve(fs.num_files());
        for (int i = 0; i < fs.num_files(); ++i) paths.push_back(fs.file_path(lt::file_index_t(i)));
        auto sel = parse_file_selection(task.selected_files, paths);
        atp.file_priorities.resize(fs.num_files(), lt::dont_download);
        for (int i = 0; i < fs.num_files(); ++i) {
            if (!fs.pad_file_at(lt::file_index_t(i)) && sel[i]) {
                atp.file_priorities[i] = lt::default_priority;
            }
        }
    }

#if LIBTORRENT_VERSION_NUM >= 20100
    int64_t saved_creation_date = static_cast<int64_t>(atp.creation_date);
    std::string saved_comment = atp.comment;
    std::string saved_creator = atp.created_by;
#else
    int64_t saved_creation_date = atp.ti ? static_cast<int64_t>(atp.ti->creation_date()) : 0;
    std::string saved_comment = atp.ti ? atp.ti->comment() : "";
    std::string saved_creator = atp.ti ? atp.ti->creator() : "";
#endif

    lt::error_code aec;
    lt::torrent_handle h = impl_->session->add_torrent(std::move(atp), aec);
    if (aec || !h.is_valid()) {
        err = "session::add_torrent failed: " + aec.message();
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        Impl::ActiveTorrent info;
        info.task_id = task.id;
        info.handle = h;
        info.selected_files = task.selected_files;
        info.location_base = base;
        info.info_hash = ih_hex;
        info.output_filename = task.output_filename;
        info.creation_date = saved_creation_date;
        info.comment = std::move(saved_comment);
        info.creator = std::move(saved_creator);
        impl_->by_handle[h] = std::move(info);
        impl_->by_task_id[task.id] = h;
    }

    impl_->inject_trackers_and_peers(h, ih_hex, is_private);
    return true;
}

bool TorrentEngine::pause_task(int64_t task_id) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    auto it = impl_->by_task_id.find(task_id);
    if (it == impl_->by_task_id.end() || !it->second.is_valid()) return false;
    it->second.pause();
    it->second.save_resume_data(lt::torrent_handle::save_info_dict);
    return true;
}

bool TorrentEngine::resume_task(int64_t task_id) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    auto it = impl_->by_task_id.find(task_id);
    if (it == impl_->by_task_id.end() || !it->second.is_valid()) return false;
    if (auto hit = impl_->by_handle.find(it->second); hit != impl_->by_handle.end()) {
        hit->second.completion_reported = false;
    }
    it->second.resume();
    return true;
}

bool TorrentEngine::remove_task(int64_t task_id, bool delete_files) {
    lt::torrent_handle h;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->by_task_id.find(task_id);
        if (it == impl_->by_task_id.end()) return false;
        h = it->second;
        impl_->by_task_id.erase(it);
        impl_->by_handle.erase(h);
    }
    if (impl_->session && h.is_valid()) {
        impl_->session->remove_torrent(h, delete_files ? lt::session::delete_files : lt::remove_flags_t{});
    }
    return true;
}

bool TorrentEngine::update_file_selection(int64_t task_id, const std::string& selected_files_spec) {
    lt::torrent_handle h;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->by_task_id.find(task_id);
        if (it == impl_->by_task_id.end()) return false;
        h = it->second;
        if (auto hit = impl_->by_handle.find(h); hit != impl_->by_handle.end()) {
            hit->second.selected_files = selected_files_spec;
        }
    }
    if (h.is_valid()) {
        apply_selection_to_handle(h, selected_files_spec);
    }
    return true;
}

bool TorrentEngine::set_file_wanted(int64_t task_id,
                                    const std::vector<int>& wanted_indices,
                                    const std::vector<int>& unwanted_indices,
                                    std::string* out_selected_spec) {
    lt::torrent_handle h;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->by_task_id.find(task_id);
        if (it == impl_->by_task_id.end()) return false;
        h = it->second;
    }
    if (!h.is_valid()) return false;
    auto tf = h.torrent_file();
    if (!tf) return false;
    const auto& fs = ti_files(*tf);
    int n = fs.num_files();
    if (n <= 0) return false;

    std::vector<lt::download_priority_t> prios = h.get_file_priorities();
    if (static_cast<int>(prios.size()) != n) {
        prios.assign(n, lt::default_priority);
    }
    for (int i = 0; i < n; ++i) {
        if (fs.pad_file_at(lt::file_index_t(i))) {
            prios[i] = lt::dont_download;
        }
    }
    for (int idx : wanted_indices) {
        if (idx >= 0 && idx < n && !fs.pad_file_at(lt::file_index_t(idx))) {
            prios[idx] = lt::default_priority;
        }
    }
    for (int idx : unwanted_indices) {
        if (idx >= 0 && idx < n) {
            prios[idx] = lt::dont_download;
        }
    }
    h.prioritize_files(prios);

    std::ostringstream oss;
    bool first = true;
    for (int i = 0; i < n; ++i) {
        if (!fs.pad_file_at(lt::file_index_t(i)) && prios[i] != lt::dont_download) {
            if (!first) oss << ',';
            oss << i;
            first = false;
        }
    }
    std::string spec = oss.str();
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (auto hit = impl_->by_handle.find(h); hit != impl_->by_handle.end()) {
            hit->second.selected_files = spec;
        }
    }
    if (out_selected_spec) *out_selected_spec = std::move(spec);
    return true;
}

bool TorrentEngine::add_tracker_to_task(int64_t task_id, const std::string& tracker_url) {
    lt::torrent_handle h;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->by_task_id.find(task_id);
        if (it == impl_->by_task_id.end()) return false;
        h = it->second;
    }
    if (!h.is_valid()) return false;
    h.add_tracker(lt::announce_entry(tracker_url));
    h.force_reannounce();
    return true;
}

bool TorrentEngine::reannounce_task(int64_t task_id) {
    lt::torrent_handle h;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->by_task_id.find(task_id);
        if (it == impl_->by_task_id.end()) return false;
        h = it->second;
    }
    if (!h.is_valid()) return false;
    h.force_reannounce();
    return true;
}

bool TorrentEngine::verify_task(int64_t task_id) {
    lt::torrent_handle h;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->by_task_id.find(task_id);
        if (it == impl_->by_task_id.end()) return false;
        h = it->second;
    }
    if (!h.is_valid()) return false;
    h.force_recheck();
    return true;
}

std::optional<TorrentSummary> TorrentEngine::get_task_summary(int64_t task_id) const {
    lt::torrent_handle h;
    TorrentSummary sum;
    bool has_live = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->by_task_id.find(task_id);
        if (it == impl_->by_task_id.end()) return std::nullopt;
        h = it->second;
        if (auto hit = impl_->by_handle.find(h); hit != impl_->by_handle.end()) {
            sum.info_hash = hit->second.info_hash;
            sum.upload_speed_bps = hit->second.upload_speed_bps;
            sum.peers = hit->second.num_peers;
            sum.seeds = hit->second.num_seeds;
            has_live = hit->second.has_live_stats;
        }
    }
    if (has_live) return sum;
    if (!h.is_valid()) return std::nullopt;
    lt::torrent_status st = h.status(lt::status_flags_t{});
    if (sum.info_hash.empty()) sum.info_hash = primary_hash_hex(st.info_hashes);
    sum.upload_speed_bps = static_cast<double>(st.upload_payload_rate);
    sum.peers = st.num_peers;
    sum.seeds = st.num_seeds;
    return sum;
}

Json TorrentEngine::get_task_details(int64_t task_id, const std::string& source_fallback,
                                     uint32_t flags) const {
    lt::torrent_handle h;
    std::string cached_hash;
    int64_t creation_date = 0;
    std::string comment;
    std::string creator;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->by_task_id.find(task_id);
        if (it != impl_->by_task_id.end()) {
            h = it->second;
            if (auto hit = impl_->by_handle.find(h); hit != impl_->by_handle.end()) {
                cached_hash = hit->second.info_hash;
                creation_date = hit->second.creation_date;
                comment = hit->second.comment;
                creator = hit->second.creator;
            }
        }
    }

    Json out = Json::object();
    if (flags & kTdFiles) out["files"] = Json::array();
    if (flags & kTdTrackers) {
        out["trackers"] = Json::array();
        out["web_seeds"] = Json::array();
    }

    if (h.is_valid()) {
        lt::torrent_status st = h.status(lt::status_flags_t{});
        std::string ih = primary_hash_hex(st.info_hashes);
        if (ih.empty()) ih = cached_hash;
        out["info_hash"] = ih;
        out["upload_speed_bps"] = static_cast<double>(st.upload_payload_rate);
        out["peers"] = st.num_peers;
        out["seeds"] = st.num_seeds;

        if (flags & kTdPeers) {
            int peers_sending = 0;
            int peers_getting = 0;
            int webseeds_sending = 0;
            std::vector<lt::peer_info> pinfos;
            h.get_peer_info(pinfos);
            Json peer_list = Json::array();
            peer_list.as_array_mut().reserve(pinfos.size());
            for (const auto& pi : pinfos) {
                if (pi.payload_down_speed > 0) ++peers_sending;
                if (pi.payload_up_speed > 0) ++peers_getting;
                bool is_webseed = (pi.connection_type == lt::peer_info::web_seed ||
                                   pi.connection_type == lt::peer_info::http_seed);
                if (is_webseed && pi.payload_down_speed > 0) ++webseeds_sending;

                std::string pflags;
                if (pi.payload_down_speed > 0) pflags.push_back('D');
                else if (pi.flags & lt::peer_info::interesting) pflags.push_back('d');
                if (pi.payload_up_speed > 0) pflags.push_back('U');
                else if (pi.flags & lt::peer_info::remote_interested) pflags.push_back('u');
                if (pi.flags & lt::peer_info::rc4_encrypted || pi.flags & lt::peer_info::plaintext_encrypted) pflags.push_back('E');
                if (pi.flags & kPeerOutgoingFlag) pflags.push_back('I');
                if (pi.flags & lt::peer_info::utp_socket) pflags.push_back('T');

                std::string ip_str;
                int port_num = 0;
                try {
                    auto ep = peer_remote_ep(pi);
                    ip_str = ep.address().to_string();
                    port_num = static_cast<int>(ep.port());
                } catch (...) {}

                Json pj = Json::object();
                pj["address"] = ip_str;
                pj["port"] = static_cast<int64_t>(port_num);
                pj["clientName"] = pi.client;
                pj["rateToClient"] = static_cast<int64_t>(std::max(0, pi.payload_down_speed));
                pj["rateToPeer"] = static_cast<int64_t>(std::max(0, pi.payload_up_speed));
                pj["progress"] = std::max(0.0, std::min(1.0, static_cast<double>(pi.progress)));
                pj["flagStr"] = pflags;
                peer_list.push_back(std::move(pj));
            }
            out["peers_sending"] = peers_sending;
            out["peers_getting"] = peers_getting;
            out["webseeds_sending"] = webseeds_sending;
            out["peer_list"] = std::move(peer_list);
        }

        if (flags & kTdTrackers) {
            Json trks = Json::array();
            for (const auto& ae : h.trackers()) {
                Json tj = Json::object();
                tj["url"] = ae.url;
                tj["tier"] = static_cast<int>(ae.tier);
                int64_t fails = 0;
                for (const auto& ep : ae.endpoints) {
                    for (const auto& info : ep.info_hashes) {
                        fails += info.fails;
                    }
                }
                tj["fails"] = fails;
                tj["verified"] = ae.verified;
                trks.push_back(std::move(tj));
            }
            out["trackers"] = std::move(trks);

            Json ws = Json::array();
            for (const auto& u : h.url_seeds()) ws.push_back(u);
            out["web_seeds"] = std::move(ws);
        }

        if (flags & (kTdFiles | kTdMeta)) {
            auto tf = h.torrent_file();
            if (tf) {
                if (flags & kTdMeta) {
                    out["is_private"] = tf->priv();
                    out["piece_count"] = tf->num_pieces();
                    out["piece_size"] = tf->piece_length();
                    out["magnet_uri"] = make_magnet_uri_from_ti(*tf);
                    out["creation_date"] = creation_date;
                    out["comment"] = comment;
                    out["creator"] = creator;
                }
                if (flags & kTdFiles) {
                    const auto& fs = ti_files(*tf);
                    int n = fs.num_files();
                    std::vector<int64_t> fp;
                    h.file_progress(fp);
                    std::vector<lt::download_priority_t> prios = h.get_file_priorities();
                    Json files = Json::array();
                    files.as_array_mut().reserve(static_cast<size_t>(n));
                    for (int i = 0; i < n; ++i) {
                        lt::file_index_t idx(i);
                        if (fs.pad_file_at(idx)) continue;
                        int64_t sz = static_cast<int64_t>(fs.file_size(idx));
                        int64_t comp = (i < static_cast<int>(fp.size())) ? fp[i] : 0;
                        bool wanted = (i < static_cast<int>(prios.size())) ? (prios[i] != lt::dont_download) : true;
                        int prio_int = (i < static_cast<int>(prios.size())) ? static_cast<int>(static_cast<uint8_t>(prios[i])) : 4;
                        Json fj = Json::object();
                        fj["index"] = i;
                        fj["path"] = fs.file_path(idx);
                        fj["size"] = sz;
                        fj["completed"] = comp;
                        fj["wanted"] = wanted;
                        fj["priority"] = prio_int;
                        files.push_back(std::move(fj));
                    }
                    out["files"] = std::move(files);
                }
            }
        }
        return out;
    }

    if (auto meta = impl_->db.find_torrent_meta_by_source(source_fallback)) {
        std::string ih = !meta->info_hash_v1.empty() ? meta->info_hash_v1 : meta->info_hash_v2;
        out["info_hash"] = ih;
        if (flags & kTdMeta) {
            out["is_private"] = meta->is_private;
            out["piece_count"] = meta->num_pieces;
            out["piece_size"] = meta->piece_length;
            out["magnet_uri"] = meta->magnet_uri;
        }
        if (flags & kTdFiles) {
            try {
                Json f_arr = Json::parse(meta->files_json);
                Json files = Json::array();
                for (const auto& f : f_arr.as_array()) {
                    Json fj = Json::object();
                    fj["index"] = f.get("index").as_int(0);
                    fj["path"] = f.get("path").as_string();
                    fj["size"] = f.get("size").as_int(0);
                    fj["completed"] = 0;
                    fj["wanted"] = true;
                    fj["priority"] = 4;
                    files.push_back(std::move(fj));
                }
                out["files"] = std::move(files);
            } catch (...) {}
        }
        if (flags & kTdTrackers) {
            try { out["trackers"] = Json::parse(meta->trackers_json); } catch (...) {}
            try { out["web_seeds"] = Json::parse(meta->web_seeds_json); } catch (...) {}
        }
    }
    return out;
}

Json TorrentEngine::probe_torrent(const std::string& source, int timeout_ms) {
    SourceKind kind = classify_source(source);
    if (kind == SourceKind::TorrentFile || kind == SourceKind::TorrentUrl) {
        if (auto cached = impl_->db.find_torrent_meta_by_source(source)) {
            auto peers = impl_->db.get_peers_for_hash(
                !cached->info_hash_v2.empty() ? cached->info_hash_v2 : cached->info_hash_v1, 50);
            Json j = meta_record_to_json(*cached, peers);
            j["cache_hit"] = true;
            return j;
        }

        std::vector<char> file_bytes;
        if (kind == SourceKind::TorrentUrl) {
            std::string err;
            if (!download_torrent_url(source, file_bytes, err)) {
                Json e = Json::object();
                e["error"] = err;
                return e;
            }
        } else {
            std::ifstream in(source, std::ios::binary);
            if (!in.is_open()) {
                Json e = Json::object();
                e["error"] = "Cannot open file: " + source;
                return e;
            }
            file_bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        lt::span<const char> sp(file_bytes.data(), file_bytes.size());
        lt::load_torrent_limits lim;
        lim.max_pieces = 1000000;
        lt::add_torrent_params atp;
        try {
            atp = lt::load_torrent_buffer(sp, lim);
        } catch (const std::exception& e) {
            Json eobj = Json::object();
            eobj["error"] = std::string("Invalid torrent: ") + e.what();
            return eobj;
        }
        if (!atp.ti) {
            Json eobj = Json::object();
            eobj["error"] = "Invalid torrent: missing torrent_info";
            return eobj;
        }
        std::vector<uint8_t> raw(file_bytes.begin(), file_bytes.end());
        auto rec = build_meta_record(*atp.ti, source, raw, &atp);
        impl_->db.upsert_torrent_meta(rec);
        auto peers = impl_->db.get_peers_for_hash(
            !rec.info_hash_v2.empty() ? rec.info_hash_v2 : rec.info_hash_v1, 50);
        Json j = meta_record_to_json(rec, peers);
        j["cache_hit"] = false;
        return j;
    }

    // Magnet URI
    lt::error_code ec;
    lt::add_torrent_params atp = lt::parse_magnet_uri(source, ec);
    if (ec) {
        Json e = Json::object();
        e["error"] = "Invalid magnet URI: " + ec.message();
        return e;
    }
    std::string ih_hex = primary_hash_hex(atp.info_hashes);
    if (auto cached = impl_->db.find_torrent_meta_by_hash(ih_hex);
        cached && !cached->files_json.empty() && cached->files_json != "[]") {
        auto peers = impl_->db.get_peers_for_hash(ih_hex, 50);
        Json j = meta_record_to_json(*cached, peers);
        j["cache_hit"] = true;
        return j;
    }

    if (impl_->session && timeout_ms > 0) {
        atp.save_path = (cache_dir() / "probe_tmp").string();
        std::error_code fsec;
        std::filesystem::create_directories(atp.save_path, fsec);
        atp.flags |= lt::torrent_flags::upload_mode;
        atp.flags &= ~lt::torrent_flags::auto_managed;

        auto waiter = std::make_shared<Impl::ProbeWaiter>();
        lt::torrent_handle h = impl_->session->add_torrent(atp, ec);
        if (!ec && h.is_valid()) {
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->probe_waiters[h] = waiter;
            }
            impl_->inject_trackers_and_peers(h, ih_hex, false);
            {
                std::unique_lock<std::mutex> wlk(waiter->mu);
                waiter->cv.wait_for(wlk, std::chrono::milliseconds(timeout_ms),
                                    [&] { return waiter->done; });
            }
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->probe_waiters.erase(h);
            }
            impl_->session->remove_torrent(h, lt::session::delete_files);
            if (waiter->done) {
                auto peers = impl_->db.get_peers_for_hash(ih_hex, 50);
                Json j = meta_record_to_json(waiter->meta, peers);
                j["cache_hit"] = false;
                return j;
            }
        }
    }

    // Fallback: return what is known directly from the magnet URI
    Json j = Json::object();
    j["kind"] = "torrent";
    if (atp.info_hashes.has_v1()) j["info_hash_v1"] = hash_to_hex(atp.info_hashes.v1);
    if (atp.info_hashes.has_v2()) j["info_hash_v2"] = hash_to_hex(atp.info_hashes.v2);
    j["version"] = torrent_version_str(atp.info_hashes);
    j["name"] = atp.name.empty() ? derive_name_from_source(source) : atp.name;
    j["magnet_uri"] = source;
    Json trks = Json::array();
    for (const auto& u : atp.trackers) trks.push_back(u);
    j["trackers"] = std::move(trks);
    Json ws = Json::array();
    for (const auto& u : atp.url_seeds) ws.push_back(u);
    j["web_seeds"] = std::move(ws);
    j["metadata_fetched"] = false;
    return j;
}

Json TorrentEngine::get_status_info() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    Json j = Json::object();
    j["running"] = impl_->session != nullptr;
    j["listen_port"] = impl_->listen_port;
    j["disk_io"] = impl_->disk_backend_name;
    j["dht_enabled"] = impl_->dht_enabled;
    j["upnp_mapped_tcp"] = impl_->mapped_port_tcp;
    j["upnp_mapped_udp"] = impl_->mapped_port_udp;
    j["active_torrents"] = static_cast<int64_t>(impl_->by_handle.size());
    return j;
}

}  // namespace fs_app
