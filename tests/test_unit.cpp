#include "cache_db.hpp"
#include "common.hpp"
#include "config.hpp"
#include "disk_writer.hpp"
#include "json.hpp"
#include "remote_api.hpp"
#include "remote_compat.hpp"
#include "stream_engine.hpp"
#include "ytdlp_engine.hpp"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

using namespace fs_app;

static void test_duration_parser() {
    assert(parse_duration_seconds("3600") == 3600);
    assert(parse_duration_seconds("24h") == 86400);
    assert(parse_duration_seconds("1w") == 7 * 86400);
    assert(parse_duration_seconds("1d12h30m15s") == 86400 + 12 * 3600 + 30 * 60 + 15);
    assert(parse_duration_seconds("0") == 0);
    assert(parse_duration_seconds("finish") == 0);
    assert(!parse_duration_seconds("-5").has_value());
    assert(!parse_duration_seconds("abc").has_value());
    assert(!parse_duration_seconds("").has_value());
    std::cout << "[PASS] duration_parser\n";
}

static void test_json_roundtrip() {
    Json o = Json::object();
    o["int"] = 42;
    o["dbl"] = 3.5;
    o["str"] = "hello\n\"world\"";
    o["bool"] = true;
    Json arr = Json::array();
    arr.push_back(1);
    arr.push_back("two");
    o["arr"] = arr;

    std::string dumped = o.dump();
    Json parsed = Json::parse(dumped);
    assert(parsed.get("int").as_int() == 42);
    assert(parsed.get("str").as_string() == "hello\n\"world\"");
    assert(parsed.get("bool").as_bool() == true);
    assert(parsed.get("arr").as_array().size() == 2);
    std::cout << "[PASS] json_roundtrip\n";
}

static void test_config_parser(const std::filesystem::path& tmp_dir) {
    auto cfg_path = tmp_dir / "config.toml";
    {
        std::ofstream out(cfg_path);
        out << R"(
[shutdown]
command = "echo poweroff"

[remote]
enabled = true
bind = "127.0.0.1"
port = 9292
username = "admin"
password = "secret"
token = "tok123"
download_dir = "/tmp/remote_dl"

[auto_download]
enabled = true
poll_interval_seconds = 60

[[auto_download.watch_dir]]
input = "/tmp/in1"
output = "/tmp/out1"

[[auto_download.rss_feed]]
url = "http://127.0.0.1/feed.xml"
output = "/tmp/rss1"
filter = "1080p"
)";
    }
    Config cfg = Config::load_default_or_file(cfg_path);
    assert(cfg.shutdown.command == "echo poweroff");
    assert(cfg.remote_is_active());
    assert(cfg.remote.port == 9292);
    assert(cfg.remote.token == "tok123");
    assert(cfg.remote.download_dir == "/tmp/remote_dl");
    assert(cfg.remote_download_dir() == std::filesystem::path("/tmp/remote_dl"));
    assert(cfg.auto_download_is_active());
    assert(cfg.auto_download.poll_interval_seconds == 60);
    assert(cfg.auto_download.watch_dirs.size() == 1);
    assert(cfg.auto_download.watch_dirs[0].input == "/tmp/in1");
    assert(cfg.auto_download.rss_feeds.size() == 1);
    assert(cfg.auto_download.rss_feeds[0].filter == "1080p");
    std::cout << "[PASS] config_parser\n";
}

static void test_paths_and_selection() {
    auto b1 = resolve_base_dir(std::nullopt, "/home/user/dl");
    assert(b1 == std::filesystem::path("/home/user/dl"));

    auto b2 = resolve_base_dir(std::string("sub/dir"), "/home/user/dl");
    assert(b2 == std::filesystem::path("/home/user/dl/sub/dir"));

    auto d1 = resolve_download_dir(std::nullopt, "/home/user/dl", "archive.tar.gz");
    assert(d1 == std::filesystem::path("/home/user/dl/archive.tar.gz"));

    auto d2 = resolve_download_dir(std::string("/nonexistent_fs_mnt/data"), "/home/user/dl", "../evil/file.zip");
    assert(d2 == std::filesystem::path("/nonexistent_fs_mnt/data/_evil_file.zip"));

    std::vector<std::string> files = {"README.md", "video/ep01.mkv", "video/ep02.mkv", "subs/ep01.srt"};
    auto sel1 = parse_file_selection("0,2", files);
    assert(sel1[0] && !sel1[1] && sel1[2] && !sel1[3]);

    auto sel2 = parse_file_selection("*.mkv,*.srt", files);
    assert(!sel2[0] && sel2[1] && sel2[2] && sel2[3]);

    auto sel3 = parse_file_selection("1-3", files);
    assert(!sel3[0] && sel3[1] && sel3[2] && sel3[3]);

    auto ex1 = parse_file_selection("!README.md,!*.srt", files);
    assert(!ex1[0] && ex1[1] && ex1[2] && !ex1[3]);

    auto ex2 = parse_file_selection("!0,!2-3", files);
    assert(!ex2[0] && ex2[1] && !ex2[2] && !ex2[3]);

    auto ex3 = parse_file_selection("^*.srt,^0", files);
    assert(!ex3[0] && ex3[1] && ex3[2] && !ex3[3]);

    auto mix = parse_file_selection("*.mkv,!*ep02*", files);
    assert(!mix[0] && mix[1] && !mix[2] && !mix[3]);

    std::cout << "[PASS] paths_and_selection\n";
}

static void test_cache_db_and_eta_sort(const std::filesystem::path& tmp_dir) {
    CacheDB db(tmp_dir / "test_cache.db");

    TaskRecord t1;
    t1.type = "direct"; t1.source = "http://a"; t1.name = "slow"; t1.location = "/tmp";
    t1.caller_cwd = "/tmp"; t1.status = "downloading"; t1.eta_seconds = 300;
    t1.id = db.create_task(t1);

    TaskRecord t2;
    t2.type = "direct"; t2.source = "http://b"; t2.name = "fast"; t2.location = "/tmp";
    t2.caller_cwd = "/tmp"; t2.status = "downloading"; t2.eta_seconds = 10;
    t2.id = db.create_task(t2);

    TaskRecord t3;
    t3.type = "shutdown"; t3.source = "poweroff"; t3.name = "shutdown"; t3.location = "-";
    t3.caller_cwd = "-"; t3.status = "scheduled"; t3.scheduled_at = now_unix() + 60;
    t3.id = db.create_task(t3);

    auto tasks = db.list_tasks();
    sort_tasks_by_eta(tasks, now_unix());
    assert(tasks.size() == 3);
    assert(tasks[0].name == "fast");
    assert(tasks[1].name == "slow");
    assert(tasks[2].name == "shutdown");

    UrlMetaRecord um;
    um.url = "https://example.org/file.bin";
    um.final_url = um.url;
    um.protocol = "https";
    um.status_code = 200;
    um.content_length = 123456;
    um.accept_ranges = true;
    um.filename = "file.bin";
    db.upsert_url_meta(um);
    auto got = db.get_url_meta(um.url);
    assert(got.has_value() && got->content_length == 123456 && got->accept_ranges);

    std::cout << "[PASS] cache_db_and_eta_sort\n";
}

static void test_hls_and_dash_parsers() {
    std::string m3u8 = R"(#EXTM3U
#EXT-X-VERSION:3
#EXT-X-TARGETDURATION:4
#EXT-X-MEDIA-SEQUENCE:10
#EXT-X-KEY:METHOD=AES-128,URI="enc.key"
#EXTINF:4.0,
seg10.ts
#EXTINF:4.0,
seg11.ts
#EXT-X-ENDLIST
)";
    ParsedStreamManifest hls_mf;
    std::string err;
    assert(parse_hls_playlist(m3u8, "http://127.0.0.1:8080/hls/playlist.m3u8", hls_mf, err));
    assert(hls_mf.type == "hls");
    assert(hls_mf.tracks.size() == 1);
    assert(hls_mf.tracks[0].segments.size() == 2);
    assert(hls_mf.tracks[0].segments[0].uri == "http://127.0.0.1:8080/hls/seg10.ts");
    assert(hls_mf.tracks[0].segments[0].key_uri == "http://127.0.0.1:8080/hls/enc.key");
    assert(hls_mf.tracks[0].segments[1].media_seq == 11);

    std::string mpd = R"(<?xml version="1.0"?>
<MPD mediaPresentationDuration="PT6.0S">
  <Period>
    <AdaptationSet mimeType="video/mp4" contentType="video">
      <Representation id="v1" bandwidth="1500000" width="1280" height="720" codecs="avc1.4d401f">
        <SegmentTemplate initialization="init-$RepresentationID$.mp4" media="seg-$RepresentationID$-$Number$.m4s" startNumber="1" timescale="1000" duration="3000"/>
      </Representation>
    </AdaptationSet>
  </Period>
</MPD>)";
    ParsedStreamManifest dash_mf;
    assert(parse_dash_mpd(mpd, "http://127.0.0.1:8080/dash/manifest.mpd", dash_mf, err));
    assert(dash_mf.type == "dash");
    assert(dash_mf.tracks.size() == 1);
    assert(dash_mf.tracks[0].segments.size() == 3);  // 1 init + 2 media
    assert(dash_mf.tracks[0].segments[0].uri == "http://127.0.0.1:8080/dash/init-v1.mp4");
    assert(dash_mf.tracks[0].segments[2].uri == "http://127.0.0.1:8080/dash/seg-v1-2.m4s");
    std::cout << "[PASS] hls_and_dash_parsers\n";
}

static void test_disk_writer(const std::filesystem::path& tmp_dir) {
    auto out_p = tmp_dir / "writer_test.bin";
    DiskWriter dw;
    std::string err;
    assert(dw.open(out_p, 1024, true, err));
    std::string p1(512, 'A');
    std::string p2(512, 'B');
    assert(dw.write_at(512, p2.data(), p2.size(), err));
    assert(dw.write_at(0, p1.data(), p1.size(), err));
    assert(dw.close(err));

    std::ifstream in(out_p, std::ios::binary);
    std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(got.size() == 1024);
    assert(got.substr(0, 512) == p1);
    assert(got.substr(512, 512) == p2);
    std::cout << "[PASS] disk_writer\n";
}

static void test_ytdlp_helpers(const std::filesystem::path& tmp_dir) {
    // Source classification
    assert(classify_source("ytsearch:lofi beats") == SourceKind::YtDlp);
    assert(classify_source("ytsearch5:kernel talk") == SourceKind::YtDlp);
    assert(classify_source("ytsearchall:rust") == SourceKind::YtDlp);
    assert(classify_source("ytsearchdate3:news") == SourceKind::YtDlp);
    assert(classify_source("scsearch:ambient") == SourceKind::YtDlp);
    assert(classify_source("ytdlp:https://example.com/page") == SourceKind::YtDlp);
    assert(classify_source("rtmp://live.example.com/app/stream") == SourceKind::YtDlp);
    assert(classify_source("rtsp://cam.example.com/live") == SourceKind::YtDlp);
    assert(classify_source("https://www.youtube.com/watch?v=abc123") == SourceKind::YtDlp);
    assert(classify_source("https://youtu.be/abc123") == SourceKind::YtDlp);
    assert(classify_source("https://www.twitch.tv/somechannel") == SourceKind::YtDlp);
    assert(classify_source("https://example.com/archive.tar.gz") == SourceKind::DirectUrl);
    assert(classify_source("https://example.com/video.mp4") == SourceKind::DirectUrl);
    assert(classify_source("https://www.youtube.com/file.zip") == SourceKind::DirectUrl);
    assert(classify_source("https://example.com/live/playlist.m3u8") == SourceKind::Stream);
    assert(classify_source("magnet:?xt=urn:btih:0123456789abcdef") == SourceKind::Magnet);
    assert(classify_source("sftp://user@host/file.bin") == SourceKind::Sftp);
    assert(strip_ytdlp_prefix("ytdlp:https://example.com/v") == "https://example.com/v");
    assert(derive_name_from_source("ytsearch:lofi beats") == "lofi beats");
    assert(derive_name_from_source("ytdlp:https://example.com/clip.mp4") == "clip.mp4");

    // should_try_ytdlp_fallback
    {
        Json bin200 = Json::object();
        bin200["status_code"] = 200;
        bin200["content_type"] = "application/octet-stream";
        assert(!should_try_ytdlp_fallback("https://example.com/a.bin", bin200));

        Json mp4_200 = Json::object();
        mp4_200["status_code"] = 200;
        mp4_200["content_type"] = "video/mp4";
        assert(!should_try_ytdlp_fallback("https://example.com/a.mp4", mp4_200));

        Json html_200 = Json::object();
        html_200["status_code"] = 200;
        html_200["content_type"] = "text/html; charset=utf-8";
        assert(should_try_ytdlp_fallback("https://example.com/watch", html_200));

        Json html_att = Json::object();
        html_att["status_code"] = 200;
        html_att["content_type"] = "text/html";
        Json hdrs = Json::object();
        hdrs["content-disposition"] = "attachment; filename=\"page.html\"";
        html_att["headers"] = hdrs;
        assert(!should_try_ytdlp_fallback("https://example.com/export", html_att));

        Json http_403 = Json::object();
        http_403["status_code"] = 403;
        http_403["content_type"] = "text/plain";
        assert(should_try_ytdlp_fallback("https://example.com/protected", http_403));

        Json err_probe = Json::object();
        err_probe["error"] = "HTTP Error";
        assert(should_try_ytdlp_fallback("https://example.com/fail", err_probe));
        assert(!should_try_ytdlp_fallback("ftp://example.com/fail", err_probe));
    }

    // parse_ytdlp_progress_line
    {
        YtDlpProgressLine pl;
        assert(parse_ytdlp_progress_line("FS_PROG|downloading|1024|4096|NA|512.5|6|My Title", pl));
        assert(pl.status == "downloading");
        assert(pl.downloaded_bytes == 1024);
        assert(pl.total_bytes == 4096);
        assert(pl.speed_bps == 512.5);
        assert(pl.eta_seconds == 6);
        assert(pl.title == "My Title");

        assert(parse_ytdlp_progress_line("FS_PROG|downloading|2048|NA|8192|NA|NA|Part 1 | Part 2 | Final", pl));
        assert(pl.downloaded_bytes == 2048);
        assert(pl.total_bytes == 8192);
        assert(pl.speed_bps == 0.0);
        assert(pl.eta_seconds == -1);
        assert(pl.title == "Part 1 | Part 2 | Final");

        assert(parse_ytdlp_progress_line("FS_PROG|finished|4096|4096|NA|1000|NA|Done", pl));
        assert(pl.status == "finished");
        assert(pl.downloaded_bytes == 4096);

        assert(!parse_ytdlp_progress_line("unrelated log line", pl));
        assert(!parse_ytdlp_progress_line("FS_PROG|only|three|fields", pl));
    }

    // CacheDB ytdlp_meta_cache
    {
        CacheDB db(tmp_dir / "ytdlp_cache.db");
        Json meta = Json::object();
        meta["kind"] = "ytdlp";
        meta["title"] = "Cached Video";
        db.upsert_ytdlp_meta("ytsearch:cached", meta.dump());
        auto got = db.get_ytdlp_meta("ytsearch:cached");
        assert(got.has_value());
        assert(got->get("title").as_string() == "Cached Video");
        assert(got->get("cached_at").as_int(0) > 0);
        assert(db.get_cache_stats().get("ytdlp_cached").as_int(0) == 1);
    }

    std::cout << "[PASS] ytdlp_helpers\n";
}

static void test_remote_compat_helpers() {
    // GID conversion
    assert(task_id_to_gid(1) == "0000000000000001");
    assert(task_id_to_gid(42) == "000000000000002a");
    assert(gid_to_task_id("0000000000000001") == 1);
    assert(gid_to_task_id("000000000000002a") == 42);
    assert(gid_to_task_id("0123456789abcdef") == static_cast<int64_t>(0x0123456789abcdefULL));
    assert(!gid_to_task_id("").has_value());
    assert(!gid_to_task_id("0000000000000000").has_value());
    assert(!gid_to_task_id("zzzz").has_value());

    // aria2 1-based select-file -> 0-based flowingside spec
    assert(aria2_select_file_to_spec("") == "");
    assert(aria2_select_file_to_spec("1") == "0");
    assert(aria2_select_file_to_spec("1,3-5") == "0,2-4");
    assert(aria2_select_file_to_spec("0,bad,2") == "1");

    // Status mappings
    assert(task_status_to_transmission("paused") == 0);
    assert(task_status_to_transmission("cancelled") == 0);
    assert(task_status_to_transmission("failed") == 0);
    assert(task_status_to_transmission("queued") == 3);
    assert(task_status_to_transmission("scheduled") == 3);
    assert(task_status_to_transmission("downloading") == 4);
    assert(task_status_to_transmission("probing") == 4);
    assert(task_status_to_transmission("completed") == 6);

    assert(task_status_to_aria2("downloading") == "active");
    assert(task_status_to_aria2("probing") == "active");
    assert(task_status_to_aria2("queued") == "waiting");
    assert(task_status_to_aria2("scheduled") == "waiting");
    assert(task_status_to_aria2("paused") == "paused");
    assert(task_status_to_aria2("completed") == "complete");
    assert(task_status_to_aria2("failed") == "error");
    assert(task_status_to_aria2("cancelled") == "removed");

    // HTTP chunked decoder
    std::string decoded;
    bool incomplete = false;
    assert(decode_http_chunked("5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n", decoded, incomplete));
    assert(decoded == "hello world" && !incomplete);

    assert(!decode_http_chunked("5\r\nhel", decoded, incomplete));
    assert(incomplete);

    assert(!decode_http_chunked("zz\r\nbad\r\n0\r\n\r\n", decoded, incomplete));
    assert(!incomplete);

    std::cout << "[PASS] remote_compat_helpers\n";
}

int main() {
    auto tmp_dir = std::filesystem::current_path() / "build" / "unit_tmp";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    test_duration_parser();
    test_json_roundtrip();
    test_config_parser(tmp_dir);
    test_paths_and_selection();
    test_cache_db_and_eta_sort(tmp_dir);
    test_hls_and_dash_parsers();
    test_disk_writer(tmp_dir);
    test_ytdlp_helpers(tmp_dir);
    test_remote_compat_helpers();

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "ALL C++ UNIT TESTS PASSED!\n";
    return 0;
}
