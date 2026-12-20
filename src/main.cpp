#include "cache_db.hpp"
#include "common.hpp"
#include "config.hpp"
#include "daemon.hpp"
#include "direct_engine.hpp"
#include "ipc.hpp"
#include "json.hpp"
#include "sftp_engine.hpp"
#include "soulseek_engine.hpp"
#include "stream_engine.hpp"
#include "torrent_engine.hpp"
#include "tracker_manager.hpp"
#include "version.hpp"
#include "ytdlp_engine.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#if defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace fs_app;

namespace {

void print_usage() {
    std::cout << R"(flowingside — ultra-fast CLI download manager

Usage:
  flowingside add <source>... [--location <dir>] [--filename <name>] [--files <spec>] [--shutdown <time>] [--schedule <time>]
  flowingside info <source>...
  flowingside tasks
  flowingside remove <task_id>... [--delete-files]
  flowingside edit <task_id> [--location <dir>] [--filename <name>] [--files <spec>] [--schedule <time>] [--shutdown <time>] [--source <url>] [--add-tracker <url>]
  flowingside pause <task_id | all>...
  flowingside resume <task_id | all>...
  flowingside status
  flowingside start
  flowingside stop

Time format: 24h, 1w, 30m, 1d12h, 3600 (seconds), or 0/finish (for --shutdown on finish).
File selection (--files): indices/ranges/globs ("0,2-4,*.mkv"), or exclude with ! / ^ ("!*.nfo,!Sample/*").
Media sites / playlists / searches (e.g. YouTube, Twitch, ytsearch5:query, rtmp://) automatically use yt-dlp when installed.
Soulseek P2P: slsk:<query>, slskalbum:<query>, slsk://<user>[/<path>] (configure [soulseek] in config.toml).
)";
}

std::string get_self_exe_path(const char* argv0) {
    char buf[4096];
#if defined(__linux__)
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return std::string(buf);
    }
#elif defined(__FreeBSD__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    size_t len = sizeof(buf);
    if (::sysctl(mib, 4, buf, &len, nullptr, 0) == 0 && len > 1) {
        buf[std::min(len, sizeof(buf) - 1)] = '\0';
        return std::string(buf);
    }
#elif defined(__NetBSD__)
    ssize_t n = ::readlink("/proc/curproc/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return std::string(buf);
    }
#endif
    (void)buf;
    if (argv0 && *argv0) {
        std::string a(argv0);
        std::error_code ec;
        if (a.find('/') != std::string::npos) {
            auto p = std::filesystem::weakly_canonical(a, ec);
            if (!ec && std::filesystem::exists(p, ec)) return p.string();
            return a;
        }
        if (const char* path_env = std::getenv("PATH")) {
            std::stringstream ss(path_env);
            std::string dir;
            while (std::getline(ss, dir, ':')) {
                if (dir.empty()) continue;
                auto cand = std::filesystem::path(dir) / a;
                if (std::filesystem::exists(cand, ec)) return cand.string();
            }
        }
        return a;
    }
    return "flowingside";
}

bool spawn_detached_daemon(const char* argv0) {
    ensure_app_dirs();
    auto sock = runtime_dir() / "daemon.sock";
    if (IpcClient::is_daemon_reachable(sock)) return true;

    std::string exe = get_self_exe_path(argv0);
    pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        ::setsid();
        pid_t pid2 = ::fork();
        if (pid2 < 0) ::_exit(1);
        if (pid2 > 0) ::_exit(0);

        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        ::execl(exe.c_str(), exe.c_str(), "--daemon", nullptr);
        ::execlp("flowingside", "flowingside", "--daemon", nullptr);
        ::_exit(127);
    }

    // Reap intermediate child immediately
    int st = 0;
    ::waitpid(pid, &st, 0);

    // Wait up to 5s for daemon socket to come up
    for (int i = 0; i < 100; ++i) {
        if (IpcClient::is_daemon_reachable(sock)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return IpcClient::is_daemon_reachable(sock);
}

void print_tasks_table(const Json& tasks_arr) {
    const auto& arr = tasks_arr.as_array();
    if (arr.empty()) {
        std::cout << "No tasks.\n";
        return;
    }
    std::cout << std::left
              << std::setw(5) << "ID"
              << std::setw(9) << "TYPE"
              << std::setw(13) << "STATUS"
              << std::setw(9) << "PROG"
              << std::setw(13) << "SPEED"
              << std::setw(10) << "ETA"
              << "NAME\n";
    for (const auto& t : arr) {
        uint64_t tot = static_cast<uint64_t>(std::max<int64_t>(0, t.get("total_bytes").as_int(0)));
        uint64_t dl = static_cast<uint64_t>(std::max<int64_t>(0, t.get("downloaded_bytes").as_int(0)));
        std::string prog = "--";
        if (t.get("status").as_string() == "completed") prog = "100%";
        else if (tot > 0) {
            double pct = (100.0 * dl) / tot;
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(1) << pct << "%";
            prog = oss.str();
        } else if (dl > 0) {
            prog = format_bytes(dl);
        }
        int64_t eta = t.get("eta_seconds").as_int(-1);
        std::cout << std::left
                  << std::setw(5) << t.get("id").as_int(0)
                  << std::setw(9) << t.get("type").as_string()
                  << std::setw(13) << t.get("status").as_string()
                  << std::setw(9) << prog
                  << std::setw(13) << format_speed(t.get("speed_bps").as_double(0.0))
                  << std::setw(10) << format_duration(eta)
                  << t.get("name").as_string() << "\n";
    }
}

void print_info_items(const Json& items_arr) {
    for (const auto& item : items_arr.as_array()) {
        if (item.contains("error")) {
            std::cout << "Error: " << item.get("error").as_string() << "\n";
            continue;
        }
        std::string kind = item.get("kind").as_string();
        std::cout << "=== " << kind << (item.get("cache_hit").as_bool(false) ? " [cached]" : " [live]") << " ===\n";
        for (const auto& [k, v] : item.as_object()) {
            if (k == "kind" || k == "cache_hit") continue;
            if (k == "files" && v.is_array()) {
                std::cout << "  files (" << v.as_array().size() << "):\n";
                for (const auto& f : v.as_array()) {
                    int64_t idx = f.get("index").as_int(0);
                    uint64_t sz = static_cast<uint64_t>(std::max<int64_t>(0, f.get("size").as_int(0)));
                    std::cout << "    [" << idx << "] " << std::setw(10) << std::right << format_bytes(sz)
                              << "  " << std::left << f.get("path").as_string();
                    if (kind == "soulseek") {
                        std::string q = f.get("quality").as_string();
                        int64_t srcs = f.get("sources").as_int(0);
                        std::string peer = f.get("peer").as_string();
                        bool sfree = f.get("slots_free").as_bool(false);
                        int64_t qlen = f.get("queue_len").as_int(0);
                        if (!q.empty()) std::cout << "  [" << q << "]";
                        if (srcs > 0) std::cout << "  (" << srcs << " src" << (srcs == 1 ? "" : "s") << ")";
                        if (!peer.empty()) {
                            std::cout << "  peer=" << peer
                                      << (sfree ? " free" : (" q=" + std::to_string(qlen)));
                        }
                    }
                    std::cout << "\n";
                }
            } else if ((k == "variants" || k == "tracks") && v.is_array()) {
                std::cout << "  " << k << " (" << v.as_array().size() << "):\n";
                for (const auto& t : v.as_array()) {
                    int64_t idx = t.get("index").as_int(0);
                    std::string tk = t.get("kind").as_string();
                    std::string res = t.get("resolution").as_string();
                    int64_t bw = t.get("bandwidth").as_int(0);
                    std::string codecs = t.get("codecs").as_string();
                    std::string lang = t.get("language").as_string();
                    std::string fmt_id = t.get("format_id").as_string();
                    std::string ext = t.get("ext").as_string();
                    std::cout << "    [" << idx << "] " << tk;
                    if (!res.empty()) std::cout << " " << res;
                    if (bw > 0) std::cout << " " << (bw / 1000) << "kbps";
                    if (!codecs.empty()) std::cout << " (" << codecs << ")";
                    if (!lang.empty()) std::cout << " [" << lang << "]";
                    if (!fmt_id.empty() || !ext.empty()) {
                        std::cout << " [";
                        if (!fmt_id.empty()) std::cout << "id=" << fmt_id;
                        if (!fmt_id.empty() && !ext.empty()) std::cout << " ";
                        if (!ext.empty()) std::cout << ext;
                        std::cout << "]";
                    }
                    std::cout << "\n";
                }
            } else if (v.is_array() || v.is_object()) {
                std::cout << "  " << k << ": " << v.dump() << "\n";
            } else if (v.is_string()) {
                std::cout << "  " << k << ": " << v.as_string() << "\n";
            } else if (v.is_bool()) {
                std::cout << "  " << k << ": " << (v.as_bool() ? "true" : "false") << "\n";
            } else if (v.is_int()) {
                std::cout << "  " << k << ": " << v.as_int() << "\n";
            } else if (v.is_double()) {
                std::cout << "  " << k << ": " << v.as_double() << "\n";
            }
        }
    }
}

Json offline_probe_info(const std::vector<std::string>& sources) {
    ensure_app_dirs();
    Config cfg = Config::load();
    CacheDB db(cache_dir() / "cache.db");
    TrackerManager tm(db);
    DirectEngine direct(db);
    SftpEngine sftp(db);
    StreamEngine stream(db, direct);
    TorrentEngine torrent(db, tm, nullptr);
    YtDlpEngine ytdlp(db);
    std::unique_ptr<SoulseekEngine> soulseek;

    bool need_lt_session = false;
    bool need_slsk = false;
    for (const auto& s : sources) {
        SourceKind sk = classify_source(s);
        if (sk == SourceKind::Magnet) need_lt_session = true;
        if (sk == SourceKind::Soulseek) need_slsk = true;
    }
    if (need_lt_session) torrent.start(cache_dir());
    if (need_slsk) soulseek = std::make_unique<SoulseekEngine>(db, cfg);

    Json items = Json::array();
    for (const auto& s : sources) {
        items.push_back(probe_source_unified(s, direct, sftp, stream, torrent, ytdlp, soulseek.get()));
    }
    if (soulseek) soulseek->shutdown();
    if (need_lt_session) torrent.shutdown();
    return items;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::string_view(argv[1]) == "--daemon") {
        Daemon d;
        return d.run();
    }

    if (argc < 2) {
        print_usage();
        return 1;
    }

    std::string cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        print_usage();
        return 0;
    }
    if (cmd == "-v" || cmd == "-V" || cmd == "--version") {
        std::cout << "flowingside " << kVersion << "\n";
        return 0;
    }

    ensure_app_dirs();
    auto sock = runtime_dir() / "daemon.sock";
    bool json_out = false;
    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--json") json_out = true;
        else args.push_back(std::move(a));
    }

    if (cmd == "start") {
        if (!spawn_detached_daemon(argv[0])) {
            std::cerr << "Failed to start flowingside daemon\n";
            return 1;
        }
        Json req = Json::object();
        req["cmd"] = "start";
        Json resp;
        std::string err;
        if (!IpcClient::request(sock, req, resp, err)) {
            std::cerr << "Error contacting daemon: " << err << "\n";
            return 1;
        }
        std::cout << (json_out ? resp.dump(2) : "flowingside started (detached; auto-exits when idle).\n");
        if (!json_out) std::cout << "";
        return 0;
    }

    if (cmd == "stop") {
        if (!IpcClient::is_daemon_reachable(sock)) {
            std::cout << "flowingside is not running.\n";
            return 0;
        }
        Json req = Json::object();
        req["cmd"] = "stop";
        Json resp;
        std::string err;
        if (!IpcClient::request(sock, req, resp, err)) {
            std::cerr << "Error stopping daemon: " << err << "\n";
            return 1;
        }
        auto pid_path = runtime_dir() / "daemon.pid";
        std::error_code ec;
        for (int i = 0; i < 200; ++i) {
            if (!IpcClient::is_daemon_reachable(sock) && !std::filesystem::exists(pid_path, ec)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        std::cout << (json_out ? resp.dump(2) : "Paused all tasks and stopped flowingside.\n");
        return 0;
    }

    if (cmd == "add") {
        Json req = Json::object();
        req["cmd"] = "add";
        req["cwd"] = std::filesystem::current_path().string();
        Json sources = Json::array();

        for (size_t i = 0; i < args.size(); ++i) {
            const std::string& a = args[i];
            if (a == "--location" && i + 1 < args.size()) {
                req["location"] = args[++i];
            } else if (a == "--filename" && i + 1 < args.size()) {
                req["filename"] = args[++i];
            } else if (a == "--files" && i + 1 < args.size()) {
                req["files"] = args[++i];
            } else if (a == "--schedule" && i + 1 < args.size()) {
                auto sec = parse_duration_seconds(args[++i]);
                if (!sec) {
                    std::cerr << "Invalid --schedule duration\n";
                    return 1;
                }
                req["schedule_seconds"] = *sec;
            } else if (a == "--shutdown" && i + 1 < args.size()) {
                auto sec = parse_duration_seconds(args[++i]);
                if (!sec) {
                    std::cerr << "Invalid --shutdown duration\n";
                    return 1;
                }
                req["shutdown_seconds"] = *sec;
            } else if (!a.empty() && a[0] == '-') {
                std::cerr << "Unknown option: " << a << "\n";
                return 1;
            } else {
                // Resolve relative local .torrent path against caller CWD
                std::string src = a;
                if (src.find("://") == std::string::npos && !starts_with_icase(src, "magnet:?")) {
                    std::error_code ec;
                    std::filesystem::path p(src);
                    if (p.is_relative() && std::filesystem::exists(p, ec)) {
                        src = std::filesystem::canonical(p, ec).string();
                    }
                }
                sources.push_back(src);
            }
        }
        if (sources.as_array().empty() && !req.contains("shutdown_seconds")) {
            std::cerr << "No download source specified.\n";
            return 1;
        }
        req["sources"] = std::move(sources);

        if (!spawn_detached_daemon(argv[0])) {
            std::cerr << "Failed to start flowingside daemon\n";
            return 1;
        }
        Json resp;
        std::string err;
        if (!IpcClient::request(sock, req, resp, err)) {
            std::cerr << "IPC error: " << err << "\n";
            return 1;
        }
        if (json_out) {
            std::cout << resp.dump(2) << "\n";
        } else {
            std::cout << "Queued task ID(s):";
            for (const auto& id : resp.get("created_ids").as_array()) {
                std::cout << " " << id.as_int();
            }
            std::cout << "\n";
        }
        return resp.get("ok").as_bool(false) ? 0 : 1;
    }

    if (cmd == "info") {
        std::vector<std::string> srcs;
        for (const auto& a : args) {
            if (!a.empty() && a[0] == '-') continue;
            std::string s = a;
            if (s.find("://") == std::string::npos && !starts_with_icase(s, "magnet:?")) {
                std::error_code ec;
                std::filesystem::path p(s);
                if (p.is_relative() && std::filesystem::exists(p, ec)) {
                    s = std::filesystem::canonical(p, ec).string();
                }
            }
            srcs.push_back(std::move(s));
        }
        if (srcs.empty()) {
            std::cerr << "Usage: flowingside info <source>...\n";
            return 1;
        }
        Json items;
        if (IpcClient::is_daemon_reachable(sock)) {
            Json req = Json::object();
            req["cmd"] = "info";
            Json jsrcs = Json::array();
            for (const auto& s : srcs) jsrcs.push_back(s);
            req["sources"] = std::move(jsrcs);
            Json resp;
            std::string err;
            if (!IpcClient::request(sock, req, resp, err)) {
                std::cerr << "IPC error: " << err << "\n";
                return 1;
            }
            items = resp.get("items");
        } else {
            items = offline_probe_info(srcs);
        }
        if (json_out) std::cout << items.dump(2) << "\n";
        else print_info_items(items);
        return 0;
    }

    if (cmd == "tasks") {
        Json resp;
        if (IpcClient::is_daemon_reachable(sock)) {
            Json req = Json::object();
            req["cmd"] = "tasks";
            std::string err;
            if (!IpcClient::request(sock, req, resp, err)) {
                std::cerr << "IPC error: " << err << "\n";
                return 1;
            }
        } else {
            CacheDB db(cache_dir() / "cache.db");
            auto tasks = db.list_tasks();
            int64_t now_ts = now_unix();
            sort_tasks_by_eta(tasks, now_ts);
            Json arr = Json::array();
            for (const auto& t : tasks) {
                Json tj = Json::object();
                tj["id"] = t.id;
                tj["type"] = t.type;
                tj["status"] = t.status;
                tj["total_bytes"] = static_cast<int64_t>(t.total_bytes);
                tj["downloaded_bytes"] = static_cast<int64_t>(t.downloaded_bytes);
                tj["speed_bps"] = t.speed_bps;
                tj["eta_seconds"] = (t.status == "scheduled" && t.scheduled_at > 0)
                                        ? std::max<int64_t>(0, t.scheduled_at - now_ts)
                                        : t.eta_seconds;
                tj["name"] = t.name;
                arr.push_back(std::move(tj));
            }
            resp = Json::object();
            resp["ok"] = true;
            resp["tasks"] = std::move(arr);
        }
        if (json_out) std::cout << resp.dump(2) << "\n";
        else print_tasks_table(resp.get("tasks"));
        return 0;
    }

    if (cmd == "status") {
        Json resp;
        if (IpcClient::is_daemon_reachable(sock)) {
            Json req = Json::object();
            req["cmd"] = "status";
            std::string err;
            if (!IpcClient::request(sock, req, resp, err)) {
                std::cerr << "IPC error: " << err << "\n";
                return 1;
            }
        } else {
            CacheDB db(cache_dir() / "cache.db");
            Config cfg = Config::load();
            resp = Json::object();
            resp["ok"] = true;
            resp["daemon_running"] = false;
            resp["cache"] = db.get_cache_stats();
            resp["remote_api"] = Json(JsonObject{
                {"configured", Json(cfg.remote_is_active())},
                {"bind", Json(cfg.remote.bind)},
                {"port", Json(cfg.remote.port)},
            });
            resp["auto_download"] = Json(JsonObject{
                {"configured", Json(cfg.auto_download_is_active())},
            });
            std::string ybin = YtDlpEngine::find_binary();
            resp["ytdlp"] = Json(JsonObject{
                {"available", Json(!ybin.empty())},
                {"binary", Json(ybin)},
            });
            resp["soulseek"] = Json(JsonObject{
                {"configured", Json(cfg.soulseek_is_configured())},
                {"server", Json(cfg.soulseek.server)},
            });
        }
        std::cout << resp.dump(2) << "\n";
        return 0;
    }

    if (cmd == "remove") {
        Json req = Json::object();
        req["cmd"] = "remove";
        bool del_files = false;
        Json ids = Json::array();
        for (const auto& a : args) {
            if (a == "--delete-files") del_files = true;
            else {
                try { ids.push_back(static_cast<int64_t>(std::stoll(a))); } catch (...) {}
            }
        }
        req["delete_files"] = del_files;
        req["ids"] = std::move(ids);
        if (IpcClient::is_daemon_reachable(sock)) {
            Json resp;
            std::string err;
            if (!IpcClient::request(sock, req, resp, err)) {
                std::cerr << "IPC error: " << err << "\n";
                return 1;
            }
            if (json_out) std::cout << resp.dump(2) << "\n";
            else std::cout << "Removed: " << resp.get("removed_ids").dump() << "\n";
        } else {
            CacheDB db(cache_dir() / "cache.db");
            Json rem = Json::array();
            for (const auto& idv : req.get("ids").as_array()) {
                int64_t id = idv.as_int(0);
                if (db.delete_task(id)) rem.push_back(id);
            }
            std::cout << "Removed: " << rem.dump() << "\n";
        }
        return 0;
    }

    if (cmd == "pause" || cmd == "resume") {
        Json req = Json::object();
        req["cmd"] = cmd;
        Json ids = Json::array();
        for (const auto& a : args) {
            if (a == "all") req["target"] = "all";
            else {
                try { ids.push_back(static_cast<int64_t>(std::stoll(a))); } catch (...) {}
            }
        }
        req["ids"] = std::move(ids);

        if (cmd == "resume" && !IpcClient::is_daemon_reachable(sock)) {
            spawn_detached_daemon(argv[0]);
        }
        if (IpcClient::is_daemon_reachable(sock)) {
            Json resp;
            std::string err;
            if (!IpcClient::request(sock, req, resp, err)) {
                std::cerr << "IPC error: " << err << "\n";
                return 1;
            }
            std::cout << (json_out ? resp.dump(2) : (cmd + " ok\n"));
        } else {
            CacheDB db(cache_dir() / "cache.db");
            for (const auto& idv : req.get("ids").as_array()) {
                if (auto t = db.get_task(idv.as_int(0))) {
                    TaskRecord upd = *t;
                    upd.status = (cmd == "pause") ? "paused" : "queued";
                    db.update_task(upd);
                }
            }
            std::cout << cmd << " ok\n";
        }
        return 0;
    }

    if (cmd == "edit") {
        if (args.empty()) {
            std::cerr << "Usage: flowingside edit <task_id> [options]\n";
            return 1;
        }
        int64_t id = 0;
        try { id = std::stoll(args[0]); } catch (...) {
            std::cerr << "Invalid task id\n";
            return 1;
        }
        Json req = Json::object();
        req["cmd"] = "edit";
        req["id"] = id;
        for (size_t i = 1; i < args.size(); ++i) {
            const std::string& a = args[i];
            if (a == "--location" && i + 1 < args.size()) req["location"] = args[++i];
            else if (a == "--filename" && i + 1 < args.size()) req["filename"] = args[++i];
            else if (a == "--files" && i + 1 < args.size()) req["files"] = args[++i];
            else if (a == "--source" && i + 1 < args.size()) req["source"] = args[++i];
            else if (a == "--add-tracker" && i + 1 < args.size()) req["add_tracker"] = args[++i];
            else if (a == "--schedule" && i + 1 < args.size()) {
                auto sec = parse_duration_seconds(args[++i]);
                if (!sec) { std::cerr << "Invalid duration\n"; return 1; }
                req["schedule_seconds"] = *sec;
            } else if (a == "--shutdown" && i + 1 < args.size()) {
                auto sec = parse_duration_seconds(args[++i]);
                if (!sec) { std::cerr << "Invalid duration\n"; return 1; }
                req["shutdown_seconds"] = *sec;
            }
        }
        if (IpcClient::is_daemon_reachable(sock)) {
            Json resp;
            std::string err;
            if (!IpcClient::request(sock, req, resp, err)) {
                std::cerr << "IPC error: " << err << "\n";
                return 1;
            }
            if (!resp.get("ok").as_bool(false)) {
                std::cerr << resp.get("error").as_string() << "\n";
                return 1;
            }
            std::cout << (json_out ? resp.dump(2) : "Updated task #" + std::to_string(id) + "\n");
        } else {
            CacheDB db(cache_dir() / "cache.db");
            auto t = db.get_task(id);
            if (!t) { std::cerr << "Task not found\n"; return 1; }
            TaskRecord upd = *t;
            if (req.contains("location")) upd.location = req.get("location").as_string();
            if (req.contains("filename")) upd.output_filename = req.get("filename").as_string();
            if (req.contains("files")) upd.selected_files = req.get("files").as_string();
            if (req.contains("source")) upd.source = req.get("source").as_string();
            if (req.contains("schedule_seconds")) {
                int64_t sec = req.get("schedule_seconds").as_int(0);
                upd.scheduled_at = sec > 0 ? (now_unix() + sec) : 0;
                if (sec > 0 && upd.status != "completed") upd.status = "scheduled";
            }
            db.update_task(upd);
            std::cout << "Updated task #" << id << "\n";
        }
        return 0;
    }

    std::cerr << "Unknown command: " << cmd << "\n";
    print_usage();
    return 1;
}
