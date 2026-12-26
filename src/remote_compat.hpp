#pragma once

#include "cache_db.hpp"
#include "json.hpp"
#include "remote_api.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fs_app {

// Pure helpers (unit-tested directly)
std::string task_id_to_gid(int64_t id);
std::optional<int64_t> gid_to_task_id(std::string_view gid);
std::string aria2_select_file_to_spec(std::string_view select_file);
int task_status_to_transmission(std::string_view status);
std::string task_status_to_aria2(std::string_view status);

struct TorrentSummaryInfo {
    std::string info_hash;
    double upload_speed_bps = 0.0;
    int peers = 0;
    int seeds = 0;
};

struct RemoteCompatDeps {
    std::function<std::string()> get_download_dir;
    std::function<void(const std::string&)> set_download_dir;
    std::function<std::string()> get_session_id;
    std::function<int()> get_listen_port;
    std::function<bool()> get_dht_enabled;
    std::function<bool(const std::string& tok)> check_secret_token;

    std::function<std::vector<TaskRecord>()> list_tasks;
    std::function<std::optional<TaskRecord>(int64_t id)> get_task;
    std::function<std::optional<TorrentSummaryInfo>(int64_t task_id)> get_torrent_summary;
    std::function<Json(int64_t task_id, const std::string& source)> get_torrent_details;
    std::function<Json(int64_t task_id, const std::string& source, uint32_t flags)> get_torrent_details_flags;
    std::function<std::string(const std::string& raw_bytes)> save_torrent_bytes;
    std::function<int64_t(const std::string& source,
                          const std::string& location,
                          const std::string& output_filename,
                          const std::string& selected_files,
                          bool start_paused)> enqueue_download;

    std::function<bool(int64_t id)> pause_task;
    std::function<bool(int64_t id)> resume_task;
    std::function<bool(int64_t id)> cancel_task;
    std::function<bool(int64_t id, bool delete_files)> remove_task;
    std::function<bool(int64_t id)> delete_task_record;
    std::function<bool(int64_t id,
                       const std::vector<int>& wanted,
                       const std::vector<int>& unwanted)> set_torrent_files_wanted;
    std::function<bool(int64_t id, const std::string& spec)> set_task_selected_files;
    std::function<bool(int64_t id, const std::string& location)> set_task_location;
    std::function<bool(int64_t id, const std::string& tracker_url)> add_tracker;
    std::function<bool(int64_t id)> reannounce_task;
    std::function<bool(int64_t id)> verify_task;
    std::function<void()> request_stop;
};

HttpResponse handle_transmission_rpc(const HttpRequest& req, const RemoteCompatDeps& deps);
HttpResponse handle_aria2_jsonrpc(const HttpRequest& req, const RemoteCompatDeps& deps);

}  // namespace fs_app
