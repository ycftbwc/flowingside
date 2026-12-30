#include "cache_db.hpp"
#include "common.hpp"
#include "config.hpp"
#include "disk_writer.hpp"
#include "json.hpp"
#include "remote_api.hpp"
#include "remote_compat.hpp"
#include "segment_checkpointer.hpp"
#include "soulseek_engine.hpp"
#include "stream_engine.hpp"
#include "ytdlp_engine.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/aes.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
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

    // Build mock RemoteCompatDeps for direct Transmission / aria2 schema verification
    TaskRecord sample;
    sample.id = 7;
    sample.type = "torrent";
    sample.source = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567";
    sample.name = "SamplePack";
    sample.location = "/tmp";
    sample.status = "downloading";
    sample.created_at = 1700000000;
    sample.started_at = 1700000010;
    sample.total_bytes = 2000;
    sample.downloaded_bytes = 500;
    sample.speed_bps = 1234.0;
    sample.eta_seconds = 12;

    std::vector<TaskRecord> store = {sample};
    std::string dl_dir = "/tmp";
    RemoteCompatDeps deps;
    deps.get_download_dir = [&]() { return dl_dir; };
    deps.set_download_dir = [&](const std::string& d) { dl_dir = d; };
    deps.get_session_id = []() { return std::string("unit-test-sid"); };
    deps.get_listen_port = []() { return 51413; };
    deps.get_dht_enabled = []() { return true; };
    deps.check_secret_token = [](const std::string& tok) { return tok == "sec"; };
    deps.list_tasks = [&]() { return store; };
    deps.get_task = [&](int64_t id) -> std::optional<TaskRecord> {
        for (const auto& t : store) if (t.id == id) return t;
        return std::nullopt;
    };
    deps.get_torrent_details = [](int64_t, const std::string&) {
        Json ti = Json::object();
        ti["info_hash"] = "0123456789abcdef0123456789abcdef01234567";
        ti["creation_date"] = int64_t(1699999000);
        ti["comment"] = "unit comment";
        ti["creator"] = "unit creator";
        ti["webseeds_sending"] = int64_t(0);
        Json tr = Json::object();
        tr["url"] = "udp://tracker.example:6969/announce";
        tr["tier"] = int64_t(0);
        Json trs = Json::array();
        trs.push_back(tr);
        ti["trackers"] = trs;
        return ti;
    };
    deps.add_tracker = [](int64_t, const std::string&) { return true; };

    auto tr_call = [&](const Json& body) -> Json {
        HttpRequest req;
        req.method = "POST";
        req.path = "/transmission/rpc";
        req.raw_body = body.dump();
        req.http_authed = true;
        HttpResponse resp = handle_transmission_rpc(req, deps);
        assert(resp.status_code == 200);
        return Json::parse(resp.body);
    };

    // session-get contains all Tremotesf ServerSettings fields & valid alt-speed-time-day
    Json sg = tr_call(Json::parse(R"({"method":"session-get"})"));
    const Json& sga = sg.get("arguments");
    assert(sga.get("rename-partial-files").is_bool());
    assert(sga.get("peer-limit-per-torrent").is_int());
    assert(sga.get("peer-limit-global").is_int());
    assert(sga.get("queue-stalled-enabled").is_bool());
    assert(sga.get("queue-stalled-minutes").is_int());
    assert(sga.get("alt-speed-time-enabled").is_bool());
    assert(sga.get("alt-speed-time-begin").is_int());
    assert(sga.get("alt-speed-time-end").is_int());
    assert(sga.get("alt-speed-time-day").as_int() == 127);

    // session-get fields filter
    Json sgf = tr_call(Json::parse(R"({"method":"session-get","arguments":{"fields":["rpc-version","version"]}})"));
    assert(sgf.get("arguments").as_object().size() == 2);

    // torrent-get format=table populated
    Json tgt = tr_call(Json::parse(R"({"method":"torrent-get","arguments":{"format":"table","fields":["id","name","webseedsSendingToUs","dateCreated","comment","creator","peer-limit","desiredAvailable","trackerList","trackerStats"]}})"));
    const auto& rows = tgt.get("arguments").get("torrents").as_array();
    assert(rows.size() == 2);
    assert(rows[0].is_array() && rows[1].is_array());
    assert(rows[0].as_array().size() == 10 && rows[1].as_array().size() == 10);
    assert(rows[0].as_array()[0].as_string() == "id");
    assert(rows[1].as_array()[0].as_int() == 7);
    assert(rows[1].as_array()[2].is_int());

    // Unknown-only fields filter must return an empty object, not all fields
    Json tgu = tr_call(Json::parse(R"({"method":"torrent-get","arguments":{"fields":["nonexistent_field_xyz"]}})"));
    const auto& uarr = tgu.get("arguments").get("torrents").as_array();
    assert(uarr.size() == 1 && uarr[0].is_object() && uarr[0].as_object().empty());
    assert(rows[1].as_array()[3].as_int() == 1699999000);
    assert(rows[1].as_array()[4].as_string() == "unit comment");
    assert(rows[1].as_array()[5].as_string() == "unit creator");
    assert(rows[1].as_array()[6].as_int() == 200);
    assert(rows[1].as_array()[7].as_int() == 1500);
    assert(rows[1].as_array()[8].as_string() == "udp://tracker.example:6969/announce");
    const auto& tstats = rows[1].as_array()[9].as_array();
    assert(tstats.size() == 1);
    assert(tstats[0].get("announceState").is_int());
    assert(tstats[0].get("lastAnnounceTime").is_int());
    assert(tstats[0].get("nextAnnounceTime").is_int());

    // torrent-get format=table empty still emits header array at row 0
    store.clear();
    Json tge = tr_call(Json::parse(R"({"method":"torrent-get","arguments":{"format":"table","fields":["id","name"]}})"));
    assert(tge.get("arguments").get("torrents").as_array().size() == 1);
    assert(tge.get("arguments").get("torrents").as_array()[0].as_array().size() == 2);
    store.push_back(sample);

    // Transmission 4.1 JSON-RPC 2.0 format on /transmission/rpc
    Json j2 = tr_call(Json::parse(R"({"jsonrpc":"2.0","id":9,"method":"session_get","params":{"fields":["rpc-version"]}})"));
    assert(j2.get("jsonrpc").as_string() == "2.0");
    assert(j2.get("id").as_int() == 9);
    assert(j2.get("result").get("rpc-version").as_int() == 17);

    // aria2: system.listMethods without token, tellStatus always includes infoHash for torrents, new methods
    auto a2_call = [&](const std::string& raw) -> Json {
        HttpRequest req;
        req.method = "POST";
        req.path = "/jsonrpc";
        req.raw_body = raw;
        HttpResponse resp = handle_aria2_jsonrpc(req, deps);
        assert(resp.status_code == 200);
        return Json::parse(resp.body);
    };
    Json lm = a2_call(R"({"jsonrpc":"2.0","id":1,"method":"system.listMethods","params":[]})");
    assert(lm.get("result").as_array().size() > 10);
    Json ts = a2_call(R"({"jsonrpc":"2.0","id":2,"method":"aria2.tellStatus","params":["token:sec","0000000000000007"]})");
    assert(ts.get("result").get("infoHash").as_string() == "0123456789abcdef0123456789abcdef01234567");
    assert(ts.get("result").get("verifiedLength").as_string() == "0");
    assert(ts.get("result").get("verifyIntegrityPending").as_string() == "false");
    Json gs = a2_call(R"({"jsonrpc":"2.0","id":3,"method":"aria2.getServers","params":["token:sec","0000000000000007"]})");
    assert(gs.get("result").is_array());
    Json cp = a2_call(R"({"jsonrpc":"2.0","id":4,"method":"aria2.changePosition","params":["token:sec","0000000000000007",0,"POS_SET"]})");
    assert(cp.get("result").as_int() == 0);

    std::cout << "[PASS] remote_compat_helpers\n";
}

static void test_soulseek_helpers(const std::filesystem::path& tmp_dir) {
    // Official SLSKPROTOCOL.md MD5 test vector
    assert(md5_hex("usernamepassword") == "d51c9a7e9353746a6020f9602d452929");

    // Source classification & parsing
    assert(classify_source("slsk:synthwave") == SourceKind::Soulseek);
    assert(classify_source("slsksearch:daft punk") == SourceKind::Soulseek);
    assert(classify_source("slskalbum:discovery flac") == SourceKind::Soulseek);
    assert(classify_source("slsk://alice/Music/01.flac") == SourceKind::Soulseek);
    assert(derive_name_from_source("slsk:synthwave") == "synthwave");
    assert(derive_name_from_source("slsk://alice/Music/Track%2001.flac") == "Track 01.flac");

    auto s1 = parse_slsk_source("slsk:ambient");
    assert(s1.kind == SlskSourceSpec::Kind::Search && s1.query == "ambient");
    auto s2 = parse_slsk_source("slskalbum:Boards of Canada");
    assert(s2.kind == SlskSourceSpec::Kind::AlbumSearch && s2.query == "Boards of Canada");
    auto s3 = parse_slsk_source("slsk://alice");
    assert(s3.kind == SlskSourceSpec::Kind::UserBrowse && s3.target_user == "alice");
    auto s4 = parse_slsk_source("slsk://u:p@127.0.0.1:2242/alice/Music/01%20Song.flac");
    assert(s4.kind == SlskSourceSpec::Kind::UserFile);
    assert(s4.login_user == "u" && s4.login_pass == "p");
    assert(s4.server_host == "127.0.0.1" && s4.server_port == 2242);
    assert(s4.target_user == "alice" && s4.remote_path == "Music\\01 Song.flac");

    // Binary packing & reversed-octet IPv4
    SlskWriter w;
    w.u8(7);
    w.u16(0x1234);
    w.u32(0x89abcdefu);
    w.u64(0x0102030405060708ULL);
    w.boolean(true);
    w.str("hello");
    assert(w.ipv4("127.0.0.1"));
    const auto& b = w.bytes();
    // Last 4 bytes must be 01 00 00 7f
    assert(b[b.size() - 4] == 1 && b[b.size() - 3] == 0 && b[b.size() - 2] == 0 && b[b.size() - 1] == 127);

    SlskReader r(b);
    uint8_t vu8 = 0; uint16_t vu16 = 0; uint32_t vu32 = 0; uint64_t vu64 = 0;
    bool vb = false; std::string vs, vip;
    assert(r.u8(vu8) && vu8 == 7);
    assert(r.u16(vu16) && vu16 == 0x1234);
    assert(r.u32(vu32) && vu32 == 0x89abcdefu);
    assert(r.u64(vu64) && vu64 == 0x0102030405060708ULL);
    assert(r.boolean(vb) && vb);
    assert(r.str(vs) && vs == "hello");
    assert(r.ipv4(vip) && vip == "127.0.0.1");
    assert(r.eof());

    // SearchResponse (code 9) zlib roundtrip
    SlskSearchResponse sr;
    sr.username = "alice";
    sr.token = 42;
    sr.slots_free = true;
    sr.upload_speed = 500000;
    sr.queue_len = 0;
    SlskFileEntry fe;
    fe.path = "@@abc\\Music\\Track.flac";
    fe.size = 123456;
    fe.sample_rate = 44100;
    fe.bit_depth = 16;
    sr.results.push_back(fe);
    auto zsr = slsk_pack_search_response(sr);
    SlskSearchResponse sr2;
    assert(slsk_parse_search_response(zsr.data(), zsr.size(), sr2));
    assert(sr2.username == "alice" && sr2.token == 42 && sr2.slots_free && sr2.upload_speed == 500000);
    assert(sr2.results.size() == 1 && sr2.results[0].size == 123456 && sr2.results[0].sample_rate == 44100);

    // SharedFileListResponse (code 5) zlib roundtrip
    SlskSharedFolder sf;
    sf.folder = "@@abc\\Album";
    SlskFileEntry sfe;
    sfe.path = "01.mp3";
    sfe.size = 9000;
    sfe.bitrate = 320;
    sf.files.push_back(sfe);
    auto zsf = slsk_pack_shared_file_list({sf});
    std::vector<SlskSharedFolder> sf2;
    assert(slsk_parse_shared_file_list(zsf.data(), zsf.size(), sf2));
    assert(sf2.size() == 1 && sf2[0].folder == "@@abc\\Album" && sf2[0].files[0].bitrate == 320);

    // Multi-source grouping & ranking (free slot + speed + cached penalty)
    SlskSearchResponse r_slow = sr;
    r_slow.username = "slow_queued";
    r_slow.slots_free = false;
    r_slow.queue_len = 5;
    r_slow.upload_speed = 100000;

    SlskSearchResponse r_denied = sr;
    r_denied.username = "denied_peer";
    r_denied.slots_free = true;
    r_denied.upload_speed = 1500000;  // 3x faster than alice, but 2 cached denials must drop it below alice

    CacheDB db(tmp_dir / "slsk_cache.db");
    db.record_slsk_transfer_result("denied_peer", false, true, 0.0);
    db.record_slsk_transfer_result("denied_peer", false, true, 0.0);
    db.upsert_slsk_search_cache("search:test", R"({"kind":"soulseek","files":[]})");
    db.upsert_slsk_user_shares("alice", R"({"kind":"soulseek","files":[]})");
    assert(db.get_slsk_search_cache("search:test").has_value());
    assert(db.get_slsk_user_shares("alice").has_value());
    assert(db.get_cache_stats().get("slsk_peers").as_int(0) == 1);

    auto grouped = slsk_group_search_results({r_slow, r_denied, sr}, [&](const std::string& u) {
        return db.get_slsk_peer(u);
    });
    assert(grouped.size() == 1);
    assert(grouped[0].candidates.size() == 3);
    assert(grouped[0].candidates[0].username == "alice");  // free slot & no denials beats both!

    std::cout << "[PASS] soulseek_helpers\n";
}

static void test_disk_writer_interleaved_overlap(const std::filesystem::path& tmp_dir) {
    constexpr size_t kStreams = 16;
    constexpr size_t kStreamLen = 256 * 1024;
    constexpr size_t kChunk = 32 * 1024;
    constexpr size_t kTotal = kStreams * kStreamLen;
    std::string expected(kTotal, '\0');
    auto p = tmp_dir / "interleaved_test.bin";

    DiskWriter dw;
    std::string err;
    assert(dw.open(p, kTotal, true, err));
    for (size_t c = 0; c < kStreamLen / kChunk; ++c) {
        for (size_t s = 0; s < kStreams; ++s) {
            size_t off = s * kStreamLen + c * kChunk;
            char byte = static_cast<char>('A' + ((s + c) % 26));
            std::string chunk(kChunk, byte);
            std::memcpy(expected.data() + off, chunk.data(), kChunk);
            assert(dw.write_at(off, chunk.data(), chunk.size(), err));
        }
    }
    // Overlapping overwrite across coalesce boundary
    std::string patch(48 * 1024, '#');
    size_t patch_off = kStreamLen - 16 * 1024;
    std::memcpy(expected.data() + patch_off, patch.data(), patch.size());
    assert(dw.write_at(patch_off, patch.data(), patch.size(), err));
    assert(dw.close(err));

    std::ifstream in(p, std::ios::binary);
    std::string actual((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    assert(actual.size() == expected.size());
    assert(sha256_hex(actual) == sha256_hex(expected));
    std::cout << "[PASS] disk_writer_interleaved_overlap\n";
}

static void test_aes128_cbc_decrypt() {
    const uint8_t key[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
    const uint8_t iv[16] = {15,14,13,12,11,10,9,8,7,6,5,4,3,2,1,0};
    std::string plain = "flowingside AES-128-CBC unit test payload!";
    size_t pad = 16 - (plain.size() % 16);
    std::string padded = plain + std::string(pad, static_cast<char>(pad));
    std::string cipher(padded.size(), '\0');

    AES_KEY enc;
    AES_set_encrypt_key(key, 128, &enc);
    uint8_t iv_mut[16];
    std::memcpy(iv_mut, iv, 16);
    AES_cbc_encrypt(reinterpret_cast<const unsigned char*>(padded.data()),
                    reinterpret_cast<unsigned char*>(cipher.data()),
                    padded.size(), &enc, iv_mut, AES_ENCRYPT);

    std::string out;
    assert(aes128_cbc_decrypt_bytes(cipher, key, iv, out));
    assert(out == plain);

    // Corrupt final ciphertext block -> padding validation must fail
    std::string bad = cipher;
    bad.back() ^= 0xFF;
    assert(!aes128_cbc_decrypt_bytes(bad, key, iv, out));
    // Non-block-aligned input must fail
    assert(!aes128_cbc_decrypt_bytes("short", key, iv, out));
    std::cout << "[PASS] aes128_cbc_decrypt\n";
}

static void test_remote_api_keep_alive() {
    std::string decoded;
    bool incomplete = false;
    size_t consumed = 0;
    std::string raw_chunked = "2\r\nhi\r\n0\r\n\r\nEXTRA";
    assert(decode_http_chunked(raw_chunked, decoded, incomplete, &consumed));
    assert(decoded == "hi" && consumed == 12 && !incomplete);

    Config cfg;
    cfg.remote.enabled = true;
    cfg.remote.bind = "127.0.0.1";
    cfg.remote.port = 0;
    cfg.remote.token = "tok";
    int calls = 0;
    RemoteApi api(cfg, [&](const HttpRequest& req) {
        ++calls;
        Json j = Json::object();
        j["n"] = calls;
        j["len"] = static_cast<int64_t>(req.raw_body.size());
        return HttpResponse::json(j, 200);
    });
    assert(api.start());

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(api.port()));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    auto do_req = [&](const std::string& r) {
        assert(safe_send(fd, r.data(), r.size()) == static_cast<ssize_t>(r.size()));
        std::string resp;
        char buf[2048];
        while (true) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            assert(n > 0);
            resp.append(buf, static_cast<size_t>(n));
            if (size_t he = resp.find("\r\n\r\n"); he != std::string::npos) {
                size_t p = resp.find("Content-Length: ");
                assert(p != std::string::npos && p < he);
                size_t cl = static_cast<size_t>(std::strtoull(resp.c_str() + p + 16, nullptr, 10));
                if (resp.size() >= he + 4 + cl) return resp;
            }
        }
    };

    const std::string req1 =
        "POST /jsonrpc HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\nContent-Length: 2\r\n\r\n{}";
    std::string r1 = do_req(req1);
    assert(r1.find("Connection: keep-alive") != std::string::npos);
    assert(r1.find("\"n\":1") != std::string::npos);

    const std::string req2 =
        "POST /jsonrpc HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: 4\r\n\r\n[12]";
    std::string r2 = do_req(req2);
    assert(r2.find("Connection: close") != std::string::npos);
    assert(r2.find("\"n\":2") != std::string::npos && r2.find("\"len\":4") != std::string::npos);

    ::close(fd);
    api.stop();
    std::cout << "[PASS] remote_api_keep_alive\n";
}

static void test_cache_db_batches(const std::filesystem::path& tmp_dir) {
    CacheDB db(tmp_dir / "batch_test.db");
    std::vector<PeerRecord> peers;
    for (int i = 0; i < 20; ++i) {
        PeerRecord pr;
        pr.info_hash = "deadbeefdeadbeefdeadbeefdeadbeefdeadbeef";
        pr.ip = "198.51.100." + std::to_string(i + 1);
        pr.port = 60000 + i;
        pr.avg_speed_bps = static_cast<double>((i + 1) * 1000);
        pr.success_count = 1;
        peers.push_back(std::move(pr));
    }
    db.upsert_peers_batch(peers);
    auto got_peers = db.get_peers_for_hash("deadbeefdeadbeefdeadbeefdeadbeefdeadbeef", 50);
    assert(got_peers.size() == 20);
    assert(got_peers[0].avg_speed_bps == 20000.0);

    std::vector<SlskPeerRecord> speers;
    for (int i = 0; i < 10; ++i) {
        SlskPeerRecord sp;
        sp.username = "u" + std::to_string(i);
        sp.ip = "203.0.113." + std::to_string(i + 1);
        sp.port = 2234;
        sp.reported_bps = static_cast<double>(i * 50000);
        speers.push_back(std::move(sp));
    }
    db.upsert_slsk_peers_batch(speers);
    auto sp9 = db.get_slsk_peer("u9");
    assert(sp9.has_value() && sp9->port == 2234 && sp9->reported_bps == 450000.0);
    // Repeated prepared statement call check
    auto sp9_again = db.get_slsk_peer("u9");
    assert(sp9_again.has_value() && sp9_again->ip == "203.0.113.10");
    std::cout << "[PASS] cache_db_batches\n";
}

static void test_flat_json_and_simd_escapes() {
    // Initializer-list construction, duplicate overwrite, erase
    Json obj(JsonObject{{"a", Json(1)}, {"b", Json("two")}, {"a", Json(99)}});
    assert(obj.as_object().size() == 2);
    assert(obj.get("a").as_int() == 99);
    assert(obj.as_object_mut().erase("b") == 1);
    assert(!obj.contains("b"));
    assert(obj.as_object_mut().erase("missing") == 0);

    // SIMD escape scanning edge cases (>16 bytes, control char \x01, quotes, backslashes, newlines)
    std::string nasty = "0123456789abcdef0123456789\"quoted\"\\slash\nnewline\t\x01" "end";
    nasty.push_back('\x07');
    nasty += "tail_past_sixteen_bytes_clean";
    Json ej = Json::object();
    ej["nasty"] = nasty;
    ej["neg"] = int64_t(-9876543210123456LL);
    ej["zero"] = int64_t(0);
    ej["big"] = int64_t(123456789012345678LL);
    std::string dumped = ej.dump();
    assert(dumped.find("\\u0001") != std::string::npos);
    assert(dumped.find("\\u0007") != std::string::npos);
    Json ep = Json::parse(dumped);
    assert(ep.get("nasty").as_string() == nasty);
    assert(ep.get("neg").as_int() == -9876543210123456LL);
    assert(ep.get("zero").as_int() == 0);
    assert(ep.get("big").as_int() == 123456789012345678LL);

    // Large object (>100 keys) hitting hybrid linear->hash parser path + duplicate overwrite
    std::string big_raw = "{";
    for (int i = 0; i < 120; ++i) {
        if (i > 0) big_raw += ",";
        big_raw += "\"k" + std::to_string(i) + "\":" + std::to_string(i);
    }
    big_raw += ",\"k5\":9999,\"k110\":8888}";
    Json bp = Json::parse(big_raw);
    assert(bp.as_object().size() == 120);
    assert(bp.get("k5").as_int() == 9999);
    assert(bp.get("k110").as_int() == 8888);
    assert(bp.get("k0").as_int() == 0);
    assert(bp.get("k119").as_int() == 119);

    // Fast-float and fallback decimal precision checks
    Json fj = Json::parse(R"({"a":0.33,"b":-12345.6789,"c":1e-9,"d":12345678901234567890.5})");
    assert(std::abs(fj.get("a").as_double() - 0.33) < 1e-15);
    assert(std::abs(fj.get("b").as_double() - (-12345.6789)) < 1e-12);
    assert(std::abs(fj.get("c").as_double() - 1e-9) < 1e-24);
    assert(std::abs(fj.get("d").as_double() - 12345678901234567890.5) / 12345678901234567890.5 < 1e-14);
    std::cout << "[PASS] flat_json_and_simd_escapes\n";
}

static void test_aes128_cbc_decrypt_inplace_multi() {
    const uint8_t key[16] = {10,20,30,40,50,60,70,80,90,100,110,120,130,140,150,160};
    const uint8_t iv[16]  = {1,3,5,7,9,11,13,15,2,4,6,8,10,12,14,16};
    for (size_t plain_len : {size_t(1), size_t(16), size_t(65535), size_t(5 * 1024 * 1024 + 3)}) {
        std::string plain(plain_len, '\0');
        for (size_t i = 0; i < plain_len; ++i) plain[i] = static_cast<char>((i * 37 + 13) & 0xFF);
        size_t pad = 16 - (plain_len % 16);
        std::string padded = plain;
        padded.append(pad, static_cast<char>(pad));
        std::string cipher(padded.size(), '\0');

        AES_KEY ek;
        AES_set_encrypt_key(key, 128, &ek);
        uint8_t iv_m[16];
        std::memcpy(iv_m, iv, 16);
        AES_cbc_encrypt(reinterpret_cast<const unsigned char*>(padded.data()),
                        reinterpret_cast<unsigned char*>(cipher.data()),
                        padded.size(), &ek, iv_m, AES_ENCRYPT);

        std::string ip = cipher;
        assert(aes128_cbc_decrypt_inplace(ip, key, iv));
        assert(ip == plain);

        std::string oo;
        assert(aes128_cbc_decrypt_bytes(cipher, key, iv, oo));
        assert(oo == plain);
    }
    // Corrupt padding rejection
    std::string bad(32, 0x42);
    assert(!aes128_cbc_decrypt_inplace(bad, key, iv));
    std::cout << "[PASS] aes128_cbc_decrypt_inplace_multi\n";
}

static void test_disk_writer_pwritev_and_adaptive(const std::filesystem::path& tmp_dir) {
    // Test <=4 streams (512 KiB coalesce) and >4 streams (128 KiB adaptive flush + pwritev)
    for (int nstreams : {2, 8}) {
        auto path = tmp_dir / ("dw_adapt_" + std::to_string(nstreams) + ".bin");
        constexpr size_t kChunk = 32 * 1024;
        constexpr size_t kChunksPer = 18;  // 576 KiB per stream (forces pwritev flushes!)
        const size_t stream_sz = kChunk * kChunksPer;
        const size_t total = stream_sz * static_cast<size_t>(nstreams);
        std::vector<uint8_t> expected(total, 0);

        DiskWriter dw;
        std::string err;
        assert(dw.open(path, total, true, err));
        std::vector<uint8_t> buf(kChunk);
        for (size_t c = 0; c < kChunksPer; ++c) {
            for (int s = 0; s < nstreams; ++s) {
                uint8_t val = static_cast<uint8_t>((s * 31 + c * 7) & 0xFF);
                std::memset(buf.data(), val, kChunk);
                size_t off = static_cast<size_t>(s) * stream_sz + c * kChunk;
                std::memset(expected.data() + off, val, kChunk);
                assert(dw.write_at(off, buf.data(), kChunk, err));
            }
        }
        // Overwrite a small slice mid-stream to verify overlap flush ordering
        std::vector<uint8_t> ov(4096, 0xEE);
        size_t ov_off = 3000;
        std::memset(expected.data() + ov_off, 0xEE, ov.size());
        assert(dw.write_at(ov_off, ov.data(), ov.size(), err));
        assert(dw.close(err));

        std::ifstream in(path, std::ios::binary);
        std::vector<uint8_t> actual(total);
        in.read(reinterpret_cast<char*>(actual.data()), static_cast<std::streamsize>(total));
        assert(actual == expected);
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    std::cout << "[PASS] disk_writer_pwritev_and_adaptive\n";
}

static void test_remote_api_split_packet() {
    Config cfg;
    cfg.remote.enabled = true;
    cfg.remote.bind = "127.0.0.1";
    cfg.remote.port = 0;
    cfg.remote.token = "tok";
    RemoteApi api(cfg, [](const HttpRequest& req) {
        Json j = Json::object();
        j["body"] = req.raw_body;
        return HttpResponse::json(j, 200);
    });
    assert(api.start());

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct timeval tv {2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(api.port()));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    const std::string body = R"({"hello":"world"})";
    const std::string hdrs =
        "POST /jsonrpc HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
        "Connection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    assert(safe_send(fd, hdrs.data(), hdrs.size()) == static_cast<ssize_t>(hdrs.size()));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(safe_send(fd, body.data(), body.size()) == static_cast<ssize_t>(body.size()));

    std::string resp;
    char buf[2048];
    while (true) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    api.stop();
    assert(resp.find("200 OK") != std::string::npos);
    assert(resp.find("world") != std::string::npos);
    std::cout << "[PASS] remote_api_split_packet\n";
}

// A failed background flush must surface: the buffered bytes are gone, so close() may not report success
static void test_disk_writer_sticky_error() {
#if defined(__linux__)
    DiskWriter dw;
    std::string err;
    assert(dw.open("/dev/full", 0, false, err));
    std::string chunk(4096, 'x');
    assert(dw.write_at(0, chunk.data(), chunk.size(), err));  // only buffered so far
    assert(!dw.flush(err));
    assert(!err.empty());
    err.clear();
    assert(!dw.write_at(4096, chunk.data(), chunk.size(), err));
    err.clear();
    assert(!dw.close(err));
    assert(!err.empty());
#endif
    std::cout << "[PASS] disk_writer_sticky_error\n";
}

// Saved resume positions may only cover bytes that already reached the file
static void test_segment_checkpointer(const std::filesystem::path& tmp_dir) {
    auto out_p = tmp_dir / "ckpt.bin";
    CacheDB db(tmp_dir / "ckpt.db");
    DiskWriter dw;
    std::string err;
    assert(dw.open(out_p, 8192, true, err));
    std::string chunk(3000, 'C');
    assert(dw.write_at(0, chunk.data(), chunk.size(), err));  // sits in the coalescing buffer
    {
        SegmentCheckpointer cp(db, dw, 7);
        assert(cp.submit({{7, 0, "u", 0, 3000, 8191, "active", 0}}));
        std::vector<SegmentRecord> got;
        for (int i = 0; i < 2000 && got.empty(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            got = db.get_segments(7);
        }
        assert(got.size() == 1 && got[0].pos_byte == 3000);
        std::ifstream in(out_p, std::ios::binary);
        std::string disk(3000, '\0');
        in.read(disk.data(), 3000);
        assert(disk == chunk);
        cp.stop();
        assert(!cp.submit({}));
    }
    assert(dw.close(err));
    std::cout << "[PASS] segment_checkpointer\n";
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
    test_disk_writer_sticky_error();
    test_segment_checkpointer(tmp_dir);
    test_ytdlp_helpers(tmp_dir);
    test_remote_compat_helpers();
    test_soulseek_helpers(tmp_dir);
    test_disk_writer_interleaved_overlap(tmp_dir);
    test_aes128_cbc_decrypt();
    test_remote_api_keep_alive();
    test_cache_db_batches(tmp_dir);
    test_flat_json_and_simd_escapes();
    test_aes128_cbc_decrypt_inplace_multi();
    test_disk_writer_pwritev_and_adaptive(tmp_dir);
    test_remote_api_split_packet();

    std::filesystem::remove_all(tmp_dir, ec);
    std::cout << "ALL C++ UNIT TESTS PASSED!\n";
    return 0;
}
