#pragma once

#include "config.hpp"
#include "json.hpp"

#include <atomic>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace fs_app {

struct FlatHeaderMap {
    using Entry = std::pair<std::string, std::string>;
    using iterator = std::vector<Entry>::iterator;
    using const_iterator = std::vector<Entry>::const_iterator;

    iterator begin() { return entries_.begin(); }
    iterator end() { return entries_.begin() + static_cast<std::ptrdiff_t>(count_); }
    const_iterator begin() const { return entries_.begin(); }
    const_iterator end() const { return entries_.begin() + static_cast<std::ptrdiff_t>(count_); }

    bool empty() const { return count_ == 0; }
    size_t size() const { return count_; }
    void reserve(size_t n) { entries_.reserve(n); }
    void clear() { count_ = 0; }

    iterator find(std::string_view key) {
        const size_t klen = key.size();
        const char* kdata = key.data();
        for (size_t i = 0; i < count_; ++i) {
            auto& e = entries_[i];
            if (e.first.size() == klen &&
                (klen == 0 || (e.first[0] == kdata[0] && std::memcmp(e.first.data(), kdata, klen) == 0))) {
                return entries_.begin() + static_cast<std::ptrdiff_t>(i);
            }
        }
        return end();
    }

    const_iterator find(std::string_view key) const {
        const size_t klen = key.size();
        const char* kdata = key.data();
        for (size_t i = 0; i < count_; ++i) {
            const auto& e = entries_[i];
            if (e.first.size() == klen &&
                (klen == 0 || (e.first[0] == kdata[0] && std::memcmp(e.first.data(), kdata, klen) == 0))) {
                return entries_.begin() + static_cast<std::ptrdiff_t>(i);
            }
        }
        return end();
    }

    bool contains(std::string_view key) const { return find(key) != end(); }

    std::string& operator[](std::string_view key) {
        auto it = find(key);
        if (it != end()) return it->second;
        if (count_ < entries_.size()) {
            auto& slot = entries_[count_++];
            slot.first.assign(key.data(), key.size());
            slot.second.clear();
            return slot.second;
        }
        entries_.emplace_back(std::string(key), std::string{});
        count_ = entries_.size();
        return entries_.back().second;
    }

    void set(std::string_view key, std::string_view val) {
        auto it = find(key);
        if (it != end()) {
            it->second.assign(val.data(), val.size());
            return;
        }
        if (count_ < entries_.size()) {
            auto& slot = entries_[count_++];
            slot.first.assign(key.data(), key.size());
            slot.second.assign(val.data(), val.size());
            return;
        }
        entries_.emplace_back(std::string(key), std::string(val));
        count_ = entries_.size();
    }

private:
    std::vector<Entry> entries_;
    size_t count_ = 0;
};

struct HttpRequest {
    std::string method;
    std::string path;   // path without query string
    std::string query;  // raw query string after '?'
    FlatHeaderMap headers;  // lowercased header names
    std::string raw_body;
    bool http_authed = false;
};

struct HttpResponse {
    int status_code = 200;
    std::string content_type;  // empty defaults to "application/json" (avoids >15B SSO alloc)
    FlatHeaderMap extra_headers;
    std::string body;

    static HttpResponse json(const Json& j, int code = 200) {
        HttpResponse r;
        r.status_code = code;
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
