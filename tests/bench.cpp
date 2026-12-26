#include "cache_db.hpp"
#include "direct_engine.hpp"
#include "disk_writer.hpp"
#include "json.hpp"
#include "remote_api.hpp"
#include "remote_compat.hpp"
#include "soulseek_engine.hpp"
#include "stream_engine.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/aes.h>

using namespace fs_app;

namespace {

using Clock = std::chrono::steady_clock;

std::atomic<bool> g_track_allocs{false};
std::atomic<uint64_t> g_alloc_count{0};
std::atomic<uint64_t> g_alloc_bytes{0};

}  // namespace

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

__attribute__((noinline)) void* operator new(size_t sz) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
        g_alloc_bytes.fetch_add(sz, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(sz ? sz : 1)) return p;
    throw std::bad_alloc();
}
__attribute__((noinline)) void* operator new[](size_t sz) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
        g_alloc_bytes.fetch_add(sz, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(sz ? sz : 1)) return p;
    throw std::bad_alloc();
}
__attribute__((noinline)) void operator delete(void* p) noexcept { std::free(p); }
__attribute__((noinline)) void operator delete[](void* p) noexcept { std::free(p); }
__attribute__((noinline)) void operator delete(void* p, size_t) noexcept { std::free(p); }
__attribute__((noinline)) void operator delete[](void* p, size_t) noexcept { std::free(p); }

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace {

struct BenchSnap {
    Clock::time_point wall{};
    struct rusage ru{};
    uint64_t alloc_cnt = 0;
    uint64_t alloc_bytes = 0;

    static BenchSnap now() {
        BenchSnap s;
        s.wall = Clock::now();
        ::getrusage(RUSAGE_SELF, &s.ru);
        s.alloc_cnt = g_alloc_count.load(std::memory_order_relaxed);
        s.alloc_bytes = g_alloc_bytes.load(std::memory_order_relaxed);
        return s;
    }

    double wall_ms(const BenchSnap& start) const {
        return std::chrono::duration<double, std::milli>(wall - start.wall).count();
    }
    double user_ms(const BenchSnap& start) const {
        return (ru.ru_utime.tv_sec - start.ru.ru_utime.tv_sec) * 1000.0 +
               (ru.ru_utime.tv_usec - start.ru.ru_utime.tv_usec) / 1000.0;
    }
    double sys_ms(const BenchSnap& start) const {
        return (ru.ru_stime.tv_sec - start.ru.ru_stime.tv_sec) * 1000.0 +
               (ru.ru_stime.tv_usec - start.ru.ru_stime.tv_usec) / 1000.0;
    }
    long minflt(const BenchSnap& start) const { return ru.ru_minflt - start.ru.ru_minflt; }
    uint64_t allocs(const BenchSnap& start) const { return alloc_cnt - start.alloc_cnt; }
    double alloc_kib(const BenchSnap& start) const { return (alloc_bytes - start.alloc_bytes) / 1024.0; }
};

void print_stat_tail(const BenchSnap& s0, const BenchSnap& s1) {
    std::printf(" | u=%.1fms s=%.1fms flt=%ld alloc=%llu(%.0fKiB)\n",
                s1.user_ms(s0), s1.sys_ms(s0), s1.minflt(s0),
                static_cast<unsigned long long>(s1.allocs(s0)), s1.alloc_kib(s0));
}

bool match_filter(std::string_view filter, std::string_view name) {
    return filter.empty() || name.find(filter) != std::string_view::npos;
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

void bench_json(std::string_view filter) {
    if (!match_filter(filter, "json")) return;
    std::string payload = build_sample_rpc_json();
    constexpr int kIters = 1000;
    size_t total_bytes = payload.size() * kIters;

    BenchSnap s0 = BenchSnap::now();
    size_t acc = 0;
    for (int i = 0; i < kIters; ++i) {
        Json j = Json::parse(payload);
        acc += j.get("arguments").get("torrents").as_array().size();
    }
    BenchSnap s1 = BenchSnap::now();
    double parse_ms = s1.wall_ms(s0);
    double parse_mbs = (total_bytes / (1024.0 * 1024.0)) / (parse_ms / 1000.0);
    std::printf("BENCH json_parse   : %7.2f ms | %7.1f MiB/s (bytes=%zu, acc=%zu)",
                parse_ms, parse_mbs, payload.size(), acc);
    print_stat_tail(s0, s1);

    Json parsed = Json::parse(payload);
    BenchSnap s2 = BenchSnap::now();
    size_t dumped_bytes = 0;
    for (int i = 0; i < kIters; ++i) {
        std::string s = parsed.dump();
        dumped_bytes += s.size();
    }
    BenchSnap s3 = BenchSnap::now();
    double dump_ms = s3.wall_ms(s2);
    double dump_mbs = (dumped_bytes / (1024.0 * 1024.0)) / (dump_ms / 1000.0);
    std::printf("BENCH json_dump    : %7.2f ms | %7.1f MiB/s (bytes=%zu)",
                dump_ms, dump_mbs, dumped_bytes / kIters);
    print_stat_tail(s2, s3);
}

void bench_disk_writer(const std::filesystem::path& tmp_dir, std::string_view filter) {
    if (!match_filter(filter, "disk")) return;
    constexpr size_t kTotal = 64ULL * 1024 * 1024;
    constexpr int kStreams = 16;
    constexpr size_t kStreamSize = kTotal / kStreams;
    constexpr size_t kChunk = 32 * 1024;
    std::vector<uint8_t> buf(kChunk, 0x5A);

    {
        auto p = tmp_dir / "interleaved.bin";
        DiskWriter dw;
        std::string err;
        BenchSnap s0 = BenchSnap::now();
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
        BenchSnap s1 = BenchSnap::now();
        double dt = s1.wall_ms(s0);
        bool used_uring = dw.using_io_uring();
        dw.close(err);
        std::error_code ec;
        std::filesystem::remove(p, ec);
        std::printf("BENCH disk_16strm  : %7.2f ms | %7.1f MiB/s (uring=%d)",
                    dt, 64.0 / (dt / 1000.0), used_uring ? 1 : 0);
        print_stat_tail(s0, s1);
    }

    {
        auto p = tmp_dir / "sequential.bin";
        DiskWriter dw;
        std::string err;
        BenchSnap s0 = BenchSnap::now();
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
        BenchSnap s1 = BenchSnap::now();
        double dt = s1.wall_ms(s0);
        bool used_uring = dw.using_io_uring();
        dw.close(err);
        std::error_code ec;
        std::filesystem::remove(p, ec);
        std::printf("BENCH disk_seq     : %7.2f ms | %7.1f MiB/s (uring=%d)",
                    dt, 64.0 / (dt / 1000.0), used_uring ? 1 : 0);
        print_stat_tail(s0, s1);
    }
}

void bench_cache_db(const std::filesystem::path& tmp_dir, std::string_view filter) {
    if (!match_filter(filter, "db")) return;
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

    BenchSnap s0 = BenchSnap::now();
    for (int i = 0; i < 1000; ++i) {
        db.update_task_progress(tid, "downloading", 100000000, uint64_t(i) * 10000, 0, 500000.0, 100);
    }
    BenchSnap s1 = BenchSnap::now();
    double prog_ms = s1.wall_ms(s0);
    std::printf("BENCH db_prog_1k   : %7.2f ms | %7.0f ops/s", prog_ms, 1000.0 / (prog_ms / 1000.0));
    print_stat_tail(s0, s1);

    BenchSnap s2 = BenchSnap::now();
    size_t found = 0;
    for (int i = 0; i < 2000; ++i) {
        if (db.get_task(tid).has_value()) ++found;
    }
    BenchSnap s3 = BenchSnap::now();
    double get_ms = s3.wall_ms(s2);
    std::printf("BENCH db_get_2k    : %7.2f ms | %7.0f ops/s (found=%zu)", get_ms, 2000.0 / (get_ms / 1000.0), found);
    print_stat_tail(s2, s3);

    BenchSnap s4 = BenchSnap::now();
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
    BenchSnap s5 = BenchSnap::now();
    double peer_ms = s5.wall_ms(s4);
    std::printf("BENCH db_peer_200  : %7.2f ms | %7.0f ops/s", peer_ms, 200.0 / (peer_ms / 1000.0));
    print_stat_tail(s4, s5);

    BenchSnap s6 = BenchSnap::now();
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
    BenchSnap s7 = BenchSnap::now();
    double slsk_db_ms = s7.wall_ms(s6);
    std::printf("BENCH db_slsk_600  : %7.2f ms | %7.0f ops/s", slsk_db_ms, 600.0 / (slsk_db_ms / 1000.0));
    print_stat_tail(s6, s7);
    std::filesystem::remove(db_path, ec);
}

void bench_aes128(std::string_view filter) {
    if (!match_filter(filter, "aes128")) return;
    constexpr size_t kPlainSize = 32ULL * 1024 * 1024;
    const uint8_t key[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t iv[16] = {16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1};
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
    BenchSnap s0 = BenchSnap::now();
    bool ok = aes128_cbc_decrypt_bytes(cipher, key, iv, out);
    BenchSnap s1 = BenchSnap::now();
    if (!ok || out.size() != kPlainSize - 16) {
        std::cerr << "AES decrypt mismatch! ok=" << ok << " sz=" << out.size() << "\n";
        return;
    }
    double dt = s1.wall_ms(s0);
    std::printf("BENCH aes128_32m   : %7.2f ms | %7.1f MiB/s", dt, 32.0 / (dt / 1000.0));
    print_stat_tail(s0, s1);

    std::string ip = cipher;
    BenchSnap s2 = BenchSnap::now();
    bool ok2 = aes128_cbc_decrypt_inplace(ip, key, iv);
    BenchSnap s3 = BenchSnap::now();
    if (!ok2 || ip.size() != kPlainSize - 16) {
        std::cerr << "AES in-place decrypt mismatch! ok=" << ok2 << " sz=" << ip.size() << "\n";
        return;
    }
    double dt2 = s3.wall_ms(s2);
    std::printf("BENCH aes128_32m_ip: %7.2f ms | %7.1f MiB/s", dt2, 32.0 / (dt2 / 1000.0));
    print_stat_tail(s2, s3);
}

void bench_slsk_wire(std::string_view filter) {
    if (!match_filter(filter, "slsk_wire")) return;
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
    BenchSnap s0 = BenchSnap::now();
    size_t files_acc = 0;
    for (int i = 0; i < kIters; ++i) {
        auto packed = slsk_pack_search_response(resp);
        SlskSearchResponse parsed;
        if (slsk_parse_search_response(packed.data(), packed.size(), parsed)) {
            files_acc += parsed.results.size();
        }
    }
    BenchSnap s1 = BenchSnap::now();
    double dt = s1.wall_ms(s0);
    std::printf("BENCH slsk_wire_2k : %7.2f ms | %7.0f ops/s (files=%zu)",
                dt, kIters / (dt / 1000.0), files_acc);
    print_stat_tail(s0, s1);
}

void bench_remote_api(std::string_view filter) {
    if (!match_filter(filter, "http_rpc")) return;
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
    BenchSnap s0 = BenchSnap::now();
    int sock = -1;
    char buf[4096];
    int ok_cnt = 0;
    for (int i = 0; i < kReqs; ++i) {
        if (sock < 0) {
            sock = ::socket(AF_INET, SOCK_STREAM, 0);
            int one = 1;
            ::setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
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
    BenchSnap s1 = BenchSnap::now();
    double dt = s1.wall_ms(s0);
    api.stop();
    std::printf("BENCH http_rpc_300 : %7.2f ms | %7.0f req/s (ok=%d)",
                dt, ok_cnt / (dt / 1000.0), ok_cnt);
    print_stat_tail(s0, s1);
}

void bench_direct_dl(const std::filesystem::path& tmp_dir, std::string_view filter) {
    if (!match_filter(filter, "direct_dl")) return;
    constexpr size_t kFileSize = 64ULL * 1024 * 1024;
    static std::vector<uint8_t> payload(kFileSize, 0x3C);

    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return;
    int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(lfd, 64) != 0) {
        ::close(lfd);
        return;
    }
    socklen_t alen = sizeof(addr);
    ::getsockname(lfd, reinterpret_cast<sockaddr*>(&addr), &alen);
    int port = ntohs(addr.sin_port);

    std::atomic<bool> stop{false};
    std::vector<std::thread> srv_threads;
    std::thread acceptor([&]() {
        while (!stop.load()) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(lfd, &rfds);
            timeval tv {0, 50000};
            if (::select(lfd + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
            int cfd = ::accept(lfd, nullptr, nullptr);
            if (cfd < 0) continue;
            int snd = 4 * 1024 * 1024;
            ::setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
            int nd = 1;
            ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
            srv_threads.emplace_back([cfd]() {
                char rbuf[4096];
                while (true) {
                    std::string req;
                    size_t he = std::string::npos;
                    while ((he = req.find("\r\n\r\n")) == std::string::npos) {
                        ssize_t n = ::recv(cfd, rbuf, sizeof(rbuf), 0);
                        if (n <= 0) { ::close(cfd); return; }
                        req.append(rbuf, static_cast<size_t>(n));
                    }
                    bool is_head = req.starts_with("HEAD ");
                    size_t start = 0;
                    size_t end = kFileSize - 1;
                    bool is_range = false;
                    size_t rp = req.find("Range: bytes=");
                    if (rp != std::string::npos && rp < he) {
                        is_range = true;
                        size_t dash = req.find('-', rp + 13);
                        size_t cr = req.find("\r\n", rp + 13);
                        start = static_cast<size_t>(std::strtoull(req.c_str() + rp + 13, nullptr, 10));
                        if (dash != std::string::npos && dash + 1 < cr) {
                            end = static_cast<size_t>(std::strtoull(req.c_str() + dash + 1, nullptr, 10));
                        }
                        if (end >= kFileSize) end = kFileSize - 1;
                    }
                    size_t len = (start <= end) ? (end - start + 1) : 0;
                    char hdr[256];
                    int hl = 0;
                    if (is_range) {
                        hl = std::snprintf(hdr, sizeof(hdr),
                                           "HTTP/1.1 206 Partial Content\r\n"
                                           "Accept-Ranges: bytes\r\n"
                                           "Content-Range: bytes %zu-%zu/%zu\r\n"
                                           "Content-Length: %zu\r\n"
                                           "Connection: close\r\n\r\n",
                                           start, end, kFileSize, len);
                    } else {
                        hl = std::snprintf(hdr, sizeof(hdr),
                                           "HTTP/1.1 200 OK\r\n"
                                           "Accept-Ranges: bytes\r\n"
                                           "Content-Length: %zu\r\n"
                                           "Connection: close\r\n\r\n",
                                           kFileSize);
                    }
                    if (::send(cfd, hdr, static_cast<size_t>(hl), MSG_NOSIGNAL) <= 0) break;
                    if (!is_head) {
                        size_t off = start;
                        size_t rem = len;
                        while (rem > 0) {
                            size_t chunk = std::min<size_t>(rem, 512 * 1024);
                            ssize_t w = ::send(cfd, payload.data() + off, chunk, MSG_NOSIGNAL);
                            if (w <= 0) break;
                            off += static_cast<size_t>(w);
                            rem -= static_cast<size_t>(w);
                        }
                    }
                    break;
                }
                ::close(cfd);
            });
        }
    });

    std::error_code ec;
    std::filesystem::path dl_dir = tmp_dir;
    const char* fs_label = "disk";
    {
        std::filesystem::path shm("/dev/shm/fs_bench_direct");
        std::error_code sec;
        if ((std::filesystem::exists("/dev/shm", sec) && std::filesystem::create_directories(shm, sec)) ||
            (std::filesystem::exists(shm, sec) && std::filesystem::is_directory(shm, sec))) {
            auto probe = shm / ".probe";
            if (FILE* f = std::fopen(probe.c_str(), "wb")) {
                std::fclose(f);
                std::filesystem::remove(probe, sec);
                dl_dir = shm;
                fs_label = "tmpfs";
            }
        }
    }
    auto db_path = tmp_dir / "direct_bench.db";
    std::filesystem::remove(db_path, ec);
    CacheDB db(db_path);
    DirectEngine engine(db);

    TaskRecord task;
    task.id = 1;
    task.type = "direct";
    task.source = "http://127.0.0.1:" + std::to_string(port) + "/payload64m.bin";
    task.name = "payload64m.bin";
    task.output_filename = "payload64m.bin";

    std::atomic<bool> pause{false}, cancel{false};
    std::string err;
    BenchSnap s0 = BenchSnap::now();
    bool ok = engine.download(task, dl_dir, pause, cancel, nullptr, err);
    BenchSnap s1 = BenchSnap::now();

    stop.store(true);
    acceptor.join();
    for (auto& th : srv_threads) th.join();
    ::close(lfd);
    std::filesystem::remove(dl_dir / "payload64m.bin", ec);
    if (dl_dir != tmp_dir) std::filesystem::remove_all(dl_dir, ec);
    std::filesystem::remove(db_path, ec);

    if (!ok) {
        std::cerr << "direct_dl_64m failed: " << err << "\n";
        return;
    }
    double dt = s1.wall_ms(s0);
    std::printf("BENCH direct_dl_64m: %7.2f ms | %7.1f MiB/s (fs=%s)", dt, 64.0 / (dt / 1000.0), fs_label);
    print_stat_tail(s0, s1);
}

void bench_tr_rpc_poll(std::string_view filter) {
    if (!match_filter(filter, "tr_rpc")) return;
    std::vector<TaskRecord> tasks;
    tasks.reserve(40);
    for (int i = 0; i < 40; ++i) {
        TaskRecord t;
        t.id = i + 1;
        t.type = (i % 2 == 0) ? "torrent" : "direct";
        t.name = "Release.S01E" + std::to_string(i + 1) + ".1080p.mkv";
        t.source = (i % 2 == 0) ? "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"
                                : "https://example.com/file.bin";
        t.location = "/home/user/Downloads";
        t.status = (i % 3 == 0) ? "downloading" : "paused";
        t.total_bytes = 2000000000ULL;
        t.downloaded_bytes = 500000000ULL + i * 1000000;
        t.speed_bps = 1234567.0;
        t.eta_seconds = 120 + i;
        tasks.push_back(std::move(t));
    }

    int64_t details_calls = 0;
    RemoteCompatDeps deps;
    deps.get_download_dir = []() { return std::string("/home/user/Downloads"); };
    deps.get_session_id = []() { return std::string("sess"); };
    deps.list_tasks = [&]() { return tasks; };
    deps.get_torrent_details = [&](int64_t, const std::string&) {
        ++details_calls;
        Json d = Json::object();
        d["info_hash"] = "0123456789abcdef0123456789abcdef01234567";
        d["upload_speed_bps"] = 50000.0;
        d["peers"] = 18;
        d["seeds"] = 7;
        d["files"] = Json::array();
        d["trackers"] = Json::array();
        return d;
    };

    HttpRequest req;
    req.method = "POST";
    req.path = "/transmission/rpc";
    req.raw_body =
        R"({"method":"torrent-get","arguments":{"fields":["id","name","status","percentDone","rateDownload","rateUpload","eta","totalSize","leftUntilDone"]}})";

    constexpr int kIters = 500;
    BenchSnap s0 = BenchSnap::now();
    size_t total_out = 0;
    for (int i = 0; i < kIters; ++i) {
        HttpResponse resp = handle_transmission_rpc(req, deps);
        total_out += resp.body.size();
    }
    BenchSnap s1 = BenchSnap::now();
    double dt = s1.wall_ms(s0);
    std::printf("BENCH tr_rpc_500   : %7.2f ms | %7.0f req/s (avg=%zuB, det=%lld)",
                dt, kIters / (dt / 1000.0), total_out / kIters,
                static_cast<long long>(details_calls));
    print_stat_tail(s0, s1);

    int64_t sum_calls = 0;
    int64_t det2_calls = 0;
    RemoteCompatDeps sdeps = deps;
    sdeps.get_torrent_summary = [&](int64_t) -> std::optional<TorrentSummaryInfo> {
        ++sum_calls;
        return TorrentSummaryInfo{"0123456789abcdef0123456789abcdef01234567", 50000.0, 18, 7};
    };
    sdeps.get_torrent_details = [&](int64_t, const std::string&) {
        ++det2_calls;
        return Json::object();
    };
    BenchSnap s2 = BenchSnap::now();
    size_t total_out2 = 0;
    for (int i = 0; i < kIters; ++i) {
        HttpResponse resp = handle_transmission_rpc(req, sdeps);
        total_out2 += resp.body.size();
    }
    BenchSnap s3 = BenchSnap::now();
    double dt2 = s3.wall_ms(s2);
    std::printf("BENCH tr_rpc_sum   : %7.2f ms | %7.0f req/s (avg=%zuB, sum=%lld, det=%lld)",
                dt2, kIters / (dt2 / 1000.0), total_out2 / kIters,
                static_cast<long long>(sum_calls), static_cast<long long>(det2_calls));
    print_stat_tail(s2, s3);
}

}  // namespace

int main(int argc, char** argv) {
    if (const char* a = std::getenv("FLOWINGSIDE_BENCH_ALLOC"); a && *a && std::strcmp(a, "0") != 0) {
        g_track_allocs.store(true, std::memory_order_relaxed);
    }
    std::string_view filter = (argc > 1) ? std::string_view(argv[1]) : std::string_view{};
    auto tmp_dir = std::filesystem::current_path() / "build" / "bench_tmp";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    bench_json(filter);
    bench_disk_writer(tmp_dir, filter);
    bench_cache_db(tmp_dir, filter);
    bench_aes128(filter);
    bench_slsk_wire(filter);
    bench_remote_api(filter);
    bench_direct_dl(tmp_dir, filter);
    bench_tr_rpc_poll(filter);

    std::filesystem::remove_all(tmp_dir, ec);
    return 0;
}
