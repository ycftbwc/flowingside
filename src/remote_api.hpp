#pragma once

#include "config.hpp"
#include "json.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <thread>

namespace fs_app {

struct HttpRequest {
    std::string method;
    std::string path;   // path without query string
    std::string query;  // raw query string after '?'
    std::map<std::string, std::string> headers;  // lowercased header names
    std::string raw_body;
    bool http_authed = false;
};

struct HttpResponse {
    int status_code = 200;
    std::string content_type = "application/json";
    std::map<std::string, std::string> extra_headers;
    std::string body;

    static HttpResponse json(const Json& j, int code = 200) {
        HttpResponse r;
        r.status_code = code;
        r.content_type = "application/json";
        r.body = j.dump();
        return r;
    }
};

// Pure helper (unit-tested directly)
bool decode_http_chunked(std::string_view raw, std::string& decoded, bool& incomplete,
                         size_t* bytes_consumed = nullptr);

class RemoteApi {
public:
    using DispatchFn = std::function<HttpResponse(const HttpRequest& req)>;

    RemoteApi(const Config& cfg, DispatchFn dispatch);
    ~RemoteApi();

    bool start();
    void stop();
    bool is_running() const { return running_.load(); }
    int port() const { return bound_port_; }
    const std::string& session_id() const { return session_id_; }
    bool check_secret_token(const std::string& tok) const;

private:
    const Config& cfg_;
    DispatchFn dispatch_;
    int listen_fd_ = -1;
    int wake_pipe_[2] = {-1, -1};
    int bound_port_ = 0;
    std::string session_id_;
    std::atomic<bool> running_{false};
    std::thread server_thread_;

    bool check_auth(const std::string& auth_header) const;
    void serve_loop();
};

}  // namespace fs_app
