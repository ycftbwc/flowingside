#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fs_app {

struct WatchDirRule {
    std::string input;
    std::string output;
};

struct RssFeedRule {
    std::string url;
    std::string output;
    std::string filter;
};

struct Config {
    struct {
#if defined(__linux__)
        std::string command = "systemctl poweroff";
#else
        std::string command = "shutdown -p now";
#endif
    } shutdown;

    struct {
        bool enabled = false;
        std::string bind = "127.0.0.1";
        int port = 9191;
        std::string username;
        std::string password;
        std::string token;
        std::string download_dir;
    } remote;

    struct {
        bool enabled = false;
        int poll_interval_seconds = 300;
        std::vector<WatchDirRule> watch_dirs;
        std::vector<RssFeedRule> rss_feeds;
    } auto_download;

    struct {
        std::string username;
        std::string password;
        std::string server = "server.slsknet.org:2242";
        int listen_port = 0;
    } soulseek;

    bool remote_is_active() const;
    bool auto_download_is_active() const;
    bool soulseek_is_configured() const;
    std::filesystem::path remote_download_dir() const;

    static Config load_default_or_file(const std::filesystem::path& path);
    static Config load();
    static std::string sample_toml();
};

}  // namespace fs_app
