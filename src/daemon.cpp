#include "daemon.hpp"
#include "common.hpp"

#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <cerrno>
#include <poll.h>
#include <fstream>
#include <sstream>
#include <thread>

namespace fs_app {

namespace {
std::atomic<bool>* g_sig_stop = nullptr;
int g_wake_pipe[2] = {-1, -1};

// Async-signal-safe: ends the main loop's wait right away instead of at its next tick
void wake_main_loop() {
    if (g_wake_pipe[1] < 0) return;
    const int saved = errno;
    const char b = 1;
    ssize_t ignored = ::write(g_wake_pipe[1], &b, 1);
    (void)ignored;
    errno = saved;
}

void signal_handler(int) {
    if (g_sig_stop) g_sig_stop->store(true);
    wake_main_loop();
}

Json task_to_json(const TaskRecord& t, int64_t now_ts) {
    Json j = Json::object();
    j["id"] = t.id;
    j["type"] = t.type;
    j["source"] = t.source;
    j["name"] = t.name;
    j["location"] = t.location;
    j["output_filename"] = t.output_filename;
    j["selected_files"] = t.selected_files;
    j["status"] = t.status;
    j["created_at"] = t.created_at;
    j["scheduled_at"] = t.scheduled_at;
    j["started_at"] = t.started_at;
    j["finished_at"] = t.finished_at;
    j["total_bytes"] = static_cast<int64_t>(t.total_bytes);
    j["downloaded_bytes"] = static_cast<int64_t>(t.downloaded_bytes);
    j["uploaded_bytes"] = static_cast<int64_t>(t.uploaded_bytes);
    j["speed_bps"] = t.speed_bps;
    int64_t eta = t.eta_seconds;
    if (t.status == "scheduled" && t.scheduled_at > 0) {
        eta = std::max<int64_t>(0, t.scheduled_at - now_ts);
    }
    j["eta_seconds"] = eta;
    j["error_msg"] = t.error_msg;
    return j;
}
}  // namespace

Daemon::Daemon() = default;

Daemon::~Daemon() {
    release_pid_lock();
}

bool Daemon::acquire_pid_lock() {
    ensure_app_dirs();
    auto pid_path = runtime_dir() / "daemon.pid";
    pid_fd_ = ::open(pid_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (pid_fd_ < 0) return false;
    if (::flock(pid_fd_, LOCK_EX | LOCK_NB) != 0) {
        ::close(pid_fd_);
        pid_fd_ = -1;
        return false;
    }
    ::ftruncate(pid_fd_, 0);
    std::string pid_s = std::to_string(::getpid()) + "\n";
    ::write(pid_fd_, pid_s.data(), pid_s.size());
    return true;
}

void Daemon::release_pid_lock() {
    if (pid_fd_ >= 0) {
        ::flock(pid_fd_, LOCK_UN);
        ::close(pid_fd_);
        pid_fd_ = -1;
        std::error_code ec;
        std::filesystem::remove(runtime_dir() / "daemon.pid", ec);
    }
}

int Daemon::run() {
    ensure_app_dirs();
    init_logger(state_dir() / "daemon.log", LogLevel::Info);

    if (!acquire_pid_lock()) {
        log_info("Another daemon already holds lock; exiting");
        return 0;
    }

    g_sig_stop = &stop_requested_;
    if (g_wake_pipe[0] < 0 && ::pipe(g_wake_pipe) == 0) {
        for (int fd : g_wake_pipe) {
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            ::fcntl(fd, F_SETFL, O_NONBLOCK);
        }
    }
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    std::signal(SIGPIPE, SIG_IGN);

    cfg_ = Config::load();
    db_ = std::make_unique<CacheDB>(cache_dir() / "cache.db");
    trackers_ = std::make_unique<TrackerManager>(*db_);
    direct_ = std::make_unique<DirectEngine>(*db_);
    sftp_ = std::make_unique<SftpEngine>(*db_);
    stream_ = std::make_unique<StreamEngine>(*db_, *direct_);
    ytdlp_ = std::make_unique<YtDlpEngine>(*db_);
    soulseek_ = std::make_unique<SoulseekEngine>(*db_, cfg_);

    torrent_ = std::make_unique<TorrentEngine>(*db_, *trackers_, [this](const TorrentStatusUpdate& u) {
        if (u.status == "downloading" && u.name.empty()) {
            db_->update_task_progress(u.task_id, u.status, u.total_bytes, u.downloaded_bytes,
                                      u.uploaded_bytes, u.speed_bps, u.eta_seconds, u.error_msg);
            last_activity_ms_.store(now_ms());
            return;
        }
        auto cur = db_->get_task(u.task_id);
        if (!cur) return;
        std::string name = u.name.empty() ? cur->name : u.name;
        if (u.status == "downloading" && name == cur->name && cur->status == "downloading") {
            db_->update_task_progress(u.task_id, u.status, u.total_bytes, u.downloaded_bytes,
                                      u.uploaded_bytes, u.speed_bps, u.eta_seconds, u.error_msg);
            last_activity_ms_.store(now_ms());
            return;
        }
        TaskRecord upd = *cur;
        upd.name = name;
        upd.status = u.status;
        upd.total_bytes = u.total_bytes;
        upd.downloaded_bytes = u.downloaded_bytes;
        upd.uploaded_bytes = u.uploaded_bytes;
        upd.speed_bps = u.speed_bps;
        upd.eta_seconds = u.eta_seconds;
        upd.error_msg = u.error_msg;
        if (upd.status == "completed" && upd.finished_at == 0) upd.finished_at = now_unix();
        db_->update_task(upd);
        if (upd.status == "downloading") last_activity_ms_.store(now_ms());
    });
    torrent_->start(cache_dir());

    auto_dl_ = std::make_unique<AutoDownloader>(cfg_, *db_, *direct_, [this](const std::string& src, const std::string& out_dir) {
        std::string cwd = out_dir.empty() ? state_dir().string() : out_dir;
        return enqueue_download(src, out_dir, cwd, "", "", 0);
    });

    ipc_ = std::make_unique<IpcServer>(runtime_dir() / "daemon.sock", [this](const Json& req) {
        last_activity_ms_.store(now_ms());
        return handle_rpc(req);
    });
    if (!ipc_->start()) {
        log_error("Failed to start IPC server");
        return 1;
    }

    if (cfg_.remote_is_active()) {
        {
            std::lock_guard<std::mutex> lk(remote_dir_mu_);
            remote_download_dir_ = cfg_.remote_download_dir().string();
        }
        remote_ = std::make_unique<RemoteApi>(cfg_, [this](const HttpRequest& req) {
            last_activity_ms_.store(now_ms());
            return handle_http(req);
        });
        remote_->start();
    }

    tracker_thread_ = std::thread([this] {
        trackers_->sync_lists(false);
    });

    auto_dl_->start();

    // Resume any tasks left in queued/downloading state from an unexpected crash
    for (const auto& t : db_->list_tasks()) {
        if (t.type != "shutdown" && (t.status == "downloading" || t.status == "queued" || t.status == "probing")) {
            launch_task(t);
        }
    }

    start_ms_ = now_ms();
    last_activity_ms_.store(start_ms_);
    log_info("flowingside daemon started pid=" + std::to_string(::getpid()));

    while (!stop_requested_.load()) {
        reap_finished_workers();
        bool pending = tick_and_check_pending();

        if (!pending &&
            !cfg_.remote_is_active() &&
            !cfg_.auto_download_is_active() &&
            auto_dl_->initial_pass_done()) {
            int64_t idle_for = now_ms() - last_activity_ms_.load();
            if (idle_for >= 1500) {
                log_info("No active/scheduled tasks remaining; auto-exiting cleanly");
                break;
            }
        }
        pollfd wfd {g_wake_pipe[0], POLLIN, 0};
        if (::poll(&wfd, 1, pending ? 200 : 400) > 0) {
            char drain[64];
            while (::read(g_wake_pipe[0], drain, sizeof(drain)) > 0) {}
        }
    }

    log_info("Daemon shutting down...");
    if (ipc_) ipc_->stop();
    if (remote_) remote_->stop();
    if (auto_dl_) auto_dl_->stop();
    trackers_->cancel_sync();

    // Stop active worker threads cleanly
    std::vector<std::shared_ptr<WorkerHandle>> to_join;
    {
        std::lock_guard<std::mutex> lk(workers_mu_);
        for (auto& [id, wh] : workers_) {
            wh->pause_flag.store(true);
            to_join.push_back(wh);
        }
    }
    for (auto& wh : to_join) {
        if (wh->thread.joinable()) wh->thread.join();
    }
    if (tracker_thread_.joinable()) tracker_thread_.join();
    if (soulseek_) soulseek_->shutdown();
    if (torrent_) torrent_->shutdown();
    db_.reset();
    release_pid_lock();
    return 0;
}

int64_t Daemon::enqueue_download(const std::string& source,
                                 const std::string& location,
                                 const std::string& caller_cwd,
                                 const std::string& output_filename,
                                 const std::string& selected_files,
                                 int64_t scheduled_at,
                                 bool start_paused) {
    TaskRecord t;
    SourceKind kind = classify_source(source);
    switch (kind) {
        case SourceKind::TorrentFile:
        case SourceKind::TorrentUrl:
        case SourceKind::Magnet:
            t.type = "torrent";
            break;
        case SourceKind::Sftp:
            t.type = "sftp";
            break;
        case SourceKind::Stream:
            t.type = "stream";
            break;
        case SourceKind::YtDlp:
            t.type = "ytdlp";
            break;
        case SourceKind::Soulseek:
            t.type = "soulseek";
            break;
        case SourceKind::DirectUrl:
            t.type = "direct";
            break;
    }
    t.source = source;
    t.name = derive_name_from_source(source);
    t.location = location.empty() ? caller_cwd : location;
    t.caller_cwd = caller_cwd;
    t.output_filename = output_filename;
    t.selected_files = selected_files;
    t.created_at = now_unix();
    t.scheduled_at = scheduled_at;
    if (start_paused) {
        t.status = "paused";
    } else {
        t.status = (scheduled_at > t.created_at) ? "scheduled" : "queued";
    }

    int64_t id = db_->create_task(t);
    t.id = id;
    if (start_paused && t.type == "torrent") {
        std::string err;
        if (!torrent_->add_task(t, err)) {
            t.status = "failed";
            t.error_msg = err;
            db_->update_task(t);
        }
    } else if (t.status == "queued") {
        launch_task(t);
    }
    return id;
}

std::string Daemon::save_remote_torrent_bytes(const std::string& raw_bytes) {
    if (raw_bytes.empty()) return "";
    std::error_code ec;
    auto dir = cache_dir() / "remote_torrents";
    std::filesystem::create_directories(dir, ec);
    auto path = dir / (sha256_hex(raw_bytes) + ".torrent");
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return "";
    out.write(raw_bytes.data(), static_cast<std::streamsize>(raw_bytes.size()));
    out.close();
    return path.string();
}

bool Daemon::cancel_single_task(int64_t task_id) {
    auto cur = db_->get_task(task_id);
    if (!cur) return false;
    if (cur->type == "torrent") {
        torrent_->remove_task(task_id, false);
    } else {
        std::shared_ptr<WorkerHandle> wh;
        {
            std::lock_guard<std::mutex> lk(workers_mu_);
            if (auto it = workers_.find(task_id); it != workers_.end()) wh = it->second;
        }
        if (wh) {
            wh->cancel_flag.store(true);
            if (wh->thread.joinable()) wh->thread.join();
            std::lock_guard<std::mutex> lk(workers_mu_);
            workers_.erase(task_id);
        }
    }
    TaskRecord upd = *cur;
    upd.status = "cancelled";
    upd.speed_bps = 0.0;
    if (upd.finished_at == 0) upd.finished_at = now_unix();
    db_->update_task(upd);
    return true;
}

int64_t Daemon::enqueue_shutdown(int64_t delay_seconds, bool on_finish) {
    TaskRecord t;
    t.type = "shutdown";
    t.source = cfg_.shutdown.command;
    t.name = on_finish ? "System shutdown (on finish)" : ("System shutdown (" + format_duration(delay_seconds) + ")");
    t.location = "-";
    t.caller_cwd = "-";
    t.created_at = now_unix();
    if (on_finish) {
        t.scheduled_at = 0;
        t.eta_seconds = 0;
    } else {
        t.scheduled_at = t.created_at + delay_seconds;
        t.eta_seconds = delay_seconds;
    }
    t.status = "scheduled";
    return db_->create_task(t);
}

void Daemon::launch_task(const TaskRecord& task_in) {
    TaskRecord task = task_in;
    task.status = "downloading";
    if (task.started_at == 0) task.started_at = now_unix();
    db_->update_task(task);

    if (task.type == "torrent") {
        std::string err;
        if (!torrent_->add_task(task, err)) {
            task.status = "failed";
            task.error_msg = err;
            db_->update_task(task);
        }
        return;
    }

    auto wh = std::make_shared<WorkerHandle>();
    {
        std::lock_guard<std::mutex> lk(workers_mu_);
        if (workers_.contains(task.id)) return;
        workers_[task.id] = wh;
    }

    wh->thread = std::thread([this, task, wh]() mutable {
        std::string effective_type = task.type;
        if (effective_type == "direct") {
            Json p = direct_->probe(task.source, false);
            std::string ct = to_lower(p.get("content_type").as_string());
            if (ct.find("mpegurl") != std::string::npos || ct.find("dash+xml") != std::string::npos) {
                effective_type = "stream";
                task.type = "stream";
                db_->update_task(task);
            } else if (should_try_ytdlp_fallback(task.source, p) && YtDlpEngine::is_available()) {
                Json yp = ytdlp_->probe(task.source, false);
                if (!yp.contains("error")) {
                    effective_type = "ytdlp";
                    task.type = "ytdlp";
                    std::string ytitle = yp.get("title").as_string();
                    if (!ytitle.empty()) task.name = ytitle;
                    db_->update_task(task);
                }
            }
        }

        std::optional<std::string> loc_opt;
        if (!task.location.empty()) loc_opt = task.location;
        std::filesystem::path out_dir = resolve_base_dir(loc_opt, task.caller_cwd);

        std::string last_status = task.status;
        std::string last_name = task.name;
        std::string last_filename = task.output_filename;
        std::string last_meta_json = task.meta_json;

        auto on_prog = [this, &last_status, &last_name, &last_filename, &last_meta_json](const DirectProgress& dp) {
            bool meta_changed =
                (dp.status != last_status) ||
                (!dp.final_filename.empty() && last_filename.empty()) ||
                (!dp.display_name.empty() && dp.display_name != last_name) ||
                (!dp.saved_paths_json.empty() && dp.saved_paths_json != last_meta_json);
            if (!meta_changed && dp.status == "downloading") {
                db_->update_task_progress(dp.task_id, dp.status, dp.total_bytes, dp.downloaded_bytes,
                                          0, dp.speed_bps, dp.eta_seconds, dp.error_msg);
                last_activity_ms_.store(now_ms());
                return;
            }
            auto cur = db_->get_task(dp.task_id);
            if (!cur) return;
            TaskRecord upd = *cur;
            upd.status = dp.status;
            if (dp.total_bytes > 0) upd.total_bytes = dp.total_bytes;
            upd.downloaded_bytes = dp.downloaded_bytes;
            upd.speed_bps = dp.speed_bps;
            upd.eta_seconds = dp.eta_seconds;
            upd.error_msg = dp.error_msg;
            if (!dp.final_filename.empty() && upd.output_filename.empty()) {
                upd.output_filename = dp.final_filename;
            }
            if (!dp.display_name.empty()) {
                upd.name = dp.display_name;
            }
            if (!dp.saved_paths_json.empty()) {
                upd.meta_json = dp.saved_paths_json;
            }
            if (upd.status == "completed" && upd.finished_at == 0) upd.finished_at = now_unix();
            db_->update_task(upd);
            last_status = upd.status;
            last_name = upd.name;
            last_filename = upd.output_filename;
            last_meta_json = upd.meta_json;
            if (upd.status == "downloading") last_activity_ms_.store(now_ms());
        };

        std::string err;
        bool ok = false;
        if (effective_type == "sftp") {
            ok = sftp_->download(task, out_dir, wh->pause_flag, wh->cancel_flag, on_prog, err);
        } else if (effective_type == "soulseek") {
            ok = soulseek_->download(task, out_dir, wh->pause_flag, wh->cancel_flag, on_prog, err);
        } else if (effective_type == "ytdlp") {
            ok = ytdlp_->download(task, out_dir, wh->pause_flag, wh->cancel_flag, on_prog, err);
        } else if (effective_type == "stream") {
            ok = stream_->download(task, out_dir, wh->pause_flag, wh->cancel_flag, on_prog, err);
            if (!ok && !wh->pause_flag.load() && !wh->cancel_flag.load() && YtDlpEngine::is_available()) {
                std::string stream_err = err;
                log_info("Stream engine failed for task #" + std::to_string(task.id) +
                         " (" + stream_err + "); trying yt-dlp fallback");
                std::error_code rm_ec;
                std::filesystem::remove_all(out_dir / (".flowingside_tmp_" + std::to_string(task.id)), rm_ec);
                task.type = "ytdlp";
                db_->update_task(task);
                std::string y_err;
                ok = ytdlp_->download(task, out_dir, wh->pause_flag, wh->cancel_flag, on_prog, y_err);
                if (!ok) {
                    err = stream_err + "; yt-dlp fallback failed: " + y_err;
                }
            }
        } else {
            ok = direct_->download(task, out_dir, wh->pause_flag, wh->cancel_flag, on_prog, err);
            if (!ok && !wh->pause_flag.load() && !wh->cancel_flag.load() && YtDlpEngine::is_available()) {
                Json yp = ytdlp_->probe(task.source, false);
                if (!yp.contains("error")) {
                    std::string direct_err = err;
                    log_info("Direct engine failed for task #" + std::to_string(task.id) +
                             " (" + direct_err + "); trying yt-dlp fallback");
                    task.type = "ytdlp";
                    std::string ytitle = yp.get("title").as_string();
                    if (!ytitle.empty()) task.name = ytitle;
                    db_->update_task(task);
                    std::string y_err;
                    ok = ytdlp_->download(task, out_dir, wh->pause_flag, wh->cancel_flag, on_prog, y_err);
                    if (!ok) {
                        err = direct_err + "; yt-dlp fallback failed: " + y_err;
                    }
                }
            }
        }

        if (!ok) {
            auto cur = db_->get_task(task.id);
            if (cur) {
                TaskRecord upd = *cur;
                if (wh->cancel_flag.load()) upd.status = "cancelled";
                else if (wh->pause_flag.load()) upd.status = "paused";
                else {
                    upd.status = "failed";
                    upd.error_msg = err;
                }
                upd.speed_bps = 0.0;
                db_->update_task(upd);
            }
        }
        wh->done.store(true, std::memory_order_release);
        last_activity_ms_.store(now_ms());
    });
}

void Daemon::reap_finished_workers() {
    std::vector<std::shared_ptr<WorkerHandle>> finished;
    {
        std::lock_guard<std::mutex> lk(workers_mu_);
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (it->second->done.load(std::memory_order_acquire)) {
                finished.push_back(it->second);
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& wh : finished) {
        if (wh->thread.joinable()) wh->thread.join();
    }
}

bool Daemon::tick_and_check_pending() {
    int64_t now = now_unix();
    auto tasks = db_->list_tasks();
    bool any_active_downloads = false;
    bool any_pending = false;
    for (const auto& t : tasks) {
        if (t.status == "queued" || t.status == "probing" ||
            t.status == "downloading" || t.status == "scheduled") {
            any_pending = true;
            if (t.type != "shutdown") any_active_downloads = true;
        }
    }

    for (auto& t : tasks) {
        if (t.status != "scheduled") continue;
        if (t.type != "shutdown") {
            if (now >= t.scheduled_at) {
                log_info("Scheduled task #" + std::to_string(t.id) + " starting now");
                launch_task(t);
            }
        } else {
            bool trigger = false;
            if (t.scheduled_at == 0) {
                trigger = !any_active_downloads;
            } else if (now >= t.scheduled_at) {
                trigger = true;
            } else {
                t.eta_seconds = std::max<int64_t>(0, t.scheduled_at - now);
                db_->update_task(t);
            }
            if (trigger) {
                t.status = "completed";
                t.finished_at = now;
                t.eta_seconds = 0;
                db_->update_task(t);
                log_info("Shutdown task #" + std::to_string(t.id) + " triggered: " + cfg_.shutdown.command);
                if (const char* dry = std::getenv("FLOWINGSIDE_DRY_RUN_SHUTDOWN"); dry && *dry == '1') {
                    log_info("Dry-run shutdown enabled; skipping command execution");
                } else {
                    std::system(cfg_.shutdown.command.c_str());
                }
                stop_requested_.store(true);
            }
        }
    }
    if (any_pending) return true;
    std::lock_guard<std::mutex> lk(workers_mu_);
    return !workers_.empty();
}

bool Daemon::pause_single_task(int64_t task_id) {
    auto cur = db_->get_task(task_id);
    if (!cur) return false;
    if (cur->type == "torrent") {
        torrent_->pause_task(task_id);
    } else {
        std::shared_ptr<WorkerHandle> wh;
        {
            std::lock_guard<std::mutex> lk(workers_mu_);
            if (auto it = workers_.find(task_id); it != workers_.end()) wh = it->second;
        }
        if (wh) {
            wh->pause_flag.store(true);
            if (wh->thread.joinable()) wh->thread.join();
            std::lock_guard<std::mutex> lk(workers_mu_);
            workers_.erase(task_id);
        }
    }
    TaskRecord upd = *cur;
    if (upd.status != "completed") {
        upd.status = "paused";
        upd.speed_bps = 0.0;
        db_->update_task(upd);
    }
    return true;
}

bool Daemon::resume_single_task(int64_t task_id) {
    auto cur = db_->get_task(task_id);
    if (!cur) return false;
    if (cur->type == "shutdown") {
        TaskRecord upd = *cur;
        upd.status = "scheduled";
        db_->update_task(upd);
        return true;
    }
    if (cur->type == "torrent") {
        if (!torrent_->resume_task(task_id)) {
            launch_task(*cur);
        } else {
            TaskRecord upd = *cur;
            upd.status = "downloading";
            db_->update_task(upd);
        }
        return true;
    }
    launch_task(*cur);
    return true;
}

bool Daemon::remove_single_task(int64_t task_id, bool delete_files) {
    auto cur = db_->get_task(task_id);
    if (!cur) return false;
    if (cur->type == "torrent") {
        torrent_->remove_task(task_id, delete_files);
    } else {
        std::shared_ptr<WorkerHandle> wh;
        {
            std::lock_guard<std::mutex> lk(workers_mu_);
            if (auto it = workers_.find(task_id); it != workers_.end()) wh = it->second;
        }
        if (wh) {
            wh->cancel_flag.store(true);
            if (wh->thread.joinable()) wh->thread.join();
            std::lock_guard<std::mutex> lk(workers_mu_);
            workers_.erase(task_id);
        }
        if (delete_files && !cur->location.empty() && cur->location != "-") {
            std::optional<std::string> loc_opt = cur->location;
            auto base_dir = resolve_base_dir(loc_opt, cur->caller_cwd);
            std::error_code ec;
            if (cur->type == "ytdlp" || cur->type == "soulseek") {
                if (cur->type == "ytdlp") {
                    std::filesystem::remove_all(base_dir / (".flowingside_ytdlp_" + std::to_string(task_id)), ec);
                } else {
                    std::filesystem::remove_all(base_dir / (".flowingside_slsk_" + std::to_string(task_id)), ec);
                    std::filesystem::remove(base_dir / (".flowingside_slsk_" + std::to_string(task_id) + ".part"), ec);
                }
                bool deleted_any = false;
                try {
                    Json meta = Json::parse(cur->meta_json);
                    for (const auto& fp : meta.get("saved_files").as_array()) {
                        std::string ps = fp.as_string();
                        if (!ps.empty()) {
                            std::filesystem::remove(ps, ec);
                            deleted_any = true;
                        }
                    }
                    std::string pdir = meta.get("playlist_dir").as_string();
                    if (pdir.empty()) pdir = meta.get("output_dir").as_string();
                    if (!pdir.empty()) {
                        std::filesystem::path pd = std::filesystem::weakly_canonical(pdir, ec);
                        std::filesystem::path bd = std::filesystem::weakly_canonical(base_dir, ec);
                        if (!pd.empty() && pd != bd) {
                            std::filesystem::remove_all(pd, ec);
                            deleted_any = true;
                        }
                    }
                } catch (...) {
                }
                if (!deleted_any && !cur->output_filename.empty()) {
                    std::filesystem::remove(base_dir / sanitize_name(cur->output_filename), ec);
                }
            } else {
                std::string fname;
                if (!cur->output_filename.empty()) {
                    fname = sanitize_name(cur->output_filename);
                } else if (cur->type == "stream") {
                    std::string bn = sanitize_name(cur->name.empty() ? "stream.mp4" : cur->name);
                    if (!ends_with_icase(bn, ".mp4") && !ends_with_icase(bn, ".mkv")) {
                        if (ends_with_icase(bn, ".m3u8")) bn.resize(bn.size() - 5);
                        else if (ends_with_icase(bn, ".mpd")) bn.resize(bn.size() - 4);
                        bn += ".mp4";
                    }
                    fname = bn;
                } else if (!cur->name.empty()) {
                    fname = sanitize_name(cur->name);
                }
                if (!fname.empty()) {
                    std::filesystem::remove(base_dir / fname, ec);
                }
                if (cur->type == "stream") {
                    std::filesystem::remove_all(base_dir / (".flowingside_tmp_" + std::to_string(task_id)), ec);
                }
            }
        }
    }
    return db_->delete_task(task_id);
}

void Daemon::pause_all_and_stop() {
    auto tasks = db_->list_tasks();
    for (const auto& t : tasks) {
        if (t.status == "downloading" || t.status == "queued" || t.status == "probing") {
            pause_single_task(t.id);
        }
    }
    stop_requested_.store(true);
    wake_main_loop();
}

Json probe_source_unified(const std::string& source,
                          DirectEngine& direct,
                          SftpEngine& sftp,
                          StreamEngine& stream,
                          TorrentEngine& torrent,
                          YtDlpEngine& ytdlp,
                          SoulseekEngine* soulseek) {
    SourceKind k = classify_source(source);
    if (k == SourceKind::Soulseek) {
        if (soulseek) return soulseek->probe(source);
        Json err = Json::object();
        err["error"] = "Soulseek unavailable";
        return err;
    }
    if (k == SourceKind::YtDlp) return ytdlp.probe(source);
    if (k == SourceKind::TorrentFile || k == SourceKind::TorrentUrl || k == SourceKind::Magnet) {
        return torrent.probe_torrent(source);
    }
    if (k == SourceKind::Sftp) return sftp.probe(source);
    if (k == SourceKind::Stream) {
        Json sj = stream.probe(source);
        if (sj.contains("error") && YtDlpEngine::is_available()) {
            Json yj = ytdlp.probe(source);
            if (!yj.contains("error")) return yj;
        }
        return sj;
    }
    Json j = direct.probe(source);
    std::string ct = to_lower(j.get("content_type").as_string());
    if (ct.find("mpegurl") != std::string::npos || ct.find("dash+xml") != std::string::npos) {
        Json sj = stream.probe(source);
        if (sj.contains("error") && YtDlpEngine::is_available()) {
            Json yj = ytdlp.probe(source);
            if (!yj.contains("error")) return yj;
        }
        return sj;
    }
    if (should_try_ytdlp_fallback(source, j) && YtDlpEngine::is_available()) {
        Json yj = ytdlp.probe(source);
        if (!yj.contains("error")) return yj;
    }
    return j;
}

Json Daemon::probe_any(const std::string& source) {
    return probe_source_unified(source, *direct_, *sftp_, *stream_, *torrent_, *ytdlp_, soulseek_.get());
}

Json Daemon::build_tasks_response() {
    int64_t now_ts = now_unix();
    auto tasks = db_->list_tasks();
    sort_tasks_by_eta(tasks, now_ts);
    Json arr = Json::array();
    for (const auto& t : tasks) arr.push_back(task_to_json(t, now_ts));
    Json resp = Json::object();
    resp["ok"] = true;
    resp["tasks"] = std::move(arr);
    return resp;
}

Json Daemon::build_status_response() {
    int64_t now_ts = now_unix();
    auto tasks = db_->list_tasks();
    int active = 0, paused = 0, scheduled = 0, completed = 0, failed = 0;
    double total_down_bps = 0.0;
    for (const auto& t : tasks) {
        if (t.status == "downloading" || t.status == "probing" || t.status == "queued") {
            ++active;
            total_down_bps += t.speed_bps;
        } else if (t.status == "paused") ++paused;
        else if (t.status == "scheduled") ++scheduled;
        else if (t.status == "completed") ++completed;
        else if (t.status == "failed") ++failed;
    }

    Json resp = Json::object();
    resp["ok"] = true;
    resp["daemon_running"] = true;
    resp["pid"] = static_cast<int64_t>(::getpid());
    resp["uptime_seconds"] = (now_ms() - start_ms_) / 1000;
    resp["total_down_bps"] = total_down_bps;
    resp["counts"] = Json(JsonObject{
        {"active", Json(active)},
        {"paused", Json(paused)},
        {"scheduled", Json(scheduled)},
        {"completed", Json(completed)},
        {"failed", Json(failed)},
    });
    resp["torrent_engine"] = torrent_->get_status_info();
    resp["cache"] = db_->get_cache_stats();
    resp["remote_api"] = Json(JsonObject{
        {"enabled", Json(remote_ && remote_->is_running())},
        {"bind", Json(cfg_.remote.bind)},
        {"port", Json(remote_ ? remote_->port() : cfg_.remote.port)},
        {"endpoints", Json(JsonArray{Json("/api/v1"), Json("/transmission/rpc"), Json("/jsonrpc")})},
    });
    resp["auto_download"] = Json(JsonObject{
        {"enabled", Json(cfg_.auto_download_is_active())},
        {"watch_dirs", Json(static_cast<int64_t>(cfg_.auto_download.watch_dirs.size()))},
        {"rss_feeds", Json(static_cast<int64_t>(cfg_.auto_download.rss_feeds.size()))},
    });
    std::string ybin = YtDlpEngine::find_binary();
    resp["ytdlp"] = Json(JsonObject{
        {"available", Json(!ybin.empty())},
        {"binary", Json(ybin)},
    });
    resp["soulseek"] = soulseek_ ? soulseek_->status_info() : Json::object();
    resp["tracker_last_sync"] = trackers_->last_sync_unix();
    resp["timestamp"] = now_ts;
    return resp;
}

Json Daemon::handle_rpc(const Json& req) {
    std::string cmd = req.get("cmd").as_string();
    Json resp = Json::object();
    resp["ok"] = true;

    if (cmd == "ping" || cmd == "start") {
        return resp;
    }
    if (cmd == "status") {
        return build_status_response();
    }
    if (cmd == "tasks") {
        return build_tasks_response();
    }
    if (cmd == "info") {
        Json out = Json::array();
        for (const auto& s : req.get("sources").as_array()) {
            out.push_back(probe_any(s.as_string()));
        }
        resp["items"] = std::move(out);
        return resp;
    }
    if (cmd == "add") {
        std::string loc = req.get("location").as_string();
        std::string cwd = req.get("cwd").as_string_or(state_dir().string());
        std::string fn = req.get("filename").as_string();
        std::string files = req.get("files").as_string();
        int64_t sched_sec = req.get("schedule_seconds").as_int(-1);
        int64_t sched_at = (sched_sec > 0) ? (now_unix() + sched_sec) : 0;

        Json created = Json::array();
        const auto& sources = req.get("sources").as_array();
        for (const auto& s : sources) {
            std::string single_fn = (sources.size() == 1) ? fn : "";
            int64_t id = enqueue_download(s.as_string(), loc, cwd, single_fn, files, sched_at);
            created.push_back(id);
        }
        if (req.contains("shutdown_seconds") && !req.get("shutdown_seconds").is_null()) {
            int64_t sd = req.get("shutdown_seconds").as_int(0);
            int64_t sid = enqueue_shutdown(sd, sd == 0);
            created.push_back(sid);
        }
        resp["created_ids"] = std::move(created);
        return resp;
    }
    if (cmd == "remove") {
        bool del_files = req.get("delete_files").as_bool(false);
        Json removed = Json::array();
        for (const auto& idv : req.get("ids").as_array()) {
            int64_t id = idv.as_int(0);
            if (remove_single_task(id, del_files)) removed.push_back(id);
        }
        resp["removed_ids"] = std::move(removed);
        return resp;
    }
    if (cmd == "pause") {
        std::string target = req.get("target").as_string();
        Json affected = Json::array();
        if (target == "all") {
            for (const auto& t : db_->list_tasks()) {
                if (t.status == "downloading" || t.status == "queued" || t.status == "probing") {
                    if (pause_single_task(t.id)) affected.push_back(t.id);
                }
            }
        } else {
            for (const auto& idv : req.get("ids").as_array()) {
                int64_t id = idv.as_int(0);
                if (pause_single_task(id)) affected.push_back(id);
            }
        }
        resp["paused_ids"] = std::move(affected);
        return resp;
    }
    if (cmd == "resume") {
        std::string target = req.get("target").as_string();
        Json affected = Json::array();
        if (target == "all") {
            for (const auto& t : db_->list_tasks()) {
                if (t.status == "paused" || t.status == "failed") {
                    if (resume_single_task(t.id)) affected.push_back(t.id);
                }
            }
        } else {
            for (const auto& idv : req.get("ids").as_array()) {
                int64_t id = idv.as_int(0);
                if (resume_single_task(id)) affected.push_back(id);
            }
        }
        resp["resumed_ids"] = std::move(affected);
        return resp;
    }
    if (cmd == "edit") {
        int64_t id = req.get("id").as_int(0);
        auto cur = db_->get_task(id);
        if (!cur) {
            resp["ok"] = false;
            resp["error"] = "Task not found";
            return resp;
        }
        TaskRecord upd = *cur;
        if (req.contains("location")) upd.location = req.get("location").as_string();
        if (req.contains("filename")) upd.output_filename = req.get("filename").as_string();
        if (req.contains("source")) upd.source = req.get("source").as_string();
        if (req.contains("files")) {
            upd.selected_files = req.get("files").as_string();
            if (upd.type == "torrent") torrent_->update_file_selection(id, upd.selected_files);
        }
        if (req.contains("schedule_seconds")) {
            int64_t sec = req.get("schedule_seconds").as_int(0);
            upd.scheduled_at = (sec > 0) ? (now_unix() + sec) : 0;
            if (sec > 0 && upd.status != "completed") upd.status = "scheduled";
        }
        if (req.contains("shutdown_seconds") && upd.type == "shutdown") {
            int64_t sec = req.get("shutdown_seconds").as_int(0);
            upd.scheduled_at = (sec > 0) ? (now_unix() + sec) : 0;
            upd.eta_seconds = sec;
            upd.name = (sec == 0) ? "System shutdown (on finish)" : ("System shutdown (" + format_duration(sec) + ")");
        }
        if (req.contains("add_tracker") && upd.type == "torrent") {
            torrent_->add_tracker_to_task(id, req.get("add_tracker").as_string());
        }
        db_->update_task(upd);
        resp["task"] = task_to_json(upd, now_unix());
        return resp;
    }
    if (cmd == "stop") {
        pause_all_and_stop();
        return resp;
    }

    resp["ok"] = false;
    resp["error"] = "Unknown command: " + cmd;
    return resp;
}

RemoteCompatDeps Daemon::make_remote_compat_deps() {
    RemoteCompatDeps d;
    d.get_download_dir = [this]() {
        std::lock_guard<std::mutex> lk(remote_dir_mu_);
        return remote_download_dir_.empty() ? cfg_.remote_download_dir().string() : remote_download_dir_;
    };
    d.set_download_dir = [this](const std::string& dir) {
        std::lock_guard<std::mutex> lk(remote_dir_mu_);
        remote_download_dir_ = dir;
    };
    d.get_session_id = [this]() {
        return remote_ ? remote_->session_id() : std::string();
    };
    d.get_listen_port = [this]() {
        return torrent_ ? static_cast<int>(torrent_->get_status_info().get("listen_port").as_int(0)) : 0;
    };
    d.get_dht_enabled = [this]() {
        return torrent_ ? torrent_->get_status_info().get("dht_enabled").as_bool(true) : true;
    };
    d.check_secret_token = [this](const std::string& tok) {
        return remote_ && remote_->check_secret_token(tok);
    };
    d.list_tasks = [this]() { return db_->list_tasks(); };
    d.get_task = [this](int64_t id) { return db_->get_task(id); };
    d.get_torrent_summary = [this](int64_t id) -> std::optional<TorrentSummaryInfo> {
        if (!torrent_) return std::nullopt;
        auto s = torrent_->get_task_summary(id);
        if (!s) return std::nullopt;
        return TorrentSummaryInfo{std::move(s->info_hash), s->upload_speed_bps, s->peers, s->seeds};
    };
    d.get_torrent_details = [this](int64_t id, const std::string& src) {
        return torrent_ ? torrent_->get_task_details(id, src) : Json::object();
    };
    d.get_torrent_details_flags = [this](int64_t id, const std::string& src, uint32_t flags) {
        return torrent_ ? torrent_->get_task_details(id, src, flags) : Json::object();
    };
    d.save_torrent_bytes = [this](const std::string& raw) {
        return save_remote_torrent_bytes(raw);
    };
    d.enqueue_download = [this](const std::string& src, const std::string& loc,
                                const std::string& out_fn, const std::string& sel, bool paused) {
        std::string base_loc = loc;
        if (base_loc.empty()) {
            std::lock_guard<std::mutex> lk(remote_dir_mu_);
            base_loc = remote_download_dir_.empty() ? cfg_.remote_download_dir().string() : remote_download_dir_;
        }
        return enqueue_download(src, base_loc, base_loc, out_fn, sel, 0, paused);
    };
    d.pause_task = [this](int64_t id) { return pause_single_task(id); };
    d.resume_task = [this](int64_t id) { return resume_single_task(id); };
    d.cancel_task = [this](int64_t id) { return cancel_single_task(id); };
    d.remove_task = [this](int64_t id, bool del_files) { return remove_single_task(id, del_files); };
    d.delete_task_record = [this](int64_t id) { return db_->delete_task(id); };
    d.set_torrent_files_wanted = [this](int64_t id, const std::vector<int>& wanted,
                                        const std::vector<int>& unwanted) {
        std::string spec;
        if (!torrent_->set_file_wanted(id, wanted, unwanted, &spec)) return false;
        if (auto cur = db_->get_task(id)) {
            TaskRecord upd = *cur;
            upd.selected_files = spec;
            db_->update_task(upd);
        }
        return true;
    };
    d.set_task_selected_files = [this](int64_t id, const std::string& spec) {
        auto cur = db_->get_task(id);
        if (!cur) return false;
        TaskRecord upd = *cur;
        upd.selected_files = spec;
        if (upd.type == "torrent") torrent_->update_file_selection(id, spec);
        return db_->update_task(upd);
    };
    d.set_task_location = [this](int64_t id, const std::string& loc) {
        auto cur = db_->get_task(id);
        if (!cur) return false;
        TaskRecord upd = *cur;
        upd.location = loc;
        return db_->update_task(upd);
    };
    d.add_tracker = [this](int64_t id, const std::string& url) {
        return torrent_ && torrent_->add_tracker_to_task(id, url);
    };
    d.reannounce_task = [this](int64_t id) {
        return torrent_ && torrent_->reannounce_task(id);
    };
    d.verify_task = [this](int64_t id) {
        return torrent_ && torrent_->verify_task(id);
    };
    d.request_stop = [this]() { pause_all_and_stop(); };
    return d;
}

HttpResponse Daemon::handle_http(const HttpRequest& req) {
    const std::string& method = req.method;
    const std::string& path = req.path;

    if (path == "/transmission/rpc" || path == "/transmission/rpc/") {
        return handle_transmission_rpc(req, make_remote_compat_deps());
    }
    if (path == "/jsonrpc" || path == "/jsonrpc/" || path == "/rpc") {
        return handle_aria2_jsonrpc(req, make_remote_compat_deps());
    }

    Json body = Json::object();
    if (!trim(req.raw_body).empty()) {
        try {
            body = Json::parse(req.raw_body);
        } catch (const std::exception& e) {
            Json err = Json::object();
            err["error"] = std::string("Invalid JSON: ") + e.what();
            return HttpResponse::json(err, 400);
        }
    }

    auto to_http = [](Json r) -> HttpResponse {
        int code = 200;
        if (r.contains("_http_status")) {
            code = static_cast<int>(r.get("_http_status").as_int(200));
            r.as_object_mut().erase("_http_status");
        }
        return HttpResponse::json(r, code);
    };

    if (method == "GET" && path == "/api/v1/status") return to_http(build_status_response());
    if (method == "GET" && path == "/api/v1/tasks") return to_http(build_tasks_response());
    if (method == "POST" && path == "/api/v1/tasks") {
        Json rpc = body;
        rpc["cmd"] = "add";
        Json r = handle_rpc(rpc);
        r["_http_status"] = 201;
        return to_http(std::move(r));
    }
    if (method == "POST" && path == "/api/v1/info") {
        Json rpc = body;
        rpc["cmd"] = "info";
        return to_http(handle_rpc(rpc));
    }
    if (method == "POST" && path == "/api/v1/stop") {
        Json rpc = Json::object();
        rpc["cmd"] = "stop";
        return to_http(handle_rpc(rpc));
    }

    // /api/v1/tasks/:id[/action]
    const std::string prefix = "/api/v1/tasks/";
    if (path.starts_with(prefix)) {
        std::string rest = path.substr(prefix.size());
        size_t slash = rest.find('/');
        std::string id_s = (slash == std::string::npos) ? rest : rest.substr(0, slash);
        std::string action = (slash == std::string::npos) ? "" : rest.substr(slash + 1);
        int64_t id = 0;
        try { id = std::stoll(id_s); } catch (...) {
            Json e = Json::object();
            e["error"] = "Invalid task id";
            return HttpResponse::json(e, 400);
        }
        if (method == "GET" && action.empty()) {
            auto t = db_->get_task(id);
            if (!t) {
                Json e = Json::object();
                e["error"] = "Not found";
                return HttpResponse::json(e, 404);
            }
            return HttpResponse::json(task_to_json(*t, now_unix()), 200);
        }
        if (method == "DELETE" && action.empty()) {
            Json rpc = Json::object();
            rpc["cmd"] = "remove";
            Json ids = Json::array();
            ids.push_back(id);
            rpc["ids"] = std::move(ids);
            return to_http(handle_rpc(rpc));
        }
        if (method == "PATCH" && action.empty()) {
            Json rpc = body;
            rpc["cmd"] = "edit";
            rpc["id"] = id;
            return to_http(handle_rpc(rpc));
        }
        if (method == "POST" && (action == "pause" || action == "resume")) {
            Json rpc = Json::object();
            rpc["cmd"] = action;
            Json ids = Json::array();
            ids.push_back(id);
            rpc["ids"] = std::move(ids);
            return to_http(handle_rpc(rpc));
        }
    }

    Json e = Json::object();
    e["error"] = "Endpoint not found";
    return HttpResponse::json(e, 404);
}

}  // namespace fs_app
