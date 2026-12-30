#include "tracker_manager.hpp"
#include "common.hpp"
#include "version.hpp"

#include <curl/curl.h>

#include <cstdlib>
#include <sstream>
#include <unordered_set>

namespace fs_app {

const std::vector<std::string>& TrackerManager::builtin_list_urls() {
    static const std::vector<std::string> urls = {
        "https://raw.githubusercontent.com/ngosang/trackerslist/master/trackers_all.txt",
        "https://raw.githubusercontent.com/XIU2/TrackersListCollection/refs/heads/master/all.txt",
        "https://raw.githubusercontent.com/kris3713/UltimateBTTrackersList/master/ultimate_trackers.txt",
    };
    return urls;
}

TrackerManager::TrackerManager(CacheDB& db) : db_(db) {}

namespace {
struct FetchItem {
    std::string url;
    std::string body;
    std::string etag;
    std::string last_modified;
    long status = 0;
    CURL* easy = nullptr;
    curl_slist* req_headers = nullptr;
};

size_t write_str_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* s = static_cast<std::string*>(userdata);
    size_t n = size * nmemb;
    if (s->size() + n > 16 * 1024 * 1024) return 0;  // 16 MiB cap
    s->append(ptr, n);
    return n;
}

size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* item = static_cast<FetchItem*>(userdata);
    size_t n = size * nitems;
    std::string k, v;
    if (parse_http_header_line(std::string_view(buffer, n), k, v)) {
        if (k == "etag") item->etag = std::move(v);
        else if (k == "last-modified") item->last_modified = std::move(v);
    }
    return n;
}

std::string classify_tracker_protocol(const std::string& url) {
    std::string s = to_lower(url);
    if (s.starts_with("udp://")) return "udp";
    if (s.starts_with("https://")) return "https";
    if (s.starts_with("http://")) return "http";
    if (s.starts_with("wss://")) return "wss";
    if (s.starts_with("ws://")) return "ws";
    return "";
}
}  // namespace

int TrackerManager::sync_lists(bool force) {
    if (const char* dis = std::getenv("FLOWINGSIDE_DISABLE_TRACKER_SYNC"); dis && *dis == '1') {
        return 0;
    }

    int64_t now = now_unix();
    constexpr int64_t kRefreshInterval = 6 * 3600;  // 6 hours
    const auto& urls = builtin_list_urls();

    std::vector<FetchItem> items;
    items.reserve(urls.size());
    for (const auto& u : urls) {
        int64_t last_fetched = 0;
        auto validators = db_.get_tracker_list_validators(u, last_fetched);
        if (!force && last_fetched > 0 && (now - last_fetched) < kRefreshInterval) {
            continue;
        }
        FetchItem fi;
        fi.url = u;
        if (validators) {
            if (!validators->first.empty()) {
                fi.req_headers = curl_slist_append(fi.req_headers, ("If-None-Match: " + validators->first).c_str());
            }
            if (!validators->second.empty()) {
                fi.req_headers = curl_slist_append(fi.req_headers, ("If-Modified-Since: " + validators->second).c_str());
            }
        }
        items.push_back(std::move(fi));
    }

    if (items.empty()) return 0;

    CURLM* multi = curl_multi_init();
    if (!multi) return 0;

    for (auto& it : items) {
        it.easy = curl_easy_init();
        curl_easy_setopt(it.easy, CURLOPT_URL, it.url.c_str());
        curl_easy_setopt(it.easy, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(it.easy, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
        curl_easy_setopt(it.easy, CURLOPT_TIMEOUT_MS, 15000L);
        curl_easy_setopt(it.easy, CURLOPT_USERAGENT, kUserAgent);
        curl_easy_setopt(it.easy, CURLOPT_WRITEFUNCTION, write_str_cb);
        curl_easy_setopt(it.easy, CURLOPT_WRITEDATA, &it.body);
        curl_easy_setopt(it.easy, CURLOPT_HEADERFUNCTION, header_cb);
        curl_easy_setopt(it.easy, CURLOPT_HEADERDATA, &it);
        curl_easy_setopt(it.easy, CURLOPT_NOSIGNAL, 1L);
        if (it.req_headers) {
            curl_easy_setopt(it.easy, CURLOPT_HTTPHEADER, it.req_headers);
        }
        curl_multi_add_handle(multi, it.easy);
    }

    int still_running = 0;
    do {
        curl_multi_perform(multi, &still_running);
        if (still_running) {
            curl_multi_poll(multi, nullptr, 0, 50, nullptr);
        }
    } while (still_running > 0 && !cancelled_.load());
    const bool aborted = still_running > 0;

    std::unordered_set<std::string> seen;
    std::vector<TrackerRecord> batch;
    int total_parsed = 0;

    for (auto& it : items) {
        curl_easy_getinfo(it.easy, CURLINFO_RESPONSE_CODE, &it.status);
        curl_multi_remove_handle(multi, it.easy);
        curl_easy_cleanup(it.easy);
        if (it.req_headers) curl_slist_free_all(it.req_headers);
        if (aborted) continue;  // bodies may be cut off; the next start fetches them again

        if (it.status == 304) {
            db_.set_tracker_list_meta(it.url, it.etag, it.last_modified, 0);
            continue;
        }
        if (it.status >= 200 && it.status < 300 && !it.body.empty()) {
            std::istringstream iss(it.body);
            std::string line;
            int count_this = 0;
            while (std::getline(iss, line)) {
                std::string t = trim(line);
                if (t.empty() || t[0] == '#') continue;
                std::string proto = classify_tracker_protocol(t);
                if (proto.empty()) continue;
                ++count_this;
                if (seen.insert(t).second) {
                    TrackerRecord rec;
                    rec.url = t;
                    rec.protocol = proto;
                    rec.source_list = it.url;
                    rec.score = (proto == "udp" || proto == "https") ? 60.0 : 50.0;
                    batch.push_back(std::move(rec));
                }
            }
            total_parsed += count_this;
            db_.set_tracker_list_meta(it.url, it.etag, it.last_modified, count_this);
        }
    }
    curl_multi_cleanup(multi);

    if (aborted) return 0;

    if (!batch.empty()) {
        db_.upsert_trackers_batch(batch);
    }
    last_sync_ts_.store(now);
    log_info("Tracker sync complete: parsed=" + std::to_string(total_parsed) +
             " unique_inserted=" + std::to_string(batch.size()));
    return static_cast<int>(batch.size());
}

std::vector<std::string> TrackerManager::get_best_trackers(size_t limit) {
    auto recs = db_.get_best_trackers(limit);
    std::vector<std::string> out;
    out.reserve(recs.size());
    for (auto& r : recs) out.push_back(std::move(r.url));
    return out;
}

void TrackerManager::record_success(const std::string& url, int latency_ms, int peers) {
    db_.record_tracker_result(url, true, latency_ms, peers);
}

void TrackerManager::record_failure(const std::string& url) {
    db_.record_tracker_result(url, false, 0, 0);
}

}  // namespace fs_app
