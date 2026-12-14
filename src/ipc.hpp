#pragma once

#include "json.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>

namespace fs_app {

class IpcServer {
public:
    using Handler = std::function<Json(const Json&)>;

    IpcServer(std::filesystem::path sock_path, Handler handler);
    ~IpcServer();

    bool start();
    void stop();

private:
    std::filesystem::path sock_path_;
    Handler handler_;
    int listen_fd_ = -1;
    std::atomic<bool> running_{false};
    std::thread accept_thread_;

    void accept_loop();
};

class IpcClient {
public:
    static bool is_daemon_reachable(const std::filesystem::path& sock_path);
    static bool request(const std::filesystem::path& sock_path, const Json& req, Json& resp, std::string& err);
};

}  // namespace fs_app
