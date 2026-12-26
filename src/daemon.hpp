#pragma once

#include "auto_downloader.hpp"
#include "cache_db.hpp"
#include "config.hpp"
#include "direct_engine.hpp"
#include "ipc.hpp"
#include "json.hpp"
#include "remote_api.hpp"
#include "remote_compat.hpp"
#include "sftp_engine.hpp"
#include "soulseek_engine.hpp"
#include "stream_engine.hpp"
#include "torrent_engine.hpp"
#include "tracker_manager.hpp"
#include "ytdlp_engine.hpp"

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace fs_app {

class Daemon {
public:
    Daemon();
    ~Daemon();

    int run();

private:
    struct WorkerHandle {
        std::atomic<bool> pause_flag{false};
        std::atomic<bool> cancel_flag{false};
        std::atomic<bool> done{false};
        std::thread thread;
    };

    Config cfg_;
    std::unique_ptr<CacheDB> db_;
    std::unique_ptr<TrackerManager> trackers_;
    std::unique_ptr<DirectEngine> direct_;
    std::unique_ptr<SftpEngine> sftp_;
    std::unique_ptr<StreamEngine> stream_;
    std::unique_ptr<TorrentEngine> torrent_;
    std::unique_ptr<YtDlpEngine> ytdlp_;
    std::unique_ptr<SoulseekEngine> soulseek_;
    std::unique_ptr<AutoDownloader> auto_dl_;
    std::unique_ptr<RemoteApi> remote_;
    std::unique_ptr<IpcServer> ipc_;

    int pid_fd_ = -1;
    std::atomic<bool> stop_requested_{false};
    std::atomic<int64_t> last_activity_ms_{0};
    int64_t start_ms_ = 0;

    std::mutex workers_mu_;
    std::unordered_map<int64_t, std::shared_ptr<WorkerHandle>> workers_;
    std::mutex remote_dir_mu_;
    std::string remote_download_dir_;
    std::thread tracker_thread_;

    bool acquire_pid_lock();
    void release_pid_lock();

    Json handle_rpc(const Json& req);
    HttpResponse handle_http(const HttpRequest& req);
    RemoteCompatDeps make_remote_compat_deps();
    std::string save_remote_torrent_bytes(const std::string& raw_bytes);

    int64_t enqueue_download(const std::string& source,
                             const std::string& location,
                             const std::string& caller_cwd,
                             const std::string& output_filename,
                             const std::string& selected_files,
                             int64_t scheduled_at,
                             bool start_paused = false);
    int64_t enqueue_shutdown(int64_t delay_seconds, bool on_finish);

    void launch_task(const TaskRecord& task);
    bool pause_single_task(int64_t task_id);
    bool resume_single_task(int64_t task_id);
    bool cancel_single_task(int64_t task_id);
    bool remove_single_task(int64_t task_id, bool delete_files);
    void pause_all_and_stop();
    void reap_finished_workers();
    bool tick_and_check_pending();
    Json build_tasks_response();
    Json build_status_response();
    Json probe_any(const std::string& source);
};

// Shared source probe dispatcher used by both Daemon::probe_any and offline CLI `info`
Json probe_source_unified(const std::string& source,
                          DirectEngine& direct,
                          SftpEngine& sftp,
                          StreamEngine& stream,
                          TorrentEngine& torrent,
                          YtDlpEngine& ytdlp,
                          SoulseekEngine* soulseek);

}  // namespace fs_app
