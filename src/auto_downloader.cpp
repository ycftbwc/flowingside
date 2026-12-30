#include "auto_downloader.hpp"
#include "common.hpp"

#include <pugixml.hpp>
#ifdef __linux__
#include <sys/inotify.h>
#endif
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <regex>
#include <thread>

namespace fs_app {

AutoDownloader::AutoDownloader(const Config& cfg, CacheDB& db, DirectEngine& direct, EnqueueCallback enqueue_cb)
    : cfg_(cfg), db_(db), direct_(direct), enqueue_cb_(std::move(enqueue_cb)) {}

AutoDownloader::~AutoDownloader() {
    stop();
}

void AutoDownloader::start() {
    if (!cfg_.auto_download_is_active()) {
        initial_done_.store(true);
        return;
    }
    if (running_.exchange(true)) return;
    worker_ = std::thread([this] { run_loop(); });
}

void AutoDownloader::stop() {
    {
        std::lock_guard<std::mutex> lk(stop_mu_);
        if (!running_.exchange(false)) return;
    }
    stop_cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void AutoDownloader::scan_watch_dirs() {
    for (const auto& rule : cfg_.auto_download.watch_dirs) {
        if (rule.input.empty()) continue;
        std::error_code ec;
        std::filesystem::path in_dir(rule.input);
        if (!std::filesystem::exists(in_dir, ec) || !std::filesystem::is_directory(in_dir, ec)) continue;

        for (const auto& entry : std::filesystem::directory_iterator(in_dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (!ends_with_icase(entry.path().filename().string(), ".torrent")) continue;

            auto ftime = entry.last_write_time(ec);
            int64_t mtime = std::chrono::duration_cast<std::chrono::seconds>(ftime.time_since_epoch()).count();
            int64_t fsize = static_cast<int64_t>(entry.file_size(ec));
            std::string pstr = entry.path().string();

            if (db_.is_watch_seen(pstr, mtime, fsize)) continue;
            std::string out_dir = rule.output.empty() ? rule.input : rule.output;
            int64_t tid = enqueue_cb_(pstr, out_dir);
            db_.mark_watch_seen(pstr, mtime, fsize, tid);
            log_info("Auto-download watch_dir queued task #" + std::to_string(tid) + ": " + pstr);
        }
    }
}

void AutoDownloader::poll_rss_feeds() {
    for (const auto& feed : cfg_.auto_download.rss_feeds) {
        if (feed.url.empty()) continue;
        std::string xml;
        long status = 0;
        std::string err;
        if (!direct_.fetch_memory(feed.url, xml, nullptr, nullptr, &status, "", "", &err)) {
            log_warn("RSS fetch failed for " + feed.url + ": " + err);
            continue;
        }
        pugi::xml_document doc;
        if (!doc.load_string(xml.c_str())) {
            log_warn("RSS XML parse failed for " + feed.url);
            continue;
        }

        auto matches_filter = [&](const std::string& title) -> bool {
            if (feed.filter.empty()) return true;
            try {
                std::regex re(feed.filter, std::regex_constants::icase);
                return std::regex_search(title, re);
            } catch (...) {
                return to_lower(title).find(to_lower(feed.filter)) != std::string::npos;
            }
        };

        auto process_item = [&](const std::string& guid, const std::string& title, const std::string& link) {
            if (link.empty()) return;
            std::string g = guid.empty() ? link : guid;
            if (db_.is_rss_seen(feed.url, g)) return;
            if (!matches_filter(title)) return;
            int64_t tid = enqueue_cb_(link, feed.output);
            db_.mark_rss_seen(feed.url, g, title, link, tid);
            log_info("Auto-download RSS queued task #" + std::to_string(tid) + ": " + title);
        };

        if (auto rss = doc.child("rss")) {
            auto ch = rss.child("channel");
            for (auto item : ch.children("item")) {
                std::string title = item.child_value("title");
                std::string guid = item.child_value("guid");
                std::string link = item.child("enclosure").attribute("url").as_string();
                if (link.empty()) link = item.child_value("link");
                if (link.empty()) link = item.child_value("torrent:magnetURI");
                process_item(guid, title, trim(link));
            }
        } else if (auto afeed = doc.child("feed")) {
            for (auto entry : afeed.children("entry")) {
                std::string title = entry.child_value("title");
                std::string guid = entry.child_value("id");
                std::string link;
                for (auto ln : entry.children("link")) {
                    std::string rel = ln.attribute("rel").as_string();
                    std::string href = ln.attribute("href").as_string();
                    if (rel == "enclosure" || ends_with_icase(href, ".torrent") ||
                        starts_with_icase(href, "magnet:?")) {
                        link = href;
                        break;
                    }
                    if (link.empty() && !href.empty()) link = href;
                }
                process_item(guid, title, trim(link));
            }
        }
    }
}

void AutoDownloader::run_loop() {
#ifdef __linux__
    int inotify_fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_fd >= 0) {
        for (const auto& rule : cfg_.auto_download.watch_dirs) {
            std::error_code ec;
            if (!rule.input.empty() && std::filesystem::exists(rule.input, ec)) {
                ::inotify_add_watch(inotify_fd, rule.input.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
            }
        }
    }
#else
    int inotify_fd = -1;
#endif

    scan_watch_dirs();
    poll_rss_feeds();
    initial_done_.store(true);

    auto last_poll = std::chrono::steady_clock::now();
    auto last_watch_poll = last_poll;
    char ev_buf[4096];

    while (running_.load()) {
        bool fs_event = false;
        if (inotify_fd >= 0) {
            ssize_t n = ::read(inotify_fd, ev_buf, sizeof(ev_buf));
            if (n > 0) fs_event = true;
        }
        auto now = std::chrono::steady_clock::now();
        if (fs_event) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            scan_watch_dirs();
        } else if (inotify_fd < 0 &&
                   std::chrono::duration_cast<std::chrono::seconds>(now - last_watch_poll).count() >= 2) {
            scan_watch_dirs();
            last_watch_poll = now;
        }
        if (std::chrono::duration_cast<std::chrono::seconds>(now - last_poll).count() >=
            cfg_.auto_download.poll_interval_seconds) {
            scan_watch_dirs();
            poll_rss_feeds();
            last_poll = now;
        }
        std::unique_lock<std::mutex> lk(stop_mu_);
        stop_cv_.wait_for(lk, std::chrono::milliseconds(500), [this] { return !running_.load(); });
    }

    if (inotify_fd >= 0) ::close(inotify_fd);
}

}  // namespace fs_app
