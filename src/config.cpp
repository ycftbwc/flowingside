#include "config.hpp"
#include "common.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>

namespace fs_app {

namespace {
std::string strip_toml_comment(std::string_view line) {
    bool in_dq = false;
    bool in_sq = false;
    std::string out;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '"' && !in_sq && (i == 0 || line[i - 1] != '\\')) in_dq = !in_dq;
        else if (c == '\'' && !in_dq) in_sq = !in_sq;
        else if (c == '#' && !in_dq && !in_sq) break;
        out.push_back(c);
    }
    return trim(out);
}

std::string unquote_toml(std::string_view v) {
    std::string s = trim(v);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\''))) {
        std::string inner = s.substr(1, s.size() - 2);
        if (s.front() == '"') {
            std::string out;
            for (size_t i = 0; i < inner.size(); ++i) {
                if (inner[i] == '\\' && i + 1 < inner.size()) {
                    char n = inner[++i];
                    if (n == 'n') out.push_back('\n');
                    else if (n == 't') out.push_back('\t');
                    else out.push_back(n);
                } else {
                    out.push_back(inner[i]);
                }
            }
            return out;
        }
        return inner;
    }
    return s;
}

bool parse_toml_bool(std::string_view v, bool def) {
    std::string s = to_lower(trim(v));
    if (s == "true" || s == "1" || s == "yes") return true;
    if (s == "false" || s == "0" || s == "no") return false;
    return def;
}

int parse_toml_int(std::string_view v, int def) {
    try {
        return std::stoi(trim(v));
    } catch (...) {
        return def;
    }
}
}  // namespace

bool Config::remote_is_active() const {
    return remote.enabled &&
           (!remote.token.empty() || (!remote.username.empty() && !remote.password.empty()));
}

bool Config::auto_download_is_active() const {
    return auto_download.enabled &&
           (!auto_download.watch_dirs.empty() || !auto_download.rss_feeds.empty());
}

bool Config::soulseek_is_configured() const {
    return !soulseek.username.empty() && !soulseek.password.empty();
}

std::filesystem::path Config::remote_download_dir() const {
    if (!remote.download_dir.empty()) {
        return std::filesystem::path(remote.download_dir);
    }
    if (const char* h = std::getenv("HOME"); h && *h) {
        std::filesystem::path home(h);
        std::filesystem::path dl = home / "Downloads";
        std::error_code ec;
        if (std::filesystem::exists(dl, ec) && std::filesystem::is_directory(dl, ec)) {
            return dl;
        }
        return home;
    }
    return state_dir();
}

Config Config::load_default_or_file(const std::filesystem::path& path) {
    Config cfg;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return cfg;
    }
    std::ifstream in(path);
    if (!in.is_open()) {
        return cfg;
    }

    enum class Section { None, Shutdown, Remote, AutoDownload, WatchDir, RssFeed, Soulseek };
    Section sec = Section::None;
    std::string line;
    while (std::getline(in, line)) {
        std::string clean = strip_toml_comment(line);
        if (clean.empty()) continue;

        if (clean.size() >= 4 && clean.substr(0, 2) == "[[" && clean.substr(clean.size() - 2) == "]]") {
            std::string name = to_lower(trim(clean.substr(2, clean.size() - 4)));
            if (name == "auto_download.watch_dir") {
                cfg.auto_download.watch_dirs.emplace_back();
                sec = Section::WatchDir;
            } else if (name == "auto_download.rss_feed") {
                cfg.auto_download.rss_feeds.emplace_back();
                sec = Section::RssFeed;
            } else {
                sec = Section::None;
            }
            continue;
        }
        if (clean.front() == '[' && clean.back() == ']') {
            std::string name = to_lower(trim(clean.substr(1, clean.size() - 2)));
            if (name == "shutdown") sec = Section::Shutdown;
            else if (name == "remote") sec = Section::Remote;
            else if (name == "auto_download") sec = Section::AutoDownload;
            else if (name == "soulseek") sec = Section::Soulseek;
            else sec = Section::None;
            continue;
        }

        size_t eq = clean.find('=');
        if (eq == std::string::npos) continue;
        std::string key = to_lower(trim(clean.substr(0, eq)));
        std::string val = trim(clean.substr(eq + 1));

        switch (sec) {
            case Section::Shutdown:
                if (key == "command") cfg.shutdown.command = unquote_toml(val);
                break;
            case Section::Remote:
                if (key == "enabled") cfg.remote.enabled = parse_toml_bool(val, false);
                else if (key == "bind") cfg.remote.bind = unquote_toml(val);
                else if (key == "port") cfg.remote.port = parse_toml_int(val, 9191);
                else if (key == "username") cfg.remote.username = unquote_toml(val);
                else if (key == "password") cfg.remote.password = unquote_toml(val);
                else if (key == "token") cfg.remote.token = unquote_toml(val);
                else if (key == "download_dir") cfg.remote.download_dir = unquote_toml(val);
                break;
            case Section::AutoDownload:
                if (key == "enabled") cfg.auto_download.enabled = parse_toml_bool(val, false);
                else if (key == "poll_interval_seconds") {
                    cfg.auto_download.poll_interval_seconds = std::max(5, parse_toml_int(val, 300));
                }
                break;
            case Section::WatchDir:
                if (!cfg.auto_download.watch_dirs.empty()) {
                    auto& w = cfg.auto_download.watch_dirs.back();
                    if (key == "input") w.input = unquote_toml(val);
                    else if (key == "output") w.output = unquote_toml(val);
                }
                break;
            case Section::RssFeed:
                if (!cfg.auto_download.rss_feeds.empty()) {
                    auto& r = cfg.auto_download.rss_feeds.back();
                    if (key == "url") r.url = unquote_toml(val);
                    else if (key == "output") r.output = unquote_toml(val);
                    else if (key == "filter") r.filter = unquote_toml(val);
                }
                break;
            case Section::Soulseek:
                if (key == "username") cfg.soulseek.username = unquote_toml(val);
                else if (key == "password") cfg.soulseek.password = unquote_toml(val);
                else if (key == "server") cfg.soulseek.server = unquote_toml(val);
                else if (key == "listen_port") cfg.soulseek.listen_port = std::max(0, parse_toml_int(val, 0));
                break;
            case Section::None:
                break;
        }
    }
    return cfg;
}

Config Config::load() {
    Config cfg = load_default_or_file(config_dir() / "config.toml");
    if (const char* u = std::getenv("FLOWINGSIDE_SLSK_USER"); u && *u) cfg.soulseek.username = u;
    if (const char* p = std::getenv("FLOWINGSIDE_SLSK_PASS"); p && *p) cfg.soulseek.password = p;
    if (const char* s = std::getenv("FLOWINGSIDE_SLSK_SERVER"); s && *s) cfg.soulseek.server = s;
    if (const char* lp = std::getenv("FLOWINGSIDE_SLSK_PORT"); lp && *lp) {
        cfg.soulseek.listen_port = std::max(0, parse_toml_int(lp, cfg.soulseek.listen_port));
    }
    return cfg;
}

std::string Config::sample_toml() {
    return R"(# flowingside configuration
# Only shutdown, remote control, and auto-download are configurable.
# All speed, protocol, caching, and disk I/O settings use unconfigurable max-speed defaults.

[shutdown]
# Linux default: "systemctl poweroff" | BSD default: "shutdown -p now"
command = "systemctl poweroff"

# [remote] serves:
#   /api/v1/...         (native REST API)
#   /transmission/rpc   (Transmission RPC: Tremotesf, Transdrone, Transdroid)
#   /jsonrpc            (aria2 JSON-RPC 2.0: Aria2App, AriaNg)
[remote]
enabled = false
bind = "127.0.0.1"
port = 9191
username = ""
password = ""
token = ""
# download_dir = "/home/user/Downloads"

[auto_download]
enabled = false
poll_interval_seconds = 300

# [[auto_download.watch_dir]]
# input = "/home/user/Downloads/torrents"
# output = "/home/user/Downloads/completed"

# [[auto_download.rss_feed]]
# url = "https://example.org/feed.xml"
# output = "/home/user/Downloads/rss"
# filter = "1080p"

# [soulseek]
# username = ""
# password = ""
# server = "server.slsknet.org:2242"
# listen_port = 0
)";
}

}  // namespace fs_app
