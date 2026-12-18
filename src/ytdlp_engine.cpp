#include "ytdlp_engine.hpp"
#include "common.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>
#include <vector>

namespace fs_app {

namespace {

constexpr const char* kProgressPrefix = "FS_PROG|";
constexpr const char* kFinalPrefix = "FS_FINAL:";
constexpr const char* kProgressTemplate =
    "download:FS_PROG|%(progress.status)s|%(progress.downloaded_bytes)s|"
    "%(progress.total_bytes)s|%(progress.total_bytes_estimate)s|"
    "%(progress.speed)s|%(progress.eta)s|%(info.title)s";

bool is_na_token(std::string_view s) {
    std::string t = to_lower(trim(s));
    return t.empty() || t == "na" || t == "none" || t == "null" || t == "nan";
}

uint64_t parse_u64_field(std::string_view s) {
    if (is_na_token(s)) return 0;
    try {
        std::string t = trim(s);
        double d = std::stod(t);
        if (!std::isfinite(d) || d <= 0.0) return 0;
        return static_cast<uint64_t>(d);
    } catch (...) {
        return 0;
    }
}

double parse_double_field(std::string_view s) {
    if (is_na_token(s)) return 0.0;
    try {
        double d = std::stod(trim(s));
        if (!std::isfinite(d) || d < 0.0) return 0.0;
        return d;
    } catch (...) {
        return 0.0;
    }
}

int64_t parse_eta_field(std::string_view s) {
    if (is_na_token(s)) return -1;
    try {
        double d = std::stod(trim(s));
        if (!std::isfinite(d) || d < 0.0) return -1;
        return static_cast<int64_t>(d);
    } catch (...) {
        return -1;
    }
}

void set_cloexec(int fd) {
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

void set_nonblock(int fd) {
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void terminate_process_group(pid_t pid) {
    if (pid <= 0) return;
    ::kill(-pid, SIGTERM);
    int st = 0;
    for (int i = 0; i < 60; ++i) {
        pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) return;
        ::usleep(25000);
    }
    ::kill(-pid, SIGKILL);
    ::waitpid(pid, &st, 0);
}

std::string extract_concise_stderr_error(const std::string& stderr_buf, int exit_code) {
    std::string last_error;
    std::string last_non_empty;
    std::istringstream iss(stderr_buf);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        std::string t = trim(line);
        if (t.empty()) continue;
        last_non_empty = t;
        if (starts_with_icase(t, "error:")) {
            last_error = t;
        }
    }
    if (!last_error.empty()) return last_error;
    if (!last_non_empty.empty()) return last_non_empty;
    return "yt-dlp exited with status " + std::to_string(exit_code);
}

struct SubprocessResult {
    int exit_code = -1;
    bool timed_out = false;
    bool stopped = false;
    std::string stdout_buf;
    std::string stderr_buf;
    std::string launch_err;
};

SubprocessResult run_ytdlp_subprocess(
    const std::string& bin,
    const std::vector<std::string>& args,
    int timeout_seconds,
    size_t max_stdout_bytes,
    std::atomic<bool>* pause_flag,
    std::atomic<bool>* cancel_flag,
    const std::function<void(const std::string&)>& on_stdout_line) {
    SubprocessResult res;

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0) {
        res.launch_err = "pipe failed for yt-dlp stdout";
        return res;
    }
    if (::pipe(err_pipe) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        res.launch_err = "pipe failed for yt-dlp stderr";
        return res;
    }
    set_cloexec(out_pipe[0]);
    set_cloexec(out_pipe[1]);
    set_cloexec(err_pipe[0]);
    set_cloexec(err_pipe[1]);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        res.launch_err = "fork failed for yt-dlp";
        return res;
    }

    if (pid == 0) {
        ::setpgid(0, 0);
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);

        std::vector<char*> c_args;
        c_args.reserve(args.size() + 2);
        c_args.push_back(const_cast<char*>(bin.c_str()));
        for (const auto& a : args) c_args.push_back(const_cast<char*>(a.c_str()));
        c_args.push_back(nullptr);
        ::execvp(bin.c_str(), c_args.data());
        ::_exit(127);
    }

    ::setpgid(pid, pid);  // ignore race error
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);

    constexpr size_t kMaxStderrBytes = 256 * 1024;
    bool out_open = true;
    bool err_open = true;
    std::string line_accum;
    char buf[8192];
    int64_t start_ms = now_ms();

    auto drain_stdout = [&]() {
        while (out_open) {
            ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
            if (n > 0) {
                if (on_stdout_line) {
                    line_accum.append(buf, static_cast<size_t>(n));
                    size_t nl = 0;
                    while ((nl = line_accum.find('\n')) != std::string::npos) {
                        std::string line = line_accum.substr(0, nl);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        on_stdout_line(line);
                        line_accum.erase(0, nl + 1);
                    }
                    if (line_accum.size() > 1024 * 1024) {
                        line_accum.clear();
                    }
                } else {
                    size_t keep = static_cast<size_t>(n);
                    if (res.stdout_buf.size() < max_stdout_bytes) {
                        size_t avail = max_stdout_bytes - res.stdout_buf.size();
                        res.stdout_buf.append(buf, std::min(keep, avail));
                    }
                }
            } else if (n == 0) {
                out_open = false;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                out_open = false;
            }
        }
    };

    auto drain_stderr = [&]() {
        while (err_open) {
            ssize_t n = ::read(err_pipe[0], buf, sizeof(buf));
            if (n > 0) {
                size_t keep = static_cast<size_t>(n);
                if (res.stderr_buf.size() < kMaxStderrBytes) {
                    size_t avail = kMaxStderrBytes - res.stderr_buf.size();
                    res.stderr_buf.append(buf, std::min(keep, avail));
                }
            } else if (n == 0) {
                err_open = false;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                err_open = false;
            }
        }
    };

    while (out_open || err_open) {
        if ((pause_flag && pause_flag->load()) || (cancel_flag && cancel_flag->load())) {
            res.stopped = true;
            terminate_process_group(pid);
            break;
        }
        if (timeout_seconds > 0 && (now_ms() - start_ms) >= static_cast<int64_t>(timeout_seconds) * 1000) {
            res.timed_out = true;
            terminate_process_group(pid);
            break;
        }

        pollfd pfds[2];
        int nfds = 0;
        int out_idx = -1;
        int err_idx = -1;
        if (out_open) {
            out_idx = nfds;
            pfds[nfds++] = {out_pipe[0], POLLIN, 0};
        }
        if (err_open) {
            err_idx = nfds;
            pfds[nfds++] = {err_pipe[0], POLLIN, 0};
        }
        int pr = ::poll(pfds, static_cast<nfds_t>(nfds), 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            drain_stdout();
        }
        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            drain_stderr();
        }
    }

    if (on_stdout_line && !line_accum.empty()) {
        if (!line_accum.empty() && line_accum.back() == '\r') line_accum.pop_back();
        on_stdout_line(line_accum);
    }

    ::close(out_pipe[0]);
    ::close(err_pipe[0]);

    if (!res.stopped && !res.timed_out) {
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0) {
            if (errno != EINTR) break;
        }
        if (WIFEXITED(st)) res.exit_code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) res.exit_code = 128 + WTERMSIG(st);
        else res.exit_code = -1;
    }
    return res;
}

std::string escape_ytdlp_template_literal(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '%') out += "%%";
        else out.push_back(c);
    }
    return out;
}

std::string extract_media_ext(std::string_view filename) {
    static const char* const kMediaExts[] = {
        "mp4", "mkv", "webm", "mov", "mp3", "m4a", "opus",
        "flac", "ogg", "wav", "avi", "flv",
    };
    size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= filename.size()) return "";
    std::string ext = to_lower(filename.substr(dot + 1));
    for (const char* k : kMediaExts) {
        if (ext == k) return ext;
    }
    return "";
}

bool is_mergeable_container(std::string_view ext) {
    return ext == "mp4" || ext == "mkv" || ext == "webm" || ext == "mov" || ext == "flv";
}

bool looks_like_raw_format_expr(std::string_view spec) {
    std::string lower = to_lower(spec);
    return lower.find("best") != std::string::npos ||
           lower.find("worst") != std::string::npos ||
           spec.find('+') != std::string_view::npos ||
           spec.find('[') != std::string_view::npos ||
           spec.find('/') != std::string_view::npos;
}

std::string build_saved_paths_json(const std::vector<std::string>& saved_files,
                                   const std::string& playlist_dir) {
    Json meta = Json::object();
    Json arr = Json::array();
    for (const auto& f : saved_files) arr.push_back(f);
    meta["saved_files"] = std::move(arr);
    if (!playlist_dir.empty()) meta["playlist_dir"] = playlist_dir;
    return meta.dump();
}

Json parse_ytdlp_json_stdout(const std::string& raw) {
    std::string trimmed = trim(raw);
    if (trimmed.empty()) throw std::runtime_error("empty yt-dlp JSON output");
    try {
        return Json::parse(trimmed);
    } catch (...) {
        size_t pos = trimmed.find("\n{");
        if (pos != std::string::npos) {
            return Json::parse(trimmed.substr(pos + 1));
        }
        pos = trimmed.find('{');
        if (pos != std::string::npos) {
            return Json::parse(trimmed.substr(pos));
        }
        throw;
    }
}

std::string json_codec_summary(const Json& fmt) {
    std::string vc = fmt.get("vcodec").as_string();
    std::string ac = fmt.get("acodec").as_string();
    if (vc == "none") vc.clear();
    if (ac == "none") ac.clear();
    if (!vc.empty() && !ac.empty()) return vc + "," + ac;
    if (!vc.empty()) return vc;
    return ac;
}

int64_t json_filesize(const Json& obj) {
    int64_t fs = obj.get("filesize").as_int(0);
    if (fs > 0) return fs;
    int64_t fsa = obj.get("filesize_approx").as_int(0);
    if (fsa > 0) return fsa;
    return 0;
}

void populate_single_item_json(const Json& item, const Json& top, Json& out) {
    std::string title = item.get("title").as_string();
    if (title.empty()) title = top.get("title").as_string();
    out["title"] = title;

    std::string uploader = item.get("uploader").as_string();
    if (uploader.empty()) uploader = top.get("uploader").as_string();
    if (!uploader.empty()) out["uploader"] = uploader;

    std::string webpage = item.get("webpage_url").as_string();
    if (webpage.empty()) webpage = item.get("url").as_string();
    if (webpage.empty()) webpage = top.get("webpage_url").as_string();
    if (!webpage.empty()) out["webpage_url"] = webpage;

    std::string ext = item.get("ext").as_string();
    if (!ext.empty()) out["ext"] = ext;

    double dur = item.get("duration").as_double(0.0);
    if (dur > 0.0) out["duration_sec"] = dur;

    int64_t fsz = json_filesize(item);
    if (fsz > 0) out["filesize"] = fsz;

    std::string vcodec = item.get("vcodec").as_string();
    std::string acodec = item.get("acodec").as_string();
    bool is_audio_only = (vcodec == "none" && !acodec.empty() && acodec != "none");
    out["media_type"] = is_audio_only ? "audio" : "video";

    Json variants = Json::array();
    int64_t vidx = 0;
    for (const auto& fmt : item.get("formats").as_array()) {
        std::string fext = to_lower(fmt.get("ext").as_string());
        std::string fv = fmt.get("vcodec").as_string();
        std::string fa = fmt.get("acodec").as_string();
        if (fext == "mhtml") continue;
        if (fv == "none" && fa == "none") continue;

        bool has_v = (!fv.empty() && fv != "none") ||
                     (fmt.get("width").as_int(0) > 0 && fmt.get("height").as_int(0) > 0);
        bool has_a = (!fa.empty() && fa != "none");
        std::string kind = "muxed";
        if (has_v && !has_a) kind = "video";
        else if (!has_v && has_a) kind = "audio";
        else if (!has_v && !has_a && fext == "mp3") kind = "audio";

        std::string res = fmt.get("resolution").as_string();
        if (res.empty() || res == "audio only") {
            int64_t w = fmt.get("width").as_int(0);
            int64_t h = fmt.get("height").as_int(0);
            if (w > 0 && h > 0) {
                res = std::to_string(w) + "x" + std::to_string(h);
            } else if (kind == "audio") {
                res = "";
            }
        }

        double tbr = fmt.get("tbr").as_double(0.0);
        if (tbr <= 0.0) {
            tbr = fmt.get("vbr").as_double(0.0) + fmt.get("abr").as_double(0.0);
        }
        int64_t bw = tbr > 0.0 ? static_cast<int64_t>(tbr * 1000.0) : 0;

        Json v = Json::object();
        v["index"] = vidx++;
        v["format_id"] = fmt.get("format_id").as_string();
        v["kind"] = kind;
        if (!res.empty()) v["resolution"] = res;
        if (bw > 0) v["bandwidth"] = bw;
        std::string codecs = json_codec_summary(fmt);
        if (!codecs.empty()) v["codecs"] = codecs;
        std::string lang = fmt.get("language").as_string();
        if (!lang.empty()) v["language"] = lang;
        if (!fext.empty()) v["ext"] = fext;
        int64_t vfs = json_filesize(fmt);
        if (vfs > 0) v["filesize"] = vfs;
        variants.push_back(std::move(v));
    }
    if (!variants.as_array().empty()) {
        out["variants"] = std::move(variants);
    }
}

}  // namespace

bool parse_ytdlp_progress_line(std::string_view line, YtDlpProgressLine& out) {
    out = YtDlpProgressLine{};
    if (!line.starts_with(kProgressPrefix)) return false;

    std::string_view parts[8];
    size_t start = 0;
    for (int i = 0; i < 7; ++i) {
        size_t bar = line.find('|', start);
        if (bar == std::string_view::npos) return false;
        parts[i] = line.substr(start, bar - start);
        start = bar + 1;
    }
    parts[7] = line.substr(start);

    if (parts[0] != "FS_PROG") return false;
    out.status = trim(parts[1]);
    out.downloaded_bytes = parse_u64_field(parts[2]);
    uint64_t total_exact = parse_u64_field(parts[3]);
    uint64_t total_est = parse_u64_field(parts[4]);
    out.total_bytes = (total_exact > 0) ? total_exact : total_est;
    out.speed_bps = parse_double_field(parts[5]);
    out.eta_seconds = parse_eta_field(parts[6]);
    if (!is_na_token(parts[7])) {
        out.title = trim(parts[7]);
    }
    return true;
}

bool should_try_ytdlp_fallback(const std::string& url, const Json& direct_probe) {
    std::string scheme = extract_url_scheme(url);
    if (scheme != "http" && scheme != "https") return false;
    if (direct_probe.contains("error")) return true;
    if (direct_probe.get("status_code").as_int(0) >= 400) return true;

    std::string ct = to_lower(direct_probe.get("content_type").as_string());
    if (ct.find("text/html") != std::string::npos ||
        ct.find("application/xhtml+xml") != std::string::npos) {
        std::string cd = to_lower(direct_probe.get("headers").get("content-disposition").as_string());
        if (cd.find("attachment") != std::string::npos) return false;
        return true;
    }
    return false;
}

YtDlpEngine::YtDlpEngine(CacheDB& db) : db_(db) {}

std::string YtDlpEngine::find_binary() {
    if (const char* override_bin = std::getenv("FLOWINGSIDE_YTDLP_BIN");
        override_bin && *override_bin) {
        if (::access(override_bin, X_OK) == 0) {
            return std::string(override_bin);
        }
        return "";
    }
    if (const char* path_env = std::getenv("PATH"); path_env && *path_env) {
        std::istringstream iss(path_env);
        std::string dir;
        while (std::getline(iss, dir, ':')) {
            if (dir.empty()) continue;
            std::filesystem::path cand = std::filesystem::path(dir) / "yt-dlp";
            if (::access(cand.c_str(), X_OK) == 0) {
                return cand.string();
            }
        }
    }
    return "";
}

bool YtDlpEngine::is_available() {
    return !find_binary().empty();
}

Json YtDlpEngine::probe(const std::string& source, bool force_live) {
    std::string cache_key = trim(source);
    std::string effective_src = strip_ytdlp_prefix(cache_key);

    if (!force_live) {
        if (auto cached = db_.get_ytdlp_meta(cache_key)) {
            Json j = *cached;
            j["cache_hit"] = true;
            return j;
        }
    }

    std::string bin = find_binary();
    if (bin.empty()) {
        Json e = Json::object();
        e["error"] = "yt-dlp is required for this source but was not found on PATH. Install yt-dlp and try again.";
        return e;
    }

    std::vector<std::string> args = {
        "--dump-single-json",
        "--flat-playlist",
        "--no-warnings",
        "--no-color",
        "--",
        effective_src,
    };

    auto res = run_ytdlp_subprocess(bin, args, 45, 16 * 1024 * 1024, nullptr, nullptr, nullptr);
    if (!res.launch_err.empty()) {
        Json e = Json::object();
        e["error"] = res.launch_err;
        return e;
    }
    if (res.timed_out) {
        Json e = Json::object();
        e["error"] = "yt-dlp probe timed out";
        return e;
    }
    if (res.exit_code != 0) {
        Json e = Json::object();
        e["error"] = extract_concise_stderr_error(res.stderr_buf, res.exit_code);
        return e;
    }

    Json raw;
    try {
        raw = parse_ytdlp_json_stdout(res.stdout_buf);
    } catch (const std::exception& ex) {
        Json e = Json::object();
        e["error"] = std::string("Failed to parse yt-dlp metadata JSON: ") + ex.what();
        return e;
    }

    Json out = Json::object();
    out["kind"] = "ytdlp";
    out["source"] = effective_src;
    std::string extractor = raw.get("extractor_key").as_string();
    if (extractor.empty()) extractor = raw.get("extractor").as_string();
    if (!extractor.empty()) out["extractor"] = extractor;

    std::string top_type = raw.get("_type").as_string();
    const auto& entries = raw.get("entries").as_array();
    bool has_entries = (top_type == "playlist" || top_type == "multi_video") && !entries.empty();

    if (has_entries && entries.size() > 1) {
        out["media_type"] = "playlist";
        std::string title = raw.get("title").as_string();
        if (title.empty()) title = derive_name_from_source(effective_src);
        out["title"] = title;
        std::string uploader = raw.get("uploader").as_string();
        if (!uploader.empty()) out["uploader"] = uploader;
        std::string webpage = raw.get("webpage_url").as_string();
        if (!webpage.empty()) out["webpage_url"] = webpage;
        out["playlist_count"] = static_cast<int64_t>(entries.size());

        Json files = Json::array();
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& ent = entries[i];
            std::string etitle = ent.get("title").as_string();
            if (etitle.empty()) etitle = ent.get("id").as_string();
            if (etitle.empty()) etitle = "item_" + std::to_string(i + 1);
            std::string epath = sanitize_name(etitle);
            std::string eext = ent.get("ext").as_string();
            if (!eext.empty() && !ends_with_icase(epath, "." + eext)) {
                epath += "." + eext;
            }

            Json fj = Json::object();
            fj["index"] = static_cast<int64_t>(i);
            fj["playlist_index"] = static_cast<int64_t>(i + 1);
            fj["id"] = ent.get("id").as_string();
            fj["size"] = json_filesize(ent);
            double edur = ent.get("duration").as_double(0.0);
            if (edur > 0.0) fj["duration_sec"] = edur;
            fj["path"] = epath;
            files.push_back(std::move(fj));
        }
        out["files"] = std::move(files);
    } else if (has_entries && entries.size() == 1) {
        populate_single_item_json(entries.front(), raw, out);
        std::string ent_ext = entries.front().get("extractor_key").as_string();
        if (!ent_ext.empty()) out["extractor"] = ent_ext;
    } else {
        populate_single_item_json(raw, raw, out);
    }

    db_.upsert_ytdlp_meta(cache_key, out.dump());
    out["cache_hit"] = false;
    return out;
}

bool YtDlpEngine::download(const TaskRecord& task,
                           const std::filesystem::path& output_dir,
                           std::atomic<bool>& pause_flag,
                           std::atomic<bool>& cancel_flag,
                           const std::function<void(const DirectProgress&)>& on_progress,
                           std::string& err) {
    std::string bin = find_binary();
    if (bin.empty()) {
        err = "yt-dlp not found on PATH; install yt-dlp to download this source";
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(output_dir, ec);

    std::string effective_src = strip_ytdlp_prefix(task.source);
    Json pinfo = probe(task.source, false);
    bool have_probe = !pinfo.contains("error");

    const auto& files_arr = have_probe ? pinfo.get("files").as_array() : JsonArray{};
    bool is_playlist = have_probe &&
                       pinfo.get("media_type").as_string() == "playlist" &&
                       files_arr.size() > 1;
    std::string display_title = have_probe ? pinfo.get("title").as_string() : "";

    std::string playlist_items_arg;
    size_t selected_count = is_playlist ? files_arr.size() : 1;
    std::string format_arg;

    if (!task.selected_files.empty()) {
        if (is_playlist) {
            std::vector<std::string> paths;
            paths.reserve(files_arr.size());
            for (const auto& f : files_arr) {
                paths.push_back(f.get("path").as_string());
            }
            auto sel = parse_file_selection(task.selected_files, paths);
            std::ostringstream oss;
            size_t count = 0;
            for (size_t i = 0; i < sel.size(); ++i) {
                if (sel[i]) {
                    if (count > 0) oss << ',';
                    oss << (i + 1);
                    ++count;
                }
            }
            if (count == 0) {
                err = "No playlist items matched --files selection";
                return false;
            }
            playlist_items_arg = oss.str();
            selected_count = count;
        } else {
            const auto& variants = have_probe ? pinfo.get("variants").as_array() : JsonArray{};
            std::vector<std::string> labels;
            labels.reserve(variants.size());
            for (const auto& v : variants) {
                labels.push_back(v.get("format_id").as_string() + "_" +
                                 v.get("kind").as_string() + "_" +
                                 v.get("resolution").as_string() + "_" +
                                 v.get("ext").as_string() + "_" +
                                 v.get("language").as_string());
            }
            auto sel = parse_file_selection(task.selected_files, labels);
            std::vector<const Json*> matched;
            for (size_t i = 0; i < variants.size(); ++i) {
                if (sel[i] && !variants[i].get("format_id").as_string().empty()) {
                    matched.push_back(&variants[i]);
                }
            }
            if (matched.size() == 1) {
                format_arg = matched[0]->get("format_id").as_string();
            } else if (matched.size() > 1) {
                std::vector<std::string> vids;
                std::vector<std::string> auds;
                for (const Json* m : matched) {
                    std::string k = m->get("kind").as_string();
                    if (k == "video") vids.push_back(m->get("format_id").as_string());
                    else if (k == "audio") auds.push_back(m->get("format_id").as_string());
                }
                if (vids.size() == 1 && auds.size() == 1) {
                    format_arg = vids[0] + "+" + auds[0];
                } else {
                    std::ostringstream oss;
                    for (size_t i = 0; i < matched.size(); ++i) {
                        if (i > 0) oss << '/';
                        oss << matched[i]->get("format_id").as_string();
                    }
                    format_arg = oss.str();
                }
            } else if (looks_like_raw_format_expr(task.selected_files)) {
                format_arg = task.selected_files;
            } else {
                err = "No formats matched --files selection";
                return false;
            }
        }
    }

    std::filesystem::path tmp_dir = output_dir / (".flowingside_ytdlp_" + std::to_string(task.id));
    bool use_playlist_dir = is_playlist && (selected_count > 1);
    std::string playlist_dir_str;
    std::filesystem::path home_dir = output_dir;
    if (use_playlist_dir) {
        std::string folder = sanitize_name(display_title.empty() ? task.name : display_title);
        home_dir = output_dir / folder;
        playlist_dir_str = home_dir.string();
    }
    std::filesystem::create_directories(home_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    std::string out_template;
    std::string merge_fmt;
    if (!use_playlist_dir && !task.output_filename.empty()) {
        std::string fn = sanitize_name(task.output_filename);
        std::string ext = extract_media_ext(fn);
        std::string escaped = escape_ytdlp_template_literal(fn);
        if (!ext.empty()) {
            out_template = escaped;
            if (is_mergeable_container(ext)) merge_fmt = ext;
        } else {
            out_template = escaped + ".%(ext)s";
        }
    } else if (use_playlist_dir) {
        std::set<std::string> seen_paths;
        bool all_distinct = true;
        for (const auto& f : files_arr) {
            std::string p = to_lower(f.get("path").as_string());
            if (!seen_paths.insert(p).second) {
                all_distinct = false;
                break;
            }
        }
        out_template = all_distinct ? "%(title)s.%(ext)s" : "%(autonumber)02d - %(title)s.%(ext)s";
    } else {
        out_template = "%(title)s.%(ext)s";
    }

    std::vector<std::string> saved_files;
    std::set<std::string> saved_set;
    std::string final_filename;
    uint64_t prior_streams_dl = 0;
    uint64_t cur_stream_dl = 0;
    uint64_t cur_stream_total = 0;
    double last_speed = 0.0;
    int64_t last_eta = -1;
    int64_t last_emit_ms = 0;

    auto emit_progress = [&](const std::string& status, bool force) {
        if (!on_progress) return;
        int64_t now = now_ms();
        if (!force && (now - last_emit_ms) < 250) return;
        last_emit_ms = now;
        DirectProgress dp;
        dp.task_id = task.id;
        dp.status = status;
        dp.downloaded_bytes = prior_streams_dl + cur_stream_dl;
        dp.total_bytes = (cur_stream_total > 0) ? (prior_streams_dl + cur_stream_total) : 0;
        dp.speed_bps = last_speed;
        dp.eta_seconds = last_eta;
        dp.final_filename = final_filename;
        dp.display_name = display_title;
        if (!saved_files.empty() || !playlist_dir_str.empty()) {
            dp.saved_paths_json = build_saved_paths_json(saved_files, playlist_dir_str);
        }
        on_progress(dp);
    };

    if (!display_title.empty()) {
        emit_progress("downloading", true);
    }

    std::vector<std::string> args = {
        "--newline",
        "--no-color",
        "--progress",
        "--no-simulate",
        "--quiet",
        "--continue",
        "--concurrent-fragments", "16",
        "--retries", "10",
        "--fragment-retries", "10",
        "--progress-template", kProgressTemplate,
        "--print", std::string("after_move:") + kFinalPrefix + "%(filepath)s",
        "-P", "home:" + home_dir.string(),
        "-P", "temp:" + tmp_dir.string(),
        "-o", out_template,
    };
    if (!playlist_items_arg.empty()) {
        args.push_back("-I");
        args.push_back(playlist_items_arg);
    }
    if (!format_arg.empty()) {
        args.push_back("-f");
        args.push_back(format_arg);
    }
    if (!merge_fmt.empty()) {
        args.push_back("--merge-output-format");
        args.push_back(merge_fmt);
    }
    args.push_back("--");
    args.push_back(effective_src);

    auto res = run_ytdlp_subprocess(
        bin,
        args,
        0,
        0,
        &pause_flag,
        &cancel_flag,
        [&](const std::string& line) {
            if (line.starts_with(kProgressPrefix)) {
                YtDlpProgressLine pl;
                if (parse_ytdlp_progress_line(line, pl)) {
                    if (!use_playlist_dir && !pl.title.empty() && display_title.empty()) {
                        display_title = pl.title;
                    }
                    if (pl.status == "finished") {
                        prior_streams_dl += std::max(pl.downloaded_bytes, cur_stream_dl);
                        cur_stream_dl = 0;
                        cur_stream_total = 0;
                        last_speed = pl.speed_bps;
                        last_eta = -1;
                        emit_progress("downloading", true);
                    } else {
                        cur_stream_dl = pl.downloaded_bytes;
                        if (pl.total_bytes > 0) cur_stream_total = pl.total_bytes;
                        last_speed = pl.speed_bps;
                        last_eta = pl.eta_seconds;
                        emit_progress("downloading", false);
                    }
                }
            } else if (line.starts_with(kFinalPrefix)) {
                std::string fpath = trim(line.substr(std::strlen(kFinalPrefix)));
                if (!fpath.empty() && saved_set.insert(fpath).second) {
                    saved_files.push_back(fpath);
                    if (!use_playlist_dir) {
                        final_filename = std::filesystem::path(fpath).filename().string();
                    }
                    emit_progress("downloading", true);
                }
            }
        });

    if (!res.launch_err.empty()) {
        err = res.launch_err;
        return false;
    }

    if (res.stopped) {
        if (cancel_flag.load()) {
            std::filesystem::remove_all(tmp_dir, ec);
        }
        return false;
    }

    if (res.exit_code != 0) {
        err = extract_concise_stderr_error(res.stderr_buf, res.exit_code);
        return false;
    }

    std::filesystem::remove_all(tmp_dir, ec);

    uint64_t final_bytes = 0;
    for (const auto& f : saved_files) {
        std::error_code sec;
        auto sz = std::filesystem::file_size(f, sec);
        if (!sec) final_bytes += sz;
    }
    if (final_bytes == 0) {
        final_bytes = prior_streams_dl + cur_stream_dl;
    }

    if (on_progress) {
        DirectProgress dp;
        dp.task_id = task.id;
        dp.status = "completed";
        dp.total_bytes = final_bytes;
        dp.downloaded_bytes = final_bytes;
        dp.speed_bps = 0.0;
        dp.eta_seconds = 0;
        dp.final_filename = final_filename;
        dp.display_name = display_title;
        if (!saved_files.empty() || !playlist_dir_str.empty()) {
            dp.saved_paths_json = build_saved_paths_json(saved_files, playlist_dir_str);
        }
        on_progress(dp);
    }
    return true;
}

}  // namespace fs_app
