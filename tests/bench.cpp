#include "cache_db.hpp"
#include "disk_writer.hpp"
#include "json.hpp"
#include "remote_api.hpp"
#include "soulseek_engine.hpp"
#include "stream_engine.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/aes.h>

using namespace fs_app;

namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

std::string build_sample_rpc_json() {
    Json root = Json::object();
    root["result"] = "success";
    Json args = Json::object();
    Json torrents = Json::array();
    for (int i = 0; i < 40; ++i) {
        Json t = Json::object();
        t["id"] = i + 1;
        t["name"] = "Example.Release.S01E" + std::to_string(i + 1) + ".1080p.WEB-DL.mkv";
        t["hashString"] = "0123456789abcdef0123456789abcdef01234567";
        t["status"] = (i % 3 == 0) ? 4 : 0;
        t["totalSize"] = int64_t(1500000000) + i * 12345678;
        t["downloadedEver"] = int64_t(500000000) + i * 654321;
        t["uploadedEver"] = int64_t(25000000);
        t["percentDone"] = 0.33 + (i % 10) * 0.05;
        t["rateDownload"] = 4500000 + i * 10000;
        t["rateUpload"] = 120000;
        t["eta"] = 240 + i;
        t["downloadDir"] = "/home/user/Downloads";
        t["errorString"] = "";
        t["isFinished"] = false;
        t["isStalled"] = false;
        t["peersConnected"] = 24 + i;
        t["peersSendingToUs"] = 12;
        t["peersGettingFromUs"] = 2;
        t["comment"] = "Fast download test payload \"quoted\" \\ path\nline2";
        torrents.push_back(std::move(t));
    }
    args["torrents"] = std::move(torrents);
    root["arguments"] = std::move(args);
    return root.dump();
}

void bench_json() {
    std::string payload = build_sample_rpc_json();
    constexpr int kIters = 1000;
    size_t total_bytes = payload.size() * kIters;

    auto t0 = Clock::now();
    size_t acc = 0;
    for (int i = 0; i < kIters; ++i) {
        Json j = Json::parse(payload);
        acc += j.get("arguments").get("torrents").as_array().size();
    }
    double parse_ms = ms_since(t0);

    Json parsed = Json::parse(payload);
    t0 = Clock::now();
    size_t dumped_bytes = 0;
    for (int i = 0; i < kIters; ++i) {
        std::string s = parsed.dump();
        dumped_bytes += s.size();
    }
    double dump_ms = ms_since(t0);

    double parse_mbs = (total_bytes / (1024.0 * 1024.0)) / (parse_ms / 1000.0);
    double dump_mbs = (dumped_bytes / (1024.0 * 1024.0)) / (dump_ms / 1000.0);
    std::printf("BENCH json_parse   : %7.2f ms | %7.1f MiB/s (bytes=%zu, acc=%zu)\n",
                parse_ms, parse_mbs, payload.size(), acc);
    std::printf("BENCH json_dump    : %7.2f ms | %7.1f MiB/s (bytes=%zu)\n",
                dump_ms, dump_mbs, dumped_bytes / kIters);
}

void bench_disk_writer(const std::filesystem::path& tmp_dir) {
    constexpr size_t kTotal = 64ULL * 1024 * 1024;
    constexpr int kStreams = 16;
    constexpr size_t kStreamSize = kTotal / kStreams;
    constexpr size_t kChunk = 32 * 1024;
    std::vector<uint8_t> buf(kChunk, 0x5A);

    // 16-stream interleaved writes
    {
        auto p = tmp_dir / "interleaved.bin";
        DiskWriter dw;
        std::string err;
        auto t0 = Clock::now();
        if (!dw.open(p, kTotal, true, err)) {
            std::cerr << "DiskWriter open failed: " << err << "\n";
            return;
        }
        size_t chunks_per_stream = kStreamSize / kChunk;
        for (size_t c = 0; c < chunks_per_stream; ++c) {
            for (int s = 0; s < kStreams; ++s) {
                uint64_t off = static_cast<uint64_t>(s) * kStreamSize + c * kChunk;
                if (!dw.write_at(off, buf.data(), kChunk, err)) {
                    std::cerr << "DiskWriter write_at failed: " << err << "\n";
                    return;
                }
            }
        }
        dw.flush(err);
        double dt = ms_since(t0);
        bool used_uring = dw.using_io_uring();
        dw.close(err);
        std::error_code ec;
        std::filesystem::remove(p, ec);
        std::printf("BENCH disk_16strm  : %7.2f ms | %7.1f MiB/s (uring=%d)\n",
                    dt, 64.0 / (dt / 1000.0), used_uring ? 1 : 0);
    }

    // Sequential 64 MiB writes
    {
        auto p = tmp_dir / "sequential.bin";
        DiskWriter dw;
        std::string err;
        auto t0 = Clock::now();
        if (!dw.open(p, kTotal, true, err)) {
            std::cerr << "DiskWriter open failed: " << err << "\n";
            return;
        }
        for (uint64_t off = 0; off < kTotal; off += kChunk) {
            if (!dw.write_at(off, buf.data(), kChunk, err)) {
                std::cerr << "DiskWriter seq write_at failed: " << err << "\n";
                return;
            }
        }
        dw.flush(err);
        double dt = ms_since(t0);
        bool used_uring = dw.using_io_uring();
        dw.close(err);
        std::error_code ec;
        std::filesystem::remove(p, ec);
        std::printf("BENCH disk_seq     : %7.2f ms | %7.1f MiB/s (uring=%d)\n",
                    dt, 64.0 / (dt / 1000.0), used_uring ? 1 : 0);
    }
}

void bench_cache_db(const std::filesystem::path& tmp_dir) {
    auto db_path = tmp_dir / "bench.db";
    std::error_code ec;
    std::filesystem::remove(db_path, ec);
    CacheDB db(db_path);

    TaskRecord t;
    t.type = "torrent";
    t.source = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567";
    t.name = "bench.torrent";
    t.location = tmp_dir.string();
    t.caller_cwd = tmp_dir.string();
    t.status = "downloading";
    t.created_at = 1700000000;
    int64_t tid = db.create_task(t);

    auto t0 = Clock::now();
    for (int i = 0; i < 1000; ++i) {
        db.update_task_progress(tid, "downloading", 100000000, uint64_t(i) * 10000, 0, 500000.0, 100);
    }
    double prog_ms = ms_since(t0);

    t0 = Clock::now();
    size_t found = 0;
    for (int i = 0; i < 2000; ++i) {
        if (db.get_task(tid).has_value()) ++found;
    }
    double get_ms = ms_since(t0);

    t0 = Clock::now();
    for (int i = 0; i < 200; ++i) {
        PeerRecord pr;
        pr.info_hash = "0123456789abcdef0123456789abcdef01234567";
        pr.ip = "198.51.100." + std::to_string(i % 250);
        pr.port = 50000 + i;
        pr.source = "dht";
        pr.client = "flowingside-bench";
        pr.avg_speed_bps = 123456.0;
        pr.success_count = 1;
        pr.last_seen = 1700000000 + i;
        db.upsert_peer(pr);
    }
    double peer_ms = ms_since(t0);

    t0 = Clock::now();
    for (int i = 0; i < 300; ++i) {
        SlskPeerRecord sp;
        sp.username = "user_" + std::to_string(i);
        sp.ip = "203.0.113." + std::to_string(i % 250);
        sp.port = 2234;
        sp.reported_bps = 500000.0;
        sp.last_seen = 1700000000 + i;
        db.upsert_slsk_peer(sp);
    }
    for (int i = 0; i < 300; ++i) {
        auto r = db.get_slsk_peer("user_" + std::to_string(i));
        if (r) ++found;
    }
    double slsk_db_ms = ms_since(t0);

    std::printf("BENCH db_prog_1k   : %7.2f ms | %7.0f ops/s\n", prog_ms, 1000.0 / (prog_ms / 1000.0));
    std::printf("BENCH db_get_2k    : %7.2f ms | %7.0f ops/s (found=%zu)\n", get_ms, 2000.0 / (get_ms / 1000.0), found);
    std::printf("BENCH db_peer_200  : %7.2f ms | %7.0f ops/s\n", peer_ms, 200.0 / (peer_ms / 1000.0));
    std::printf("BENCH db_slsk_600  : %7.2f ms | %7.0f ops/s\n", slsk_db_ms, 600.0 / (slsk_db_ms / 1000.0));
    std::filesystem::remove(db_path, ec);
}

void bench_aes128() {
    constexpr size_t kPlainSize = 32ULL * 1024 * 1024;
    const uint8_t key[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t iv[16] = {16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1};
    // PKCS#7 padded plaintext (32 MiB - 16 bytes data + 16 bytes 0x10 padding)
    std::string padded(kPlainSize, 'X');
    std::memset(padded.data() + kPlainSize - 16, 16, 16);
    std::string cipher(kPlainSize, '\0');

    AES_KEY enc_key;
    AES_set_encrypt_key(key, 128, &enc_key);
    uint8_t iv_mut[16];
    std::memcpy(iv_mut, iv, 16);
    AES_cbc_encrypt(reinterpret_cast<const unsigned char*>(padded.data()),
                    reinterpret_cast<unsigned char*>(cipher.data()),
                    kPlainSize, &enc_key, iv_mut, AES_ENCRYPT);

    std::string out;
    auto t0 = Clock::now();
    bool ok = aes128_cbc_decrypt_bytes(cipher, key, iv, out);
    double dt = ms_since(t0);
    if (!ok || out.size() != kPlainSize - 16) {
        std::cerr << "AES decrypt mismatch! ok=" << ok << " sz=" << out.size() << "\n";
        return;
    }
    std::printf("BENCH aes128_32m   : %7.2f ms | %7.1f MiB/s\n", dt, 32.0 / (dt / 1000.0));
}

void bench_slsk_wire() {
    SlskSearchResponse resp;
    resp.username = "music_seeder_42";
    resp.token = 987654;
    resp.slots_free = true;
    resp.upload_speed = 2500000;
    resp.queue_len = 0;
    for (int i = 0; i < 12; ++i) {
        SlskFileEntry f;
        f.path = "@@music\\Artist\\Album\\0" + std::to_string(i + 1) + " - Track Title.flac";
        f.size = 28000000ULL + i * 1000000;
        f.ext = "flac";
        f.bitrate = 1000;
        f.duration = 210 + i;
        f.sample_rate = 44100;
        f.bit_depth = 16;
        resp.results.push_back(std::move(f));
    }

    constexpr int kIters = 2000;
    auto t0 = Clock::now();
    size_t files_acc = 0;
    for (int i = 0; i < kIters; ++i) {
        auto packed = slsk_pack_search_response(resp);
        SlskSearchResponse parsed;
        if (slsk_parse_search_response(packed.data(), packed.size(), parsed)) {
            files_acc += parsed.results.size();
        }
    }
    double dt = ms_since(t0);
    std::printf("BENCH slsk_wire_2k : %7.2f ms | %7.0f ops/s (files=%zu)\n",
                dt, kIters / (dt / 1000.0), files_acc);
}

void bench_remote_api() {
    Config cfg;
    cfg.remote.enabled = true;
    cfg.remote.bind = "127.0.0.1";
    cfg.remote.port = 0;
    cfg.remote.token = "bench_secret";

    RemoteApi api(cfg, [](const HttpRequest&) {
        Json j = Json::object();
        j["result"] = "success";
        return HttpResponse::json(j, 200);
    });
    if (!api.start()) {
        std::cerr << "RemoteApi start failed\n";
        return;
    }
    int port = api.port();
    const std::string req_str =
        "POST /jsonrpc HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Type: application/json\r\n"
        "Connection: keep-alive\r\n"
        "Content-Length: 2\r\n\r\n{}";

    constexpr int kReqs = 300;
    auto t0 = Clock::now();
    int sock = -1;
    char buf[4096];
    int ok_cnt = 0;
    for (int i = 0; i < kReqs; ++i) {
        if (sock < 0) {
            sock = ::socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in addr {};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<uint16_t>(port));
            ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
            if (::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                ::close(sock);
                sock = -1;
                break;
            }
        }
        if (::send(sock, req_str.data(), req_str.size(), MSG_NOSIGNAL) <= 0) {
            ::close(sock);
            sock = -1;
            continue;
        }
        std::string resp;
        size_t hdr_end = std::string::npos;
        size_t clen = 0;
        bool parsed_hdr = false;
        bool closed = false;
        while (true) {
            ssize_t n = ::recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) {
                closed = true;
                break;
            }
            resp.append(buf, static_cast<size_t>(n));
            if (!parsed_hdr) {
                hdr_end = resp.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    parsed_hdr = true;
                    size_t p = resp.find("Content-Length: ");
                    if (p != std::string::npos && p < hdr_end) {
                        clen = static_cast<size_t>(std::strtoull(resp.c_str() + p + 16, nullptr, 10));
                    }
                }
            }
            if (parsed_hdr && resp.size() >= hdr_end + 4 + clen) {
                ++ok_cnt;
                break;
            }
        }
        if (closed || resp.find("Connection: close") != std::string::npos) {
            ::close(sock);
            sock = -1;
        }
    }
    if (sock >= 0) ::close(sock);
    double dt = ms_since(t0);
    api.stop();
    std::printf("BENCH http_rpc_300 : %7.2f ms | %7.0f req/s (ok=%d)\n",
                dt, ok_cnt / (dt / 1000.0), ok_cnt);
}

}  // namespace

int main() {
    auto tmp_dir = std::filesystem::current_path() / "build" / "bench_tmp";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    bench_json();
    bench_disk_writer(tmp_dir);
    bench_cache_db(tmp_dir);
    bench_aes128();
    bench_slsk_wire();
    bench_remote_api();

    std::filesystem::remove_all(tmp_dir, ec);
    return 0;
}
