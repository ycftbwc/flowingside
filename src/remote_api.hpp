#pragma once

#include "config.hpp"
#include "json.hpp"

#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace fs_app {

class RemoteApi {
public:
    using DispatchFn = std::function<Json(const std::string& method, const std::string& path, const Json& body)>;

    RemoteApi(const Config& cfg, DispatchFn dispatch);
    ~RemoteApi();

    bool start();
    void stop();
    bool is_running() const { return running_.load(); }
    int port() const { return bound_port_; }

private:
    const Config& cfg_;
    DispatchFn dispatch_;
    int listen_fd_ = -1;
    int epoll_fd_ = -1;
    int wake_fd_ = -1;
    int bound_port_ = 0;
    std::atomic<bool> running_{false};
    std::thread server_thread_;

    bool check_auth(const std::string& auth_header) const;
    void serve_loop();
};

}  // namespace fs_app
