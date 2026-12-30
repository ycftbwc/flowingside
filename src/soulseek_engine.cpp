#include "soulseek_engine.hpp"
#include "common.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#if defined(__linux__)
#include <sys/epoll.h>
#else
#include <poll.h>
#endif
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace fs_app {

namespace {

constexpr uint32_t kSlskMajorVersion = 177;
constexpr uint32_t kSlskMinorVersion = 130;
constexpr int64_t kCacheTtlSeconds = 600;
constexpr size_t kMaxFrameBytes = 64ULL * 1024 * 1024;

// Server message codes
constexpr uint32_t kSrvLogin = 1;
constexpr uint32_t kSrvSetWaitPort = 2;
constexpr uint32_t kSrvGetPeerAddress = 3;
constexpr uint32_t kSrvConnectToPeer = 18;
constexpr uint32_t kSrvFileSearch = 26;
constexpr uint32_t kSrvSetStatus = 28;
constexpr uint32_t kSrvPing = 32;
constexpr uint32_t kSrvSharedFoldersFiles = 35;
constexpr uint32_t kSrvRelogged = 41;
constexpr uint32_t kSrvHaveNoParent = 71;
constexpr uint32_t kSrvAcceptChildren = 100;
constexpr uint32_t kSrvCantConnectToPeer = 1001;

// Peer init codes (uint8)
constexpr uint8_t kInitPierceFirewall = 0;
constexpr uint8_t kInitPeerInit = 1;

// Peer message codes (uint32)
constexpr uint32_t kPeerSharedFileListRequest = 4;
constexpr uint32_t kPeerSharedFileListResponse = 5;
constexpr uint32_t kPeerFileSearchResponse = 9;
constexpr uint32_t kPeerUserInfoRequest = 15;
constexpr uint32_t kPeerUserInfoResponse = 16;
constexpr uint32_t kPeerTransferRequest = 40;
constexpr uint32_t kPeerTransferResponse = 41;
constexpr uint32_t kPeerQueueUpload = 43;
constexpr uint32_t kPeerPlaceInQueueResponse = 44;
constexpr uint32_t kPeerUploadFailed = 46;
constexpr uint32_t kPeerUploadDenied = 50;
constexpr uint32_t kPeerPlaceInQueueRequest = 51;

int env_int_ms(const char* name, int fallback) {
    if (const char* v = std::getenv(name); v && *v) {
        try {
            int n = std::stoi(v);
            if (n > 0) return n;
        } catch (...) {}
    }
    return fallback;
}

int connect_nonblock_ipv4(const std::string& host, int port) {
    if (host.empty() || port <= 0 || port > 65535) return -1;
    struct addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    std::string port_s = std::to_string(port);
    if (::getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) {
        return -1;
    }
    int fd = -1;
    for (auto* p = res; p; p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;
        set_nonblock_cloexec(fd);
        tune_tcp_socket(fd);
        int rc = ::connect(fd, p->ai_addr, p->ai_addrlen);
        if (rc == 0 || errno == EINPROGRESS) {
            break;
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    return fd;
}

std::string normalize_slsk_path(std::string_view p) {
    std::string out(p);
    for (char& c : out) {
        if (c == '/') c = '\\';
    }
    return out;
}

template <typename Writer>
void write_file_entry_to(Writer& w, const SlskFileEntry& f) {
    w.u8(1);
    w.str(f.path);
    w.u64(f.size);
    w.str(f.ext);
    std::pair<uint32_t, uint32_t> attrs[5];
    size_t n_attrs = 0;
    if (f.bitrate > 0) attrs[n_attrs++] = {0u, f.bitrate};
    if (f.duration > 0) attrs[n_attrs++] = {1u, f.duration};
    if (f.vbr > 0) attrs[n_attrs++] = {2u, f.vbr};
    if (f.sample_rate > 0) attrs[n_attrs++] = {4u, f.sample_rate};
    if (f.bit_depth > 0) attrs[n_attrs++] = {5u, f.bit_depth};
    w.u32(static_cast<uint32_t>(n_attrs));
    for (size_t i = 0; i < n_attrs; ++i) {
        w.u32(attrs[i].first);
        w.u32(attrs[i].second);
    }
}

struct FastByteBuf {
    uint8_t stack[4096];
    std::vector<uint8_t> spill;
    uint8_t* base = stack;
    uint8_t* cur = stack;
    uint8_t* end = stack + sizeof(stack);

    __attribute__((noinline)) void grow(size_t need) {
        size_t used = static_cast<size_t>(cur - base);
        size_t new_cap = std::max(static_cast<size_t>(end - base) * 2, used + need + 256);
        if (base == stack) {
            spill.resize(new_cap);
            if (used > 0) std::memcpy(spill.data(), stack, used);
        } else {
            spill.resize(new_cap);
        }
        base = spill.data();
        cur = base + used;
        end = base + new_cap;
    }

    void ensure(size_t need) {
        if (__builtin_expect(static_cast<size_t>(end - cur) < need, 0)) grow(need);
    }
    void u8(uint8_t v) {
        ensure(1);
        *cur++ = v;
    }
    void u32(uint32_t v) {
        ensure(4);
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(cur, &v, 4);
        } else {
            cur[0] = static_cast<uint8_t>(v & 0xFF);
            cur[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            cur[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
            cur[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
        }
        cur += 4;
    }
    void u64(uint64_t v) {
        ensure(8);
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(cur, &v, 8);
        } else {
            u32(static_cast<uint32_t>(v & 0xFFFFFFFFULL));
            u32(static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
            return;
        }
        cur += 8;
    }
    void boolean(bool v) { u8(v ? 1 : 0); }
    void str(std::string_view s) {
        u32(static_cast<uint32_t>(s.size()));
        if (!s.empty()) {
            ensure(s.size());
            std::memcpy(cur, s.data(), s.size());
            cur += s.size();
        }
    }
    const uint8_t* data() const { return base; }
    size_t size() const { return static_cast<size_t>(cur - base); }
};

bool read_file_entry(SlskReader& r, SlskFileEntry& f) {
    uint8_t code = 0;
    if (!r.u8(code) || code == 0) return false;
    if (!r.str(f.path)) return false;
    if (!r.u64(f.size)) return false;
    if (!r.str(f.ext, 64)) return false;
    uint32_t n_attrs = 0;
    if (!r.u32(n_attrs) || n_attrs > 64) return false;
    for (uint32_t i = 0; i < n_attrs; ++i) {
        uint32_t k = 0, v = 0;
        if (!r.u32(k) || !r.u32(v)) return false;
        switch (k) {
            case 0: f.bitrate = v; break;
            case 1: f.duration = v; break;
            case 2: f.vbr = v; break;
            case 4: f.sample_rate = v; break;
            case 5: f.bit_depth = v; break;
            default: break;
        }
    }
    return true;
}

std::string join_slsk_folder_file(const std::string& folder, const std::string& base) {
    if (folder.empty()) return base;
    if (folder.back() == '\\') return folder + base;
    return folder + "\\" + base;
}

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64_le(const uint8_t* p) {
    uint64_t lo = read_u32_le(p);
    uint64_t hi = read_u32_le(p + 4);
    return lo | (hi << 32);
}

void write_u32_le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

void write_u64_le(uint8_t* p, uint64_t v) {
    write_u32_le(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    write_u32_le(p + 4, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
}

Json grouped_file_to_json(const SlskGroupedFile& gf, size_t idx) {
    Json o = Json::object();
    o["index"] = static_cast<int64_t>(idx);
    o["path"] = gf.display_path;
    o["basename"] = gf.basename;
    o["size"] = static_cast<int64_t>(gf.size);
    o["quality"] = gf.quality_str;
    o["sources"] = static_cast<int64_t>(gf.candidates.size());
    if (!gf.candidates.empty()) {
        o["peer"] = gf.candidates.front().username;
        o["slots_free"] = gf.candidates.front().slots_free;
        o["queue_len"] = static_cast<int64_t>(gf.candidates.front().queue_len);
        o["upload_speed"] = static_cast<int64_t>(gf.candidates.front().upload_speed);
    }
    Json cands = Json::array();
    for (const auto& c : gf.candidates) {
        Json cj = Json::object();
        cj["username"] = c.username;
        cj["remote_path"] = c.remote_path;
        cj["size"] = static_cast<int64_t>(c.size);
        cj["slots_free"] = c.slots_free;
        cj["upload_speed"] = static_cast<int64_t>(c.upload_speed);
        cj["queue_len"] = static_cast<int64_t>(c.queue_len);
        cj["bitrate"] = static_cast<int64_t>(c.bitrate);
        cj["sample_rate"] = static_cast<int64_t>(c.sample_rate);
        cj["bit_depth"] = static_cast<int64_t>(c.bit_depth);
        cj["duration"] = static_cast<int64_t>(c.duration);
        cj["score"] = c.score;
        cands.push_back(std::move(cj));
    }
    o["candidates"] = std::move(cands);
    return o;
}

std::vector<SlskGroupedFile> json_to_grouped_files(const Json& arr) {
    std::vector<SlskGroupedFile> out;
    if (!arr.is_array()) return out;
    for (const auto& o : arr.as_array()) {
        SlskGroupedFile gf;
        gf.display_path = o.get("path").as_string();
        gf.basename = o.get("basename").as_string();
        if (gf.basename.empty()) gf.basename = slsk_basename(gf.display_path);
        gf.size = static_cast<uint64_t>(std::max<int64_t>(0, o.get("size").as_int(0)));
        gf.quality_str = o.get("quality").as_string();
        for (const auto& cj : o.get("candidates").as_array()) {
            SlskCandidate c;
            c.username = cj.get("username").as_string();
            c.remote_path = cj.get("remote_path").as_string();
            c.size = static_cast<uint64_t>(std::max<int64_t>(0, cj.get("size").as_int(0)));
            c.slots_free = cj.get("slots_free").as_bool(false);
            c.upload_speed = static_cast<uint32_t>(std::max<int64_t>(0, cj.get("upload_speed").as_int(0)));
            c.queue_len = static_cast<uint32_t>(std::max<int64_t>(0, cj.get("queue_len").as_int(0)));
            c.bitrate = static_cast<uint32_t>(std::max<int64_t>(0, cj.get("bitrate").as_int(0)));
            c.sample_rate = static_cast<uint32_t>(std::max<int64_t>(0, cj.get("sample_rate").as_int(0)));
            c.bit_depth = static_cast<uint32_t>(std::max<int64_t>(0, cj.get("bit_depth").as_int(0)));
            c.duration = static_cast<uint32_t>(std::max<int64_t>(0, cj.get("duration").as_int(0)));
            c.score = cj.get("score").as_double(0.0);
            if (!c.username.empty() && !c.remote_path.empty()) {
                gf.candidates.push_back(std::move(c));
            }
        }
        out.push_back(std::move(gf));
    }
    return out;
}

std::string build_empty_share_list_msg() {
    SlskWriter raw;
    raw.u32(0);  // public folders
    raw.u32(0);  // unknown
    raw.u32(0);  // private folders
    std::vector<uint8_t> z;
    slsk_zlib_compress(raw.bytes(), z);
    auto framed = slsk_pack_peer_msg(kPeerSharedFileListResponse, z);
    return std::string(reinterpret_cast<const char*>(framed.data()), framed.size());
}

}  // namespace

// =========================================================================
// SlskWriter / SlskReader
// =========================================================================

void SlskWriter::u8(uint8_t v) { buf_.push_back(v); }

void SlskWriter::u16(uint16_t v) {
    buf_.push_back(static_cast<uint8_t>(v & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void SlskWriter::u32(uint32_t v) {
    buf_.push_back(static_cast<uint8_t>(v & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    buf_.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void SlskWriter::i32(int32_t v) { u32(static_cast<uint32_t>(v)); }

void SlskWriter::u64(uint64_t v) {
    u32(static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    u32(static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
}

void SlskWriter::boolean(bool v) { u8(v ? 1 : 0); }

void SlskWriter::str(std::string_view s) {
    u32(static_cast<uint32_t>(s.size()));
    raw(s.data(), s.size());
}

void SlskWriter::raw(const void* data, size_t len) {
    if (len == 0) return;
    const auto* p = static_cast<const uint8_t*>(data);
    buf_.insert(buf_.end(), p, p + len);
}

void SlskWriter::raw(const std::vector<uint8_t>& bytes) {
    raw(bytes.data(), bytes.size());
}

bool SlskWriter::ipv4(std::string_view dotted) {
    std::string s(dotted);
    struct in_addr addr {};
    if (::inet_pton(AF_INET, s.c_str(), &addr) != 1) return false;
    const auto* oct = reinterpret_cast<const uint8_t*>(&addr.s_addr);
    // Reversed octet order on wire: d, c, b, a
    buf_.push_back(oct[3]);
    buf_.push_back(oct[2]);
    buf_.push_back(oct[1]);
    buf_.push_back(oct[0]);
    return true;
}

bool SlskReader::u8(uint8_t& out) {
    if (remaining() < 1) return false;
    out = data_[pos_++];
    return true;
}

bool SlskReader::u16(uint16_t& out) {
    if (remaining() < 2) return false;
    out = static_cast<uint16_t>(data_[pos_]) | (static_cast<uint16_t>(data_[pos_ + 1]) << 8);
    pos_ += 2;
    return true;
}

bool SlskReader::u32(uint32_t& out) {
    if (remaining() < 4) return false;
    out = read_u32_le(data_ + pos_);
    pos_ += 4;
    return true;
}

bool SlskReader::i32(int32_t& out) {
    uint32_t u = 0;
    if (!u32(u)) return false;
    out = static_cast<int32_t>(u);
    return true;
}

bool SlskReader::u64(uint64_t& out) {
    if (remaining() < 8) return false;
    out = read_u64_le(data_ + pos_);
    pos_ += 8;
    return true;
}

bool SlskReader::boolean(bool& out) {
    uint8_t v = 0;
    if (!u8(v)) return false;
    out = (v != 0);
    return true;
}

bool SlskReader::str(std::string& out, size_t max_len) {
    uint32_t len = 0;
    if (!u32(len) || len > max_len || remaining() < len) return false;
    out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
    pos_ += len;
    return true;
}

bool SlskReader::ipv4(std::string& out) {
    if (remaining() < 4) return false;
    // Wire bytes are reversed octet order: b0=d, b1=c, b2=b, b3=a -> a.b.c.d
    char buf[16];
    char* p = buf;
    for (int i = 3; i >= 0; --i) {
        if (i != 3) *p++ = '.';
        auto [np, ec] = std::to_chars(p, buf + sizeof(buf), static_cast<unsigned>(data_[pos_ + i]));
        if (ec != std::errc{}) return false;
        p = np;
    }
    pos_ += 4;
    out.assign(buf, static_cast<size_t>(p - buf));
    return true;
}

bool SlskReader::skip(size_t n) {
    if (remaining() < n) return false;
    pos_ += n;
    return true;
}

std::vector<uint8_t> slsk_pack_server_msg(uint32_t code, const std::vector<uint8_t>& payload) {
    SlskWriter w;
    w.u32(static_cast<uint32_t>(4 + payload.size()));
    w.u32(code);
    w.raw(payload);
    return w.take();
}

std::vector<uint8_t> slsk_pack_peer_init_msg(uint8_t code, const std::vector<uint8_t>& payload) {
    SlskWriter w;
    w.u32(static_cast<uint32_t>(1 + payload.size()));
    w.u8(code);
    w.raw(payload);
    return w.take();
}

std::vector<uint8_t> slsk_pack_peer_msg(uint32_t code, const std::vector<uint8_t>& payload) {
    return slsk_pack_server_msg(code, payload);
}

namespace {
struct ZDeflateGuard {
    z_stream zs {};
    bool ok = false;
    ZDeflateGuard() {
        ok = (::deflateInit2(&zs, Z_BEST_SPEED, Z_DEFLATED, 15, 4, Z_DEFAULT_STRATEGY) == Z_OK);
    }
    ~ZDeflateGuard() {
        if (ok) ::deflateEnd(&zs);
    }
};

struct ZInflateGuard {
    z_stream zs {};
    bool ok = false;
    ZInflateGuard() {
        ok = (::inflateInit(&zs) == Z_OK);
    }
    ~ZInflateGuard() {
        if (ok) ::inflateEnd(&zs);
    }
};

bool slsk_zlib_decompress_view(const uint8_t* in, size_t in_len,
                               uint8_t* stack_buf, size_t stack_cap,
                               std::vector<uint8_t>& spill,
                               const uint8_t*& out_ptr, size_t& out_len,
                               size_t max_out = 64ULL * 1024 * 1024) {
    out_ptr = nullptr;
    out_len = 0;
    if (!in || in_len == 0) return false;
    thread_local ZInflateGuard guard;
    if (!guard.ok) return false;
    z_stream& zs = guard.zs;
    if (::inflateReset(&zs) != Z_OK) return false;

    zs.next_in = const_cast<Bytef*>(in);
    zs.avail_in = static_cast<uInt>(in_len);
    zs.next_out = stack_buf;
    zs.avail_out = static_cast<uInt>(stack_cap);

    int rc = ::inflate(&zs, Z_NO_FLUSH);
    if (rc == Z_STREAM_END) {
        out_ptr = stack_buf;
        out_len = zs.total_out;
        return true;
    }
    if (rc != Z_OK && !(rc == Z_BUF_ERROR && zs.avail_out == 0)) return false;

    // Spill into dynamic buffer preserving already-inflated prefix
    size_t produced = zs.total_out;
    size_t cap = std::min<size_t>(std::max<size_t>(stack_cap * 2, in_len * 3), max_out);
    if (cap <= produced) return false;
    spill.resize(cap);
    std::memcpy(spill.data(), stack_buf, produced);

    rc = Z_OK;
    while (rc == Z_OK) {
        if (zs.total_out >= spill.size()) {
            if (spill.size() >= max_out) {
                spill.clear();
                return false;
            }
            size_t new_cap = std::min<size_t>(spill.size() * 2, max_out);
            spill.resize(new_cap);
        }
        zs.next_out = spill.data() + zs.total_out;
        zs.avail_out = static_cast<uInt>(spill.size() - zs.total_out);
        rc = ::inflate(&zs, Z_NO_FLUSH);
        if (rc == Z_BUF_ERROR && zs.avail_out == 0) {
            rc = Z_OK;
        }
    }
    if (rc != Z_STREAM_END) {
        spill.clear();
        return false;
    }
    out_ptr = spill.data();
    out_len = zs.total_out;
    return true;
}
bool slsk_zlib_compress_raw(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out) {
    thread_local ZDeflateGuard guard;
    if (!guard.ok) return false;
    z_stream& zs = guard.zs;
    if (::deflateReset(&zs) != Z_OK) return false;
    uLong bound = ::deflateBound(&zs, static_cast<uLong>(in_len));
    zs.next_in = const_cast<Bytef*>(in);
    zs.avail_in = static_cast<uInt>(in_len);
    if (bound <= 16384) {
        uint8_t stack_buf[16384];
        zs.next_out = stack_buf;
        zs.avail_out = static_cast<uInt>(sizeof(stack_buf));
        int rc = ::deflate(&zs, Z_FINISH);
        if (rc != Z_STREAM_END) {
            out.clear();
            return false;
        }
        out.assign(stack_buf, stack_buf + zs.total_out);
        return true;
    }
    out.resize(bound);
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    int rc = ::deflate(&zs, Z_FINISH);
    if (rc != Z_STREAM_END) {
        out.clear();
        return false;
    }
    out.resize(zs.total_out);
    return true;
}
}  // namespace

bool slsk_zlib_compress(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    return slsk_zlib_compress_raw(in.data(), in.size(), out);
}

bool slsk_zlib_decompress(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out, size_t max_out) {
    out.clear();
    if (!in || in_len == 0) return false;
    thread_local ZInflateGuard guard;
    if (!guard.ok) return false;
    z_stream& zs = guard.zs;
    if (::inflateReset(&zs) != Z_OK) return false;

    size_t cap = std::min<size_t>(std::max<size_t>(in_len * 3, 4096), max_out);
    out.resize(cap);
    zs.next_in = const_cast<Bytef*>(in);
    zs.avail_in = static_cast<uInt>(in_len);

    int rc = Z_OK;
    while (rc == Z_OK) {
        if (zs.total_out >= out.size()) {
            if (out.size() >= max_out) {
                out.clear();
                return false;
            }
            size_t new_cap = std::min<size_t>(out.size() * 2, max_out);
            out.resize(new_cap);
        }
        zs.next_out = out.data() + zs.total_out;
        zs.avail_out = static_cast<uInt>(out.size() - zs.total_out);
        rc = ::inflate(&zs, Z_NO_FLUSH);
        if (rc == Z_BUF_ERROR && zs.avail_out == 0) {
            rc = Z_OK;
        }
    }
    if (rc != Z_STREAM_END) {
        out.clear();
        return false;
    }
    out.resize(zs.total_out);
    return true;
}

// =========================================================================
// Protocol message parsers & packers
// =========================================================================

bool slsk_parse_search_response(const uint8_t* payload, size_t len, SlskSearchResponse& out) {
    out = SlskSearchResponse{};
    uint8_t stack_raw[16384];
    thread_local std::vector<uint8_t> tls_spill;
    const uint8_t* raw_ptr = nullptr;
    size_t raw_len = 0;
    if (!slsk_zlib_decompress_view(payload, len, stack_raw, sizeof(stack_raw), tls_spill, raw_ptr, raw_len)) {
        return false;
    }
    SlskReader r(raw_ptr, raw_len);
    if (!r.str(out.username, 128)) return false;
    if (!r.u32(out.token)) return false;
    uint32_t n_results = 0;
    if (!r.u32(n_results) || n_results > 100000) return false;
    out.results.reserve(std::min<uint32_t>(n_results, 1024));
    for (uint32_t i = 0; i < n_results; ++i) {
        SlskFileEntry f;
        if (!read_file_entry(r, f)) return false;
        out.results.push_back(std::move(f));
    }
    if (!r.boolean(out.slots_free)) return false;
    if (!r.u32(out.upload_speed)) return false;
    if (!r.u32(out.queue_len)) return false;
    if (tls_spill.capacity() > 1024 * 1024) {
        std::vector<uint8_t>().swap(tls_spill);
    }
    // Optional trailing fields: unknown uint32 + locked results (we skip safely)
    return true;
}

std::vector<uint8_t> slsk_pack_search_response(const SlskSearchResponse& resp) {
    FastByteBuf w;
    w.str(resp.username);
    w.u32(resp.token);
    w.u32(static_cast<uint32_t>(resp.results.size()));
    for (const auto& f : resp.results) write_file_entry_to(w, f);
    w.boolean(resp.slots_free);
    w.u32(resp.upload_speed);
    w.u32(resp.queue_len);
    w.u32(0);  // unknown
    w.u32(0);  // locked results count
    std::vector<uint8_t> z;
    slsk_zlib_compress_raw(w.data(), w.size(), z);
    return z;
}

bool slsk_parse_shared_file_list(const uint8_t* payload, size_t len, std::vector<SlskSharedFolder>& out) {
    out.clear();
    uint8_t stack_raw[16384];
    thread_local std::vector<uint8_t> tls_spill;
    const uint8_t* raw_ptr = nullptr;
    size_t raw_len = 0;
    if (!slsk_zlib_decompress_view(payload, len, stack_raw, sizeof(stack_raw), tls_spill, raw_ptr, raw_len)) {
        return false;
    }
    SlskReader r(raw_ptr, raw_len);
    uint32_t n_folders = 0;
    if (!r.u32(n_folders) || n_folders > 100000) return false;
    out.reserve(std::min<uint32_t>(n_folders, 256));
    for (uint32_t i = 0; i < n_folders; ++i) {
        SlskSharedFolder sf;
        if (!r.str(sf.folder)) return false;
        uint32_t n_files = 0;
        if (!r.u32(n_files) || n_files > 500000) return false;
        sf.files.reserve(std::min<uint32_t>(n_files, 256));
        for (uint32_t j = 0; j < n_files; ++j) {
            SlskFileEntry f;
            if (!read_file_entry(r, f)) return false;
            sf.files.push_back(std::move(f));
        }
        out.push_back(std::move(sf));
    }
    if (tls_spill.capacity() > 1024 * 1024) {
        std::vector<uint8_t>().swap(tls_spill);
    }
    return true;
}

std::vector<uint8_t> slsk_pack_shared_file_list(const std::vector<SlskSharedFolder>& folders) {
    FastByteBuf w;
    w.u32(static_cast<uint32_t>(folders.size()));
    for (const auto& sf : folders) {
        w.str(sf.folder);
        w.u32(static_cast<uint32_t>(sf.files.size()));
        for (const auto& f : sf.files) write_file_entry_to(w, f);
    }
    w.u32(0);  // unknown
    w.u32(0);  // private folders
    std::vector<uint8_t> z;
    slsk_zlib_compress_raw(w.data(), w.size(), z);
    return z;
}

// =========================================================================
// Source parsing & formatting
// =========================================================================

bool slsk_parse_host_port(std::string_view hp, std::string& host, int& port) {
    std::string s = trim(hp);
    if (s.empty()) return false;
    size_t colon = s.rfind(':');
    if (colon == std::string::npos) {
        host = s;
        port = 2242;
        return true;
    }
    host = trim(s.substr(0, colon));
    try {
        port = std::stoi(trim(s.substr(colon + 1)));
    } catch (...) {
        return false;
    }
    return !host.empty() && port > 0 && port <= 65535;
}

SlskSourceSpec parse_slsk_source(std::string_view source) {
    SlskSourceSpec spec;
    std::string s = trim(source);
    if (starts_with_icase(s, "slsksearch:")) {
        spec.query = trim(s.substr(11));
        if (!spec.query.empty()) spec.kind = SlskSourceSpec::Kind::Search;
        return spec;
    }
    if (starts_with_icase(s, "slskalbum:")) {
        spec.query = trim(s.substr(10));
        if (!spec.query.empty()) spec.kind = SlskSourceSpec::Kind::AlbumSearch;
        return spec;
    }
    if (starts_with_icase(s, "slsk:") && !starts_with_icase(s, "slsk://")) {
        spec.query = trim(s.substr(5));
        if (!spec.query.empty()) spec.kind = SlskSourceSpec::Kind::Search;
        return spec;
    }
    if (!starts_with_icase(s, "slsk://")) return spec;

    std::string rest = s.substr(7);
    // Optional inline auth@host:port/ prefix (for private/test servers)
    size_t first_slash = rest.find('/');
    std::string authority = (first_slash == std::string::npos) ? rest : rest.substr(0, first_slash);
    if (size_t at = authority.rfind('@'); at != std::string::npos) {
        std::string userinfo = authority.substr(0, at);
        std::string hostport = authority.substr(at + 1);
        size_t colon = userinfo.find(':');
        if (colon != std::string::npos) {
            spec.login_user = url_decode(userinfo.substr(0, colon));
            spec.login_pass = url_decode(userinfo.substr(colon + 1));
        } else {
            spec.login_user = url_decode(userinfo);
        }
        slsk_parse_host_port(hostport, spec.server_host, spec.server_port);
        rest = (first_slash == std::string::npos) ? "" : rest.substr(first_slash + 1);
    }

    if (rest.empty()) return spec;
    if (starts_with_icase(rest, "search/")) {
        spec.query = trim(url_decode(rest.substr(7)));
        if (!spec.query.empty()) spec.kind = SlskSourceSpec::Kind::Search;
        return spec;
    }
    if (starts_with_icase(rest, "album/")) {
        spec.query = trim(url_decode(rest.substr(6)));
        if (!spec.query.empty()) spec.kind = SlskSourceSpec::Kind::AlbumSearch;
        return spec;
    }

    size_t path_slash = rest.find('/');
    if (path_slash == std::string::npos) {
        spec.target_user = url_decode(rest);
        if (!spec.target_user.empty()) spec.kind = SlskSourceSpec::Kind::UserBrowse;
        return spec;
    }

    spec.target_user = url_decode(rest.substr(0, path_slash));
    std::string rpath = rest.substr(path_slash + 1);
    if (spec.target_user.empty()) return spec;
    bool ends_with_sep = (!rpath.empty() && (rpath.back() == '/' || rpath.back() == '\\'));
    rpath = url_decode(rpath);
    if (rpath.empty() || ends_with_sep) {
        spec.kind = SlskSourceSpec::Kind::UserBrowse;
        spec.remote_path = normalize_slsk_path(rpath);
        while (!spec.remote_path.empty() && spec.remote_path.back() == '\\') {
            spec.remote_path.pop_back();
        }
    } else {
        spec.kind = SlskSourceSpec::Kind::UserFile;
        spec.remote_path = normalize_slsk_path(rpath);
    }
    return spec;
}

std::string slsk_basename(std::string_view slsk_path) {
    size_t pos = slsk_path.find_last_of("\\/");
    return std::string((pos == std::string_view::npos) ? slsk_path : slsk_path.substr(pos + 1));
}

std::string slsk_dirname(std::string_view slsk_path) {
    size_t pos = slsk_path.find_last_of("\\/");
    if (pos == std::string_view::npos) return "";
    return std::string(slsk_path.substr(0, pos));
}

std::string slsk_format_quality(const SlskFileEntry& f) {
    std::string base = slsk_basename(f.path);
    std::string ext = to_lower(f.ext);
    if (ext.empty()) {
        size_t dot = base.rfind('.');
        if (dot != std::string::npos && dot + 1 < base.size()) {
            ext = to_lower(base.substr(dot + 1));
        }
    }
    std::ostringstream oss;
    if (!ext.empty()) {
        std::string up = ext;
        for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        oss << up;
    }
    if (f.sample_rate > 0 || f.bit_depth > 0) {
        if (oss.tellp() > 0) oss << " ";
        if (f.sample_rate > 0) {
            oss << (f.sample_rate / 1000.0) << "kHz";
        }
        if (f.bit_depth > 0) {
            if (f.sample_rate > 0) oss << "/";
            oss << f.bit_depth << "b";
        }
    } else if (f.bitrate > 0) {
        if (oss.tellp() > 0) oss << " ";
        oss << f.bitrate << "kbps";
        if (f.vbr) oss << " VBR";
    }
    return oss.str();
}

// =========================================================================
// Multi-source grouping & ranking
// =========================================================================

double slsk_score_candidate(const SlskCandidate& c, const std::optional<SlskPeerRecord>& cached) {
    double score = 0.0;
    if (c.slots_free) score += 1000000.0;
    score -= 50000.0 * static_cast<double>(std::min<uint32_t>(c.queue_len, 100));
    score += static_cast<double>(std::min<uint32_t>(c.upload_speed, 20000000u)) / 10.0;
    if (cached) {
        score += std::min(cached->observed_bps, 20000000.0) / 5.0;
        score += 20000.0 * static_cast<double>(std::min(cached->success_count, 20));
        score -= 80000.0 * static_cast<double>(cached->fail_count);
        score -= 250000.0 * static_cast<double>(cached->denied_count);
    }
    return score;
}

namespace {
double quality_bonus_for_group(const SlskGroupedFile& gf) {
    std::string bn = to_lower(gf.basename);
    if (bn.ends_with(".flac") || bn.ends_with(".wav") || bn.ends_with(".wv")) return 80000.0;
    if (!gf.candidates.empty() && gf.candidates.front().bitrate >= 320) return 40000.0;
    if (!gf.candidates.empty() && gf.candidates.front().bitrate >= 256) return 20000.0;
    return 0.0;
}

std::string group_key(std::string_view basename, uint64_t size) {
    return to_lower(basename) + "|" + std::to_string(size);
}
}  // namespace

std::vector<SlskGroupedFile> slsk_group_search_results(
    const std::vector<SlskSearchResponse>& responses,
    const std::function<std::optional<SlskPeerRecord>(const std::string&)>& peer_lookup) {
    std::map<std::string, SlskGroupedFile> groups;
    std::set<std::string> seen_user_path;

    for (const auto& resp : responses) {
        auto cached = peer_lookup ? peer_lookup(resp.username) : std::nullopt;
        for (const auto& f : resp.results) {
            if (f.path.empty()) continue;
            std::string up_key = to_lower(resp.username) + "|" + f.path;
            if (!seen_user_path.insert(up_key).second) continue;

            std::string base = slsk_basename(f.path);
            std::string gk = group_key(base, f.size);
            auto& gf = groups[gk];
            if (gf.basename.empty()) {
                gf.basename = base;
                gf.display_path = base;
                gf.size = f.size;
                gf.quality_str = slsk_format_quality(f);
            }
            SlskCandidate c;
            c.username = resp.username;
            c.remote_path = f.path;
            c.size = f.size;
            c.slots_free = resp.slots_free;
            c.upload_speed = resp.upload_speed;
            c.queue_len = resp.queue_len;
            c.bitrate = f.bitrate;
            c.sample_rate = f.sample_rate;
            c.bit_depth = f.bit_depth;
            c.duration = f.duration;
            c.score = slsk_score_candidate(c, cached);
            gf.candidates.push_back(std::move(c));
        }
    }

    std::vector<SlskGroupedFile> out;
    out.reserve(groups.size());
    for (auto& [_, gf] : groups) {
        std::sort(gf.candidates.begin(), gf.candidates.end(), [](const SlskCandidate& a, const SlskCandidate& b) {
            if (a.score != b.score) return a.score > b.score;
            if (a.slots_free != b.slots_free) return a.slots_free > b.slots_free;
            if (a.queue_len != b.queue_len) return a.queue_len < b.queue_len;
            return a.upload_speed > b.upload_speed;
        });
        out.push_back(std::move(gf));
    }

    std::sort(out.begin(), out.end(), [](const SlskGroupedFile& a, const SlskGroupedFile& b) {
        double sa = (a.candidates.empty() ? -1e18 : a.candidates.front().score) +
                    30000.0 * static_cast<double>(std::min<size_t>(a.candidates.size(), 10)) +
                    quality_bonus_for_group(a);
        double sb = (b.candidates.empty() ? -1e18 : b.candidates.front().score) +
                    30000.0 * static_cast<double>(std::min<size_t>(b.candidates.size(), 10)) +
                    quality_bonus_for_group(b);
        if (sa != sb) return sa > sb;
        return a.basename < b.basename;
    });
    return out;
}

std::vector<SlskGroupedFile> slsk_pick_best_album(
    const std::vector<SlskSearchResponse>& responses,
    const std::function<std::optional<SlskPeerRecord>(const std::string&)>& peer_lookup,
    std::string* out_album_name) {
    auto all_grouped = slsk_group_search_results(responses, peer_lookup);
    std::map<std::string, SlskGroupedFile*> by_key;
    for (auto& gf : all_grouped) {
        by_key[group_key(gf.basename, gf.size)] = &gf;
    }

    struct FolderInfo {
        std::string username;
        std::string folder;
        std::vector<SlskFileEntry> files;
        double peer_score = 0.0;
        size_t total_sources = 0;
    };
    std::map<std::string, FolderInfo> folders;
    for (const auto& resp : responses) {
        auto cached = peer_lookup ? peer_lookup(resp.username) : std::nullopt;
        SlskCandidate dummy;
        dummy.slots_free = resp.slots_free;
        dummy.upload_speed = resp.upload_speed;
        dummy.queue_len = resp.queue_len;
        double pscore = slsk_score_candidate(dummy, cached);
        for (const auto& f : resp.results) {
            std::string dir = slsk_dirname(f.path);
            std::string fk = to_lower(resp.username) + "|" + dir;
            auto& fi = folders[fk];
            if (fi.username.empty()) {
                fi.username = resp.username;
                fi.folder = dir;
                fi.peer_score = pscore;
            }
            fi.files.push_back(f);
            std::string gk = group_key(slsk_basename(f.path), f.size);
            if (auto it = by_key.find(gk); it != by_key.end()) {
                fi.total_sources += it->second->candidates.size();
            }
        }
    }
    if (folders.empty()) return {};

    bool has_multi = false;
    for (const auto& [_, fi] : folders) {
        if (fi.files.size() >= 2) { has_multi = true; break; }
    }

    const FolderInfo* best = nullptr;
    double best_score = -1e18;
    for (const auto& [_, fi] : folders) {
        if (has_multi && fi.files.size() < 2) continue;
        double s = 50000.0 * static_cast<double>(std::min<size_t>(fi.files.size(), 30)) +
                   fi.peer_score +
                   10000.0 * static_cast<double>(std::min<size_t>(fi.total_sources, 40));
        if (!best || s > best_score) {
            best = &fi;
            best_score = s;
        }
    }
    if (!best) return {};

    if (out_album_name) {
        std::string name = slsk_basename(best->folder);
        *out_album_name = name.empty() ? "soulseek_album" : sanitize_name(name);
    }

    std::vector<SlskGroupedFile> result;
    std::set<std::string> seen_base;
    for (const auto& f : best->files) {
        std::string base = slsk_basename(f.path);
        std::string gk = group_key(base, f.size);
        if (!seen_base.insert(gk).second) continue;
        SlskGroupedFile gf;
        if (auto it = by_key.find(gk); it != by_key.end()) {
            gf = *it->second;
            gf.display_path = base;
        } else {
            gf.basename = base;
            gf.display_path = base;
            gf.size = f.size;
            gf.quality_str = slsk_format_quality(f);
            SlskCandidate c;
            c.username = best->username;
            c.remote_path = f.path;
            c.size = f.size;
            gf.candidates.push_back(std::move(c));
        }
        result.push_back(std::move(gf));
    }
    std::sort(result.begin(), result.end(), [](const SlskGroupedFile& a, const SlskGroupedFile& b) {
        return a.basename < b.basename;
    });
    return result;
}

// =========================================================================
// Soulseek Network Session (poll()-driven, POSIX/BSD portable)
// =========================================================================

namespace {

struct SlskCreds {
    std::string server_host = "server.slsknet.org";
    int server_port = 2242;
    std::string username;
    std::string password;
    int listen_port = 0;

    std::string key() const {
        return server_host + ":" + std::to_string(server_port) + "|" + username;
    }
};

struct SearchCollector {
    uint32_t token = 0;
    std::vector<SlskSearchResponse> responses;
    int64_t last_rx_ms = 0;
};

struct BrowseCollector {
    std::string username;
    bool done = false;
    std::vector<SlskSharedFolder> folders;
};

enum class TransferState {
    Idle,
    WaitingTransfer,
    Transferring,
    Completed,
    Failed,
    Denied,
    Cancelled
};

struct TransferSlot {
    uint64_t id = 0;
    std::string username;
    std::string remote_path;
    uint64_t expected_size = 0;
    uint64_t negotiated_size = 0;
    std::string part_path;
    std::atomic<uint64_t> bytes_received{0};
    std::atomic<int64_t> last_rx_ms{0};
    std::atomic<bool> cancelled{false};
    int64_t created_ms = 0;
    int queue_place = -1;
    bool truncate_part = false;
    TransferState state = TransferState::WaitingTransfer;
    std::string error_reason;
    int f_fd = -1;
};

struct ConnBuf {
    static constexpr size_t kWriteBufFlush = 512 * 1024;
    static constexpr size_t kInBufCompactAt = 65536;

    int fd = -1;
    enum class Role { Server, InboundUnknown, PeerP, PeerF, OutboundDirectP, OutboundPierce } role = Role::InboundUnknown;
    bool connecting = false;
    std::string peer_user;
    std::string peer_user_lower;
    uint32_t connect_token = 0;  // for PierceFireWall
    std::string in_buf;
    size_t in_off = 0;
    std::string out_buf;
    size_t out_off = 0;
    int64_t created_ms = 0;
    int64_t last_active_ms = 0;
#if defined(__linux__)
    uint32_t ep_mask = 0;
#endif

    // For PeerF
    bool f_got_token = false;
    bool f_sent_offset = false;
    uint64_t f_slot_id = 0;
    std::shared_ptr<TransferSlot> f_slot;
    int file_fd = -1;
    uint64_t f_bytes_written = 0;
    uint64_t f_target_size = 0;
    std::unique_ptr<char[]> f_write_buf;
    size_t f_write_len = 0;

    size_t in_avail() const { return in_buf.size() - in_off; }
    const char* in_data() const { return in_buf.data() + in_off; }
    void consume_in(size_t n) {
        in_off += n;
        if (in_off >= in_buf.size()) {
            in_buf.clear();
            in_off = 0;
        } else if (in_off >= kInBufCompactAt || in_off * 2 >= in_buf.size()) {
            in_buf.erase(0, in_off);
            in_off = 0;
        }
    }
};

class SlskSession {
public:
    SlskSession(CacheDB& db, SlskCreds creds)
        : db_(db), creds_(std::move(creds)) {
        stall_timeout_ms_ = env_int_ms("FLOWINGSIDE_SLSK_STALL_MS", 15000);
        connect_timeout_ms_ = env_int_ms("FLOWINGSIDE_SLSK_CONNECT_TIMEOUT_MS", 8000);
        search_total_ms_ = env_int_ms("FLOWINGSIDE_SLSK_SEARCH_MS", 3500);
        search_quiet_ms_ = env_int_ms("FLOWINGSIDE_SLSK_SEARCH_QUIET_MS", 650);
    }

    ~SlskSession() { stop(); }

    bool ensure_connected(std::string& err) {
        std::unique_lock<std::mutex> lk(mu_);
        if (logged_in_.load()) return true;
        if (!running_.load()) {
            if (::pipe(wake_pipe_) != 0) {
                err = "pipe() failed for Soulseek session";
                return false;
            }
            set_nonblock_cloexec(wake_pipe_[0]);
            set_nonblock_cloexec(wake_pipe_[1]);
            running_.store(true);
            login_failed_ = false;
            login_error_.clear();
            io_thread_ = std::thread([this] { run_loop(); });
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        cv_.wait_until(lk, deadline, [&] {
            return logged_in_.load() || login_failed_ || !running_.load();
        });
        if (logged_in_.load()) return true;
        err = login_error_.empty() ? "Timed out connecting to Soulseek server " + creds_.server_host + ":" +
                                         std::to_string(creds_.server_port)
                                   : login_error_;
        return false;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        wake();
        if (io_thread_.joinable()) io_thread_.join();
        if (wake_pipe_[0] >= 0) { ::close(wake_pipe_[0]); wake_pipe_[0] = -1; }
        if (wake_pipe_[1] >= 0) { ::close(wake_pipe_[1]); wake_pipe_[1] = -1; }
        logged_in_.store(false);
    }

    bool is_logged_in() const { return logged_in_.load(); }
    int listen_port() const { return bound_listen_port_.load(); }

    std::vector<SlskSearchResponse> search(const std::string& query,
                                           std::atomic<bool>* cancel_flag,
                                           std::string& err) {
        if (!ensure_connected(err)) return {};
        uint32_t tok = next_token();
        auto col = std::make_shared<SearchCollector>();
        col->token = tok;
        col->last_rx_ms = now_ms();
        {
            std::lock_guard<std::mutex> lk(mu_);
            searches_[tok] = col;
            SlskWriter w;
            w.u32(tok);
            w.str(query);
            queue_server_msg_locked(kSrvFileSearch, w.bytes());
        }
        wake();

        int64_t start = now_ms();
        while (running_.load()) {
            if (cancel_flag && cancel_flag->load()) break;
            int64_t now = now_ms();
            if (now - start >= search_total_ms_) break;
            std::unique_lock<std::mutex> lk(mu_);
            if (!col->responses.empty() && (now - col->last_rx_ms >= search_quiet_ms_)) {
                break;
            }
            cv_.wait_for(lk, std::chrono::milliseconds(50));
        }
        std::vector<SlskSearchResponse> out;
        {
            std::lock_guard<std::mutex> lk(mu_);
            out = std::move(col->responses);
            searches_.erase(tok);
        }
        return out;
    }

    bool browse_user(const std::string& username,
                     std::vector<SlskSharedFolder>& out_folders,
                     std::string& err) {
        if (!ensure_connected(err)) return false;
        std::string key = to_lower(username);
        auto col = std::make_shared<BrowseCollector>();
        col->username = username;
        {
            std::lock_guard<std::mutex> lk(mu_);
            browses_[key] = col;
            queue_peer_msg_locked(username, kPeerSharedFileListRequest, {});
        }
        wake();

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(connect_timeout_ms_ + 5000);
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_until(lk, deadline, [&] { return col->done || !running_.load(); });
        browses_.erase(key);
        if (!col->done) {
            err = "Timed out browsing Soulseek shares for " + username;
            return false;
        }
        out_folders = std::move(col->folders);
        return true;
    }

    // Attempt downloading one file from one candidate peer. Returns true only on full completion.
    bool download_attempt(const SlskCandidate& cand,
                          const std::string& part_path,
                          bool has_backup_peer,
                          std::atomic<bool>& pause_flag,
                          std::atomic<bool>& cancel_flag,
                          const std::function<void(uint64_t bytes_now, double speed_bps)>& on_tick,
                          bool& out_denied,
                          std::string& out_err) {
        out_denied = false;
        out_err.clear();
        if (!ensure_connected(out_err)) return false;

        int queue_timeout_ms = env_int_ms("FLOWINGSIDE_SLSK_QUEUE_TIMEOUT_MS", has_backup_peer ? 10000 : 120000);
        uint64_t slot_id = next_slot_id();
        auto slot = std::make_shared<TransferSlot>();
        slot->id = slot_id;
        slot->username = cand.username;
        slot->remote_path = cand.remote_path;
        slot->expected_size = cand.size;
        slot->part_path = part_path;
        slot->created_ms = now_ms();
        slot->last_rx_ms.store(slot->created_ms);

        // Pre-seed bytes_received from existing .part file
        std::error_code ec;
        if (std::filesystem::exists(part_path, ec)) {
            slot->bytes_received.store(static_cast<uint64_t>(std::filesystem::file_size(part_path, ec)));
        }
        uint64_t start_bytes = slot->bytes_received.load();

        {
            std::lock_guard<std::mutex> lk(mu_);
            slots_[slot_id] = slot;
            SlskWriter qw;
            qw.str(cand.remote_path);
            queue_peer_msg_locked(cand.username, kPeerQueueUpload, qw.bytes());
            SlskWriter pq;
            pq.str(cand.remote_path);
            queue_peer_msg_locked(cand.username, kPeerPlaceInQueueRequest, pq.bytes());
        }
        wake();

        int64_t last_sample_ms = now_ms();
        uint64_t last_sample_bytes = start_bytes;
        double speed_bps = 0.0;
        int64_t start_ms = last_sample_ms;

        while (running_.load()) {
            if (pause_flag.load() || cancel_flag.load()) {
                cancel_slot(slot_id);
                out_err = cancel_flag.load() ? "cancelled" : "paused";
                return false;
            }
            TransferState st;
            std::string er;
            int qplace = -1;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait_for(lk, std::chrono::milliseconds(60));
                st = slot->state;
                er = slot->error_reason;
                qplace = slot->queue_place;
            }
            int64_t now = now_ms();
            uint64_t cur_bytes = slot->bytes_received.load();
            if (now - last_sample_ms >= 200) {
                double dt = static_cast<double>(now - last_sample_ms) / 1000.0;
                if (dt > 0.0 && cur_bytes >= last_sample_bytes) {
                    speed_bps = static_cast<double>(cur_bytes - last_sample_bytes) / dt;
                }
                last_sample_ms = now;
                last_sample_bytes = cur_bytes;
                if (on_tick) on_tick(cur_bytes, speed_bps);
            }

            if (st == TransferState::Completed) {
                if (on_tick) on_tick(cur_bytes, speed_bps);
                double total_dt = std::max(0.001, static_cast<double>(now - start_ms) / 1000.0);
                double obs_bps = (cur_bytes > start_bytes)
                                     ? static_cast<double>(cur_bytes - start_bytes) / total_dt
                                     : 0.0;
                db_.record_slsk_transfer_result(cand.username, true, false, obs_bps);
                cleanup_slot(slot_id);
                return true;
            }
            if (st == TransferState::Denied) {
                out_denied = true;
                out_err = er.empty() ? "Upload denied" : er;
                db_.record_slsk_transfer_result(cand.username, false, true, 0.0);
                cleanup_slot(slot_id);
                return false;
            }
            if (st == TransferState::Failed || st == TransferState::Cancelled) {
                out_err = er.empty() ? "Transfer failed" : er;
                db_.record_slsk_transfer_result(cand.username, false, false, 0.0);
                cleanup_slot(slot_id);
                return false;
            }
            if (st == TransferState::WaitingTransfer) {
                int64_t wait_ms = now - slot->created_ms;
                if (has_backup_peer && qplace > 0 && wait_ms >= std::min(queue_timeout_ms, 8000)) {
                    out_err = "Queued at position " + std::to_string(qplace) + "; failing over";
                    cancel_slot(slot_id);
                    return false;
                }
                if (wait_ms >= queue_timeout_ms) {
                    out_err = "Timed out waiting for peer upload slot";
                    db_.record_slsk_transfer_result(cand.username, false, false, 0.0);
                    cancel_slot(slot_id);
                    return false;
                }
            } else if (st == TransferState::Transferring) {
                if (now - slot->last_rx_ms.load() >= stall_timeout_ms_) {
                    out_err = "Transfer stalled";
                    db_.record_slsk_transfer_result(cand.username, false, false, 0.0);
                    cancel_slot(slot_id);
                    return false;
                }
            }
        }
        out_err = "Soulseek session stopped";
        cleanup_slot(slot_id);
        return false;
    }

private:
    CacheDB& db_;
    SlskCreds creds_;
    int stall_timeout_ms_ = 15000;
    int connect_timeout_ms_ = 8000;
    int search_total_ms_ = 3500;
    int search_quiet_ms_ = 650;

    std::atomic<bool> running_{false};
    std::atomic<bool> logged_in_{false};
    std::atomic<int> bound_listen_port_{0};
    std::atomic<uint32_t> token_seq_{100};
    std::atomic<uint64_t> slot_seq_{1};

    int wake_pipe_[2] = {-1, -1};
    int listen_fd_ = -1;
    int server_fd_ = -1;
    std::thread io_thread_;

    std::mutex mu_;
    std::condition_variable cv_;
    bool login_failed_ = false;
    std::string login_error_;

    std::string server_out_;
    std::map<std::string, std::deque<std::vector<uint8_t>>> pending_peer_msgs_;  // lower(user) -> msgs
    std::map<std::string, bool> peer_connecting_;  // lower(user) -> true if dial in progress
    std::map<uint32_t, std::string> pending_indirect_p_;  // token -> username
    std::map<std::string, uint32_t> user_indirect_tok_;   // lower(user) -> token
    std::map<uint32_t, std::shared_ptr<SearchCollector>> searches_;
    std::map<std::string, std::shared_ptr<BrowseCollector>> browses_;
    std::map<uint64_t, std::shared_ptr<TransferSlot>> slots_;
    std::map<uint32_t, uint64_t> pending_f_transfers_;  // transfer_token -> slot_id

    // IO-thread-only state (avoids mutex contention and per-tick allocations)
    std::unordered_map<int, ConnBuf> conns_;
    std::unordered_map<std::string, int> peer_p_by_user_;
#if defined(__linux__)
    int epfd_ = -1;
    std::vector<epoll_event> ep_events_;
#else
    std::vector<pollfd> pfds_;
#endif
    std::vector<SlskPeerRecord> pending_peer_db_;
    int64_t last_db_flush_ms_ = 0;
    bool sent_login_ = false;

    uint32_t next_token() { return token_seq_.fetch_add(1); }
    uint64_t next_slot_id() { return slot_seq_.fetch_add(1); }

    void flush_pending_peer_db() {
        if (pending_peer_db_.empty()) return;
        db_.upsert_slsk_peers_batch(pending_peer_db_);
        pending_peer_db_.clear();
        last_db_flush_ms_ = now_ms();
    }

    static bool flush_peer_f_buf(ConnBuf& c) {
        if (c.file_fd < 0 || c.f_write_len == 0 || !c.f_write_buf) return true;
        const char* p = c.f_write_buf.get();
        size_t rem = c.f_write_len;
        while (rem > 0) {
            ssize_t nw = ::write(c.file_fd, p, rem);
            if (nw <= 0) {
                if (nw < 0 && errno == EINTR) continue;
                return false;
            }
            p += nw;
            rem -= static_cast<size_t>(nw);
        }
        c.f_bytes_written += c.f_write_len;
        c.f_write_len = 0;
        return true;
    }

    void register_peer_p(const std::string& lower_user, int fd) {
        if (!lower_user.empty()) {
            peer_p_by_user_.try_emplace(lower_user, fd);
        }
    }

    int find_peer_p_fd(const std::string& lower_user) const {
        if (auto it = peer_p_by_user_.find(lower_user); it != peer_p_by_user_.end()) {
            return it->second;
        }
        return -1;
    }

    void close_conn(int fd) {
        auto it = conns_.find(fd);
        if (it == conns_.end()) return;
        ConnBuf& c = it->second;
        if (c.role == ConnBuf::Role::PeerF && c.file_fd >= 0) {
            flush_peer_f_buf(c);
            ::close(c.file_fd);
            c.file_fd = -1;
        } else if (c.file_fd >= 0) {
            ::close(c.file_fd);
            c.file_fd = -1;
        }

        if (c.role == ConnBuf::Role::Server) {
            logged_in_.store(false);
            std::lock_guard<std::mutex> lk(mu_);
            if (!login_failed_) {
                login_failed_ = true;
                if (login_error_.empty()) login_error_ = "Soulseek server closed connection";
            }
            running_.store(false);
            cv_.notify_all();
        } else if (c.role == ConnBuf::Role::PeerP || c.role == ConnBuf::Role::OutboundDirectP) {
            const std::string& lu = c.peer_user_lower;
            if (!lu.empty()) {
                if (auto pit = peer_p_by_user_.find(lu); pit != peer_p_by_user_.end() && pit->second == fd) {
                    peer_p_by_user_.erase(pit);
                    for (const auto& [ofd, oc] : conns_) {
                        if (ofd != fd && oc.role == ConnBuf::Role::PeerP &&
                            !oc.connecting && oc.peer_user_lower == lu) {
                            peer_p_by_user_[lu] = ofd;
                            break;
                        }
                    }
                }
                bool other_active = peer_p_by_user_.contains(lu);
                if (!other_active) {
                    for (const auto& [ofd, oc] : conns_) {
                        if (ofd != fd && oc.peer_user_lower == lu &&
                            (oc.role == ConnBuf::Role::OutboundDirectP ||
                             (oc.role == ConnBuf::Role::PeerP && oc.connecting))) {
                            other_active = true;
                            break;
                        }
                    }
                }
                if (!other_active) {
                    std::lock_guard<std::mutex> lk(mu_);
                    bool has_ind = false;
                    for (const auto& [_, iu] : pending_indirect_p_) {
                        if (to_lower(iu) == lu) { has_ind = true; break; }
                    }
                    if (!has_ind) peer_connecting_.erase(lu);
                }
            }
        } else if (c.role == ConnBuf::Role::PeerF && c.f_slot_id != 0) {
            std::lock_guard<std::mutex> lk(mu_);
            if (auto sit = slots_.find(c.f_slot_id); sit != slots_.end()) {
                auto& slot = sit->second;
                if (slot->state == TransferState::Transferring) {
                    uint64_t tgt = c.f_target_size > 0 ? c.f_target_size : slot->expected_size;
                    if (tgt > 0 && c.f_bytes_written >= tgt) {
                        slot->state = TransferState::Completed;
                    } else {
                        slot->state = TransferState::Failed;
                        slot->error_reason = "Connection closed before file completed";
                    }
                    cv_.notify_all();
                }
            }
        }
#if defined(__linux__)
        if (epfd_ >= 0) ::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
#endif
        ::close(fd);
        conns_.erase(it);
    }

    void start_peer_dial(const std::string& lower_user, const std::string& ip, int port) {
        if (ip.empty() || port <= 0 || find_peer_p_fd(lower_user) >= 0) return;
        for (const auto& [_, c] : conns_) {
            if (c.role == ConnBuf::Role::OutboundDirectP && c.peer_user_lower == lower_user) return;
        }
        int pfd = connect_nonblock_ipv4(ip, port);
        if (pfd < 0) return;
        ConnBuf pc;
        pc.fd = pfd;
        pc.role = ConnBuf::Role::OutboundDirectP;
        pc.connecting = true;
        pc.peer_user = lower_user;
        pc.peer_user_lower = lower_user;
        pc.created_ms = now_ms();
        pc.last_active_ms = pc.created_ms;
        SlskWriter w;
        w.str(creds_.username);
        w.str("P");
        w.u32(0);
        auto frame = slsk_pack_peer_init_msg(kInitPeerInit, w.bytes());
        pc.out_buf.append(reinterpret_cast<const char*>(frame.data()), frame.size());
        conns_[pfd] = std::move(pc);
    }

    void flush_peer_queues() {
        std::vector<std::string> need_dial;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [lu, q] : pending_peer_msgs_) {
                if (q.empty()) continue;
                int pfd = find_peer_p_fd(lu);
                if (pfd >= 0) {
                    ConnBuf& pc = conns_[pfd];
                    while (!q.empty()) {
                        auto& f = q.front();
                        pc.out_buf.append(reinterpret_cast<const char*>(f.data()), f.size());
                        q.pop_front();
                    }
                } else if (!peer_connecting_[lu]) {
                    peer_connecting_[lu] = true;
                    uint32_t tok = next_token();
                    pending_indirect_p_[tok] = lu;
                    user_indirect_tok_[lu] = tok;
                    SlskWriter cw;
                    cw.u32(tok);
                    cw.str(lu);
                    cw.str("P");
                    queue_server_msg_locked(kSrvConnectToPeer, cw.bytes());
                    SlskWriter aw;
                    aw.str(lu);
                    queue_server_msg_locked(kSrvGetPeerAddress, aw.bytes());
                    need_dial.push_back(lu);
                }
            }
        }
        for (const auto& lu : need_dial) {
            if (auto cached = db_.get_slsk_peer(lu); cached && !cached->ip.empty() && cached->port > 0) {
                start_peer_dial(lu, cached->ip, cached->port);
            }
        }
    }

    void handle_server_msg(uint32_t code, const uint8_t* payload, size_t len) {
        SlskReader r(payload, len);
        if (code == kSrvLogin) {
            bool ok = false;
            if (!r.boolean(ok)) return;
            if (ok) {
                std::string motd, my_ip, md5_pw;
                r.str(motd);
                r.ipv4(my_ip);
                r.str(md5_pw);
                std::lock_guard<std::mutex> lk(mu_);
                logged_in_.store(true);
                SlskWriter wp;
                wp.u32(static_cast<uint32_t>(bound_listen_port_.load()));
                wp.u32(0);
                wp.u32(0);
                queue_server_msg_locked(kSrvSetWaitPort, wp.bytes());
                SlskWriter sf;
                sf.u32(0);
                sf.u32(0);
                queue_server_msg_locked(kSrvSharedFoldersFiles, sf.bytes());
                SlskWriter st;
                st.i32(2);
                queue_server_msg_locked(kSrvSetStatus, st.bytes());
                SlskWriter hp;
                hp.boolean(true);
                queue_server_msg_locked(kSrvHaveNoParent, hp.bytes());
                SlskWriter ac;
                ac.boolean(false);
                queue_server_msg_locked(kSrvAcceptChildren, ac.bytes());
                cv_.notify_all();
            } else {
                std::string reason, detail;
                r.str(reason);
                if (reason == "INVALIDUSERNAME") r.str(detail);
                std::lock_guard<std::mutex> lk(mu_);
                login_failed_ = true;
                login_error_ = "Soulseek login rejected: " + reason + (detail.empty() ? "" : " (" + detail + ")");
                running_.store(false);
                cv_.notify_all();
            }
        } else if (code == kSrvGetPeerAddress) {
            std::string uname, ip;
            uint32_t port = 0;
            if (!r.str(uname) || !r.ipv4(ip) || !r.u32(port)) return;
            SlskPeerRecord rec;
            rec.username = uname;
            rec.ip = ip;
            rec.port = static_cast<int>(port);
            rec.last_seen = now_unix();
            pending_peer_db_.push_back(std::move(rec));
            if (port > 0 && ip != "0.0.0.0") {
                start_peer_dial(to_lower(uname), ip, static_cast<int>(port));
            }
        } else if (code == kSrvConnectToPeer) {
            std::string uname, ctype, ip;
            uint32_t port = 0, tok = 0;
            if (!r.str(uname) || !r.str(ctype, 16) || !r.ipv4(ip) || !r.u32(port) || !r.u32(tok)) return;
            int cfd = (port > 0 && ip != "0.0.0.0") ? connect_nonblock_ipv4(ip, static_cast<int>(port)) : -1;
            if (cfd < 0) {
                std::lock_guard<std::mutex> lk(mu_);
                SlskWriter cw;
                cw.u32(tok);
                cw.str(uname);
                queue_server_msg_locked(kSrvCantConnectToPeer, cw.bytes());
                return;
            }
            ConnBuf c;
            c.fd = cfd;
            c.role = ConnBuf::Role::OutboundPierce;
            c.connecting = true;
            c.peer_user = uname;
            c.peer_user_lower = to_lower(uname);
            c.connect_token = tok;
            c.created_ms = now_ms();
            c.last_active_ms = c.created_ms;
            SlskWriter pw;
            pw.u32(tok);
            auto frame = slsk_pack_peer_init_msg(kInitPierceFirewall, pw.bytes());
            c.out_buf.append(reinterpret_cast<const char*>(frame.data()), frame.size());
            if (ctype == "F") {
                c.role = ConnBuf::Role::PeerF;
                tune_tcp_socket(cfd, 4 * 1024 * 1024, 0);
            } else if (ctype == "P") {
                c.role = ConnBuf::Role::PeerP;
            }
            conns_[cfd] = std::move(c);
        } else if (code == kSrvCantConnectToPeer) {
            uint32_t tok = 0;
            if (!r.u32(tok)) return;
            std::string lu;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (auto it = pending_indirect_p_.find(tok); it != pending_indirect_p_.end()) {
                    lu = to_lower(it->second);
                    pending_indirect_p_.erase(it);
                    user_indirect_tok_.erase(lu);
                }
            }
            if (!lu.empty() && find_peer_p_fd(lu) < 0) {
                bool dialing = false;
                for (const auto& [_, oc] : conns_) {
                    if (oc.role == ConnBuf::Role::OutboundDirectP && oc.peer_user_lower == lu) {
                        dialing = true;
                        break;
                    }
                }
                if (!dialing) {
                    std::lock_guard<std::mutex> lk(mu_);
                    peer_connecting_.erase(lu);
                }
            }
        } else if (code == kSrvRelogged) {
            std::lock_guard<std::mutex> lk(mu_);
            login_failed_ = true;
            login_error_ = "Soulseek account logged in from another location";
            logged_in_.store(false);
            running_.store(false);
            cv_.notify_all();
        }
    }

    void handle_peer_p_msg(ConnBuf& c, uint32_t code, const uint8_t* payload, size_t len) {
        if (code == kPeerFileSearchResponse) {
            SlskSearchResponse resp;
            if (!slsk_parse_search_response(payload, len, resp)) return;
            if (resp.username.empty()) resp.username = c.peer_user;
            SlskPeerRecord rec;
            rec.username = resp.username;
            rec.reported_bps = static_cast<double>(resp.upload_speed);
            rec.last_seen = now_unix();
            pending_peer_db_.push_back(std::move(rec));
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = searches_.find(resp.token); it != searches_.end()) {
                it->second->responses.push_back(std::move(resp));
                it->second->last_rx_ms = now_ms();
                cv_.notify_all();
            }
        } else if (code == kPeerSharedFileListResponse) {
            std::vector<SlskSharedFolder> folders;
            if (!slsk_parse_shared_file_list(payload, len, folders)) return;
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = browses_.find(c.peer_user_lower); it != browses_.end()) {
                it->second->folders = std::move(folders);
                it->second->done = true;
                cv_.notify_all();
            }
        } else if (code == kPeerSharedFileListRequest) {
            c.out_buf.append(build_empty_share_list_msg());
        } else if (code == kPeerUserInfoRequest) {
            SlskWriter w;
            w.str("flowingside");
            w.boolean(false);
            w.u32(0);
            w.u32(0);
            w.boolean(false);
            w.u32(0);
            auto frame = slsk_pack_peer_msg(kPeerUserInfoResponse, w.bytes());
            c.out_buf.append(reinterpret_cast<const char*>(frame.data()), frame.size());
        } else if (code == kPeerTransferRequest) {
            SlskReader r(payload, len);
            uint32_t dir = 0, tok = 0;
            std::string filepath;
            if (!r.u32(dir) || !r.u32(tok) || !r.str(filepath)) return;
            uint64_t fsize = 0;
            if (dir == 1) r.u64(fsize);

            SlskWriter rep;
            rep.u32(tok);
            if (dir != 1) {
                rep.boolean(false);
                rep.str("File not shared.");
                auto frame = slsk_pack_peer_msg(kPeerTransferResponse, rep.bytes());
                c.out_buf.append(reinterpret_cast<const char*>(frame.data()), frame.size());
                return;
            }
            bool matched = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto& [sid, slot] : slots_) {
                    if (slot->state == TransferState::WaitingTransfer &&
                        to_lower(slot->username) == c.peer_user_lower &&
                        slot->remote_path == filepath) {
                        if (fsize > 0 && slot->expected_size > 0 && fsize != slot->expected_size) {
                            slot->truncate_part = true;
                            slot->negotiated_size = fsize;
                        } else {
                            slot->negotiated_size = (fsize > 0) ? fsize : slot->expected_size;
                        }
                        pending_f_transfers_[tok] = sid;
                        matched = true;
                        break;
                    }
                }
            }
            rep.boolean(matched);
            if (!matched) rep.str("Cancelled");
            auto frame = slsk_pack_peer_msg(kPeerTransferResponse, rep.bytes());
            c.out_buf.append(reinterpret_cast<const char*>(frame.data()), frame.size());
        } else if (code == kPeerPlaceInQueueResponse) {
            SlskReader r(payload, len);
            std::string fp;
            uint32_t place = 0;
            if (!r.str(fp) || !r.u32(place)) return;
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [_, slot] : slots_) {
                if (to_lower(slot->username) == c.peer_user_lower && slot->remote_path == fp) {
                    slot->queue_place = static_cast<int>(place);
                    cv_.notify_all();
                }
            }
        } else if (code == kPeerUploadDenied || code == kPeerUploadFailed) {
            SlskReader r(payload, len);
            std::string fp, reason = "Upload failed";
            if (!r.str(fp)) return;
            if (code == kPeerUploadDenied && !r.str(reason)) return;
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& [_, slot] : slots_) {
                if ((slot->state == TransferState::WaitingTransfer || slot->state == TransferState::Transferring) &&
                    to_lower(slot->username) == c.peer_user_lower && slot->remote_path == fp) {
                    slot->state = (code == kPeerUploadDenied) ? TransferState::Denied : TransferState::Failed;
                    slot->error_reason = reason;
                    cv_.notify_all();
                }
            }
        }
    }

    bool handle_peer_f_data(ConnBuf& c, const char* data, size_t len, int64_t tick_ms) {
        if (c.file_fd < 0 || !c.f_slot || c.f_slot->cancelled.load(std::memory_order_relaxed)) return false;
        if (len == 0) return true;

        if (data == nullptr) {
            // Bytes were recv()'d directly into c.f_write_buf[c.f_write_len..c.f_write_len+len)
            c.f_write_len += len;
        } else {
            uint64_t buffered_total = c.f_bytes_written + c.f_write_len;
            size_t to_copy = len;
            if (c.f_target_size > 0) {
                if (buffered_total >= c.f_target_size) to_copy = 0;
                else to_copy = static_cast<size_t>(std::min<uint64_t>(len, c.f_target_size - buffered_total));
            }
            size_t off = 0;
            while (off < to_copy) {
                size_t room = ConnBuf::kWriteBufFlush - c.f_write_len;
                size_t take = std::min(room, to_copy - off);
                std::memcpy(c.f_write_buf.get() + c.f_write_len, data + off, take);
                c.f_write_len += take;
                off += take;
                if (c.f_write_len >= ConnBuf::kWriteBufFlush) {
                    if (!flush_peer_f_buf(c)) return false;
                }
            }
        }

        uint64_t buffered_total = c.f_bytes_written + c.f_write_len;
        bool reached_end = (c.f_target_size > 0 && buffered_total >= c.f_target_size);
        if (c.f_write_len >= ConnBuf::kWriteBufFlush || reached_end) {
            if (!flush_peer_f_buf(c)) return false;
        }
        // Steady-state update is 100% lock-free
        c.f_slot->bytes_received.store(buffered_total, std::memory_order_release);
        c.f_slot->last_rx_ms.store(tick_ms, std::memory_order_relaxed);
        if (reached_end) {
            ::close(c.file_fd);
            c.file_fd = -1;
            std::lock_guard<std::mutex> lk(mu_);
            if (c.f_slot->state != TransferState::Cancelled) {
                c.f_slot->state = TransferState::Completed;
            }
            cv_.notify_all();
            return false;  // downloader closes F connection first per SLSKPROTOCOL.md
        }
        return true;
    }

    bool open_peer_f_slot(ConnBuf& c, uint32_t ftok) {
        std::shared_ptr<TransferSlot> slot;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = pending_f_transfers_.find(ftok); it != pending_f_transfers_.end()) {
                if (auto sit = slots_.find(it->second); sit != slots_.end()) slot = sit->second;
                pending_f_transfers_.erase(it);
            }
        }
        if (!slot || slot->state == TransferState::Cancelled) return false;

        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(slot->part_path).parent_path(), ec);
        int flags = O_CREAT | O_WRONLY | O_CLOEXEC | (slot->truncate_part ? O_TRUNC : 0);
        int ffd = ::open(slot->part_path.c_str(), flags, 0644);
        if (ffd < 0) {
            std::lock_guard<std::mutex> lk(mu_);
            slot->state = TransferState::Failed;
            slot->error_reason = "Cannot open part file for writing";
            cv_.notify_all();
            return false;
        }
        off_t off = ::lseek(ffd, 0, SEEK_END);
        uint64_t start_off = (off > 0 && !slot->truncate_part) ? static_cast<uint64_t>(off) : 0;
        c.file_fd = ffd;
        c.f_slot_id = slot->id;
        c.f_slot = slot;
        c.f_bytes_written = start_off;
        c.f_target_size = (slot->negotiated_size > 0) ? slot->negotiated_size : slot->expected_size;
        if (!c.f_write_buf) c.f_write_buf = std::make_unique<char[]>(ConnBuf::kWriteBufFlush);
        c.f_write_len = 0;
        if (c.f_target_size > 0 && start_off == 0) {
            preallocate_file(ffd, c.f_target_size, true);
        }
        tune_tcp_socket(c.fd, 4 * 1024 * 1024, 0);

        uint8_t obuf[8];
        write_u64_le(obuf, start_off);
        c.out_buf.append(reinterpret_cast<const char*>(obuf), sizeof(obuf));
        c.f_sent_offset = true;
        {
            std::lock_guard<std::mutex> lk(mu_);
            slot->bytes_received.store(start_off);
            slot->last_rx_ms.store(now_ms());
            slot->state = TransferState::Transferring;
            cv_.notify_all();
        }
        return true;
    }

    bool process_conn_input(ConnBuf& c, int64_t tick_ms) {
        if (c.role == ConnBuf::Role::PeerF) {
            if (!c.f_got_token) {
                if (c.in_avail() < 4) return true;
                uint32_t ftok = read_u32_le(reinterpret_cast<const uint8_t*>(c.in_data()));
                c.consume_in(4);
                c.f_got_token = true;
                if (!open_peer_f_slot(c, ftok)) return false;
            }
            if (c.in_avail() > 0) {
                size_t avail = c.in_avail();
                if (!handle_peer_f_data(c, c.in_data(), avail, tick_ms)) return false;
                c.consume_in(avail);
            }
            return true;
        }

        while (c.in_avail() >= 4) {
            uint32_t mlen = read_u32_le(reinterpret_cast<const uint8_t*>(c.in_data()));
            if (mlen > kMaxFrameBytes) return false;
            if (c.in_avail() < 4 + mlen) break;
            const uint8_t* body = reinterpret_cast<const uint8_t*>(c.in_data() + 4);

            if (c.role == ConnBuf::Role::Server) {
                if (mlen < 4) return false;
                handle_server_msg(read_u32_le(body), body + 4, mlen - 4);
                c.consume_in(4 + mlen);
            } else if (c.role == ConnBuf::Role::InboundUnknown) {
                if (mlen < 1) return false;
                uint8_t icode = body[0];
                SlskReader r(body + 1, mlen - 1);
                if (icode == kInitPierceFirewall) {
                    uint32_t tok = 0;
                    if (!r.u32(tok)) return false;
                    std::string uname;
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        if (auto it = pending_indirect_p_.find(tok); it != pending_indirect_p_.end()) {
                            uname = it->second;
                            pending_indirect_p_.erase(it);
                            user_indirect_tok_.erase(to_lower(uname));
                        }
                    }
                    if (uname.empty()) return false;
                    c.peer_user = uname;
                    c.peer_user_lower = to_lower(uname);
                    c.role = ConnBuf::Role::PeerP;
                    register_peer_p(c.peer_user_lower, c.fd);
                } else if (icode == kInitPeerInit) {
                    std::string uname, ctype;
                    uint32_t tok = 0;
                    if (!r.str(uname, 128) || !r.str(ctype, 16) || !r.u32(tok)) return false;
                    c.peer_user = uname;
                    c.peer_user_lower = to_lower(uname);
                    if (ctype == "F") {
                        c.role = ConnBuf::Role::PeerF;
                        tune_tcp_socket(c.fd, 4 * 1024 * 1024, 0);
                    } else if (ctype == "P") {
                        c.role = ConnBuf::Role::PeerP;
                        register_peer_p(c.peer_user_lower, c.fd);
                    } else {
                        return false;
                    }
                } else {
                    return false;
                }
                c.consume_in(4 + mlen);
                if (c.role == ConnBuf::Role::PeerF) return process_conn_input(c, tick_ms);
            } else if (c.role == ConnBuf::Role::PeerP) {
                if (mlen < 4) return false;
                handle_peer_p_msg(c, read_u32_le(body), body + 4, mlen - 4);
                c.consume_in(4 + mlen);
            } else {
                break;
            }
        }
        return true;
    }

    void wake() {
        if (wake_pipe_[1] >= 0) {
            char b = 1;
            ssize_t ign = ::write(wake_pipe_[1], &b, 1);
            (void)ign;
        }
    }

    void queue_server_msg_locked(uint32_t code, const std::vector<uint8_t>& payload) {
        auto frame = slsk_pack_server_msg(code, payload);
        server_out_.append(reinterpret_cast<const char*>(frame.data()), frame.size());
    }

    void queue_peer_msg_locked(const std::string& username, uint32_t code, const std::vector<uint8_t>& payload) {
        std::string lk = to_lower(username);
        auto frame = slsk_pack_peer_msg(code, payload);
        pending_peer_msgs_[lk].push_back(std::move(frame));
    }

    void cancel_slot(uint64_t slot_id) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = slots_.find(slot_id); it != slots_.end()) {
                it->second->cancelled.store(true, std::memory_order_release);
                it->second->state = TransferState::Cancelled;
            }
            for (auto it = pending_f_transfers_.begin(); it != pending_f_transfers_.end();) {
                if (it->second == slot_id) it = pending_f_transfers_.erase(it);
                else ++it;
            }
        }
        wake();
    }

    void cleanup_slot(uint64_t slot_id) {
        std::lock_guard<std::mutex> lk(mu_);
        slots_.erase(slot_id);
        for (auto it = pending_f_transfers_.begin(); it != pending_f_transfers_.end();) {
            if (it->second == slot_id) it = pending_f_transfers_.erase(it);
            else ++it;
        }
    }

    bool setup_listen_socket() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) return false;
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        set_nonblock_cloexec(listen_fd_);
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(creds_.listen_port));
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(listen_fd_, 64) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        socklen_t alen = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
            bound_listen_port_.store(ntohs(addr.sin_port));
        }
        return true;
    }

    void run_loop() {
        setup_listen_socket();
        server_fd_ = connect_nonblock_ipv4(creds_.server_host, creds_.server_port);
        if (server_fd_ < 0) {
            std::lock_guard<std::mutex> lk(mu_);
            login_failed_ = true;
            login_error_ = "Failed to connect to Soulseek server " + creds_.server_host + ":" +
                           std::to_string(creds_.server_port);
            running_.store(false);
            cv_.notify_all();
            if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }
            return;
        }

        conns_.clear();
        peer_p_by_user_.clear();
        pending_peer_db_.clear();
        sent_login_ = false;
        {
            ConnBuf srv;
            srv.fd = server_fd_;
            srv.role = ConnBuf::Role::Server;
            srv.connecting = true;
            srv.created_ms = now_ms();
            srv.last_active_ms = srv.created_ms;
            conns_[server_fd_] = std::move(srv);
        }

        int64_t last_ping_ms = now_ms();
        last_db_flush_ms_ = last_ping_ms;
        std::vector<int> to_close;
        uint64_t round_f_bytes = 0;
        char recv_buf[65536];

#if defined(__linux__)
        epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
        ep_events_.resize(64);
        if (epfd_ >= 0) {
            epoll_event ee {};
            ee.events = EPOLLIN;
            ee.data.fd = wake_pipe_[0];
            ::epoll_ctl(epfd_, EPOLL_CTL_ADD, wake_pipe_[0], &ee);
            if (listen_fd_ >= 0) {
                ee.events = EPOLLIN;
                ee.data.fd = listen_fd_;
                ::epoll_ctl(epfd_, EPOLL_CTL_ADD, listen_fd_, &ee);
            }
        }
        auto sync_epoll_conn = [&](int fd, ConnBuf& c) {
            if (epfd_ < 0) return;
            uint32_t want = c.connecting
                                ? static_cast<uint32_t>(EPOLLOUT | EPOLLERR | EPOLLHUP)
                                : (static_cast<uint32_t>(EPOLLIN | EPOLLERR | EPOLLHUP) |
                                   (c.out_off < c.out_buf.size() ? static_cast<uint32_t>(EPOLLOUT) : 0u));
            if (want == c.ep_mask) return;
            epoll_event ee {};
            ee.events = want;
            ee.data.fd = fd;
            if (c.ep_mask == 0) ::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ee);
            else ::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ee);
            c.ep_mask = want;
        };
#endif

        auto service_conn_event = [&](int fd, bool ev_in, bool ev_out, bool ev_err, bool ev_hup, int64_t tick_ms) {
            auto it = conns_.find(fd);
            if (it == conns_.end()) return;
            ConnBuf& c = it->second;

            if (ev_err) {
                to_close.push_back(fd);
                return;
            }
            if (c.connecting && ev_out) {
                int so_err = 0;
                socklen_t sl = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0 || so_err != 0) {
                    to_close.push_back(fd);
                    return;
                }
                c.connecting = false;
                c.last_active_ms = tick_ms;
                if (c.role == ConnBuf::Role::Server && !sent_login_) {
                    sent_login_ = true;
                    SlskWriter lw;
                    lw.str(creds_.username);
                    lw.str(creds_.password);
                    lw.u32(kSlskMajorVersion);
                    lw.str(md5_hex(creds_.username + creds_.password));
                    lw.u32(kSlskMinorVersion);
                    auto frame = slsk_pack_server_msg(kSrvLogin, lw.bytes());
                    c.out_buf.append(reinterpret_cast<const char*>(frame.data()), frame.size());
                } else if (c.role == ConnBuf::Role::OutboundDirectP) {
                    c.role = ConnBuf::Role::PeerP;
                    register_peer_p(c.peer_user_lower, fd);
                } else if (c.role == ConnBuf::Role::PeerP) {
                    register_peer_p(c.peer_user_lower, fd);
                }
            }
            if (!c.connecting && ev_out && c.out_off < c.out_buf.size()) {
                while (c.out_off < c.out_buf.size()) {
                    ssize_t nw = safe_send(fd, c.out_buf.data() + c.out_off, c.out_buf.size() - c.out_off);
                    if (nw > 0) {
                        c.out_off += static_cast<size_t>(nw);
                        c.last_active_ms = tick_ms;
                    } else if (nw < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                        break;
                    } else {
                        to_close.push_back(fd);
                        return;
                    }
                }
                if (c.out_off >= c.out_buf.size()) {
                    c.out_buf.clear();
                    c.out_off = 0;
                }
            }
            if (!c.connecting && (ev_in || ev_hup)) {
                bool closed = false;
                while (true) {
                    if (c.role == ConnBuf::Role::PeerF && c.f_got_token && c.in_avail() == 0 && c.f_write_buf) {
                        size_t space = ConnBuf::kWriteBufFlush - c.f_write_len;
                        if (c.f_target_size > 0) {
                            uint64_t cur = c.f_bytes_written + c.f_write_len;
                            if (cur >= c.f_target_size) {
                                closed = true;
                                break;
                            }
                            space = std::min<size_t>(space, static_cast<size_t>(c.f_target_size - cur));
                        }
                        ssize_t nr = ::recv(fd, c.f_write_buf.get() + c.f_write_len, space, 0);
                        if (nr > 0) {
                            round_f_bytes += static_cast<uint64_t>(nr);
                            c.last_active_ms = tick_ms;
                            if (!handle_peer_f_data(c, nullptr, static_cast<size_t>(nr), tick_ms)) {
                                closed = true;
                                break;
                            }
                        } else if (nr == 0) {
                            closed = true;
                            break;
                        } else {
                            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) closed = true;
                            break;
                        }
                    } else {
                        ssize_t nr = ::recv(fd, recv_buf, sizeof(recv_buf), 0);
                        if (nr > 0) {
                            c.last_active_ms = tick_ms;
                            c.in_buf.append(recv_buf, static_cast<size_t>(nr));
                            if (!process_conn_input(c, tick_ms)) {
                                closed = true;
                                break;
                            }
                        } else if (nr == 0) {
                            closed = true;
                            break;
                        } else {
                            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) closed = true;
                            break;
                        }
                    }
                }
                if (closed) to_close.push_back(fd);
            }
        };

        while (running_.load()) {
            flush_peer_queues();

            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!server_out_.empty()) {
                    if (auto sit = conns_.find(server_fd_); sit != conns_.end()) {
                        sit->second.out_buf.append(server_out_);
                    }
                    server_out_.clear();
                }
            }

            int64_t tick_ms = now_ms();
            if (logged_in_.load() && (tick_ms - last_ping_ms >= 45000)) {
                last_ping_ms = tick_ms;
                if (auto sit = conns_.find(server_fd_); sit != conns_.end()) {
                    auto ping = slsk_pack_server_msg(kSrvPing, {});
                    sit->second.out_buf.append(reinterpret_cast<const char*>(ping.data()), ping.size());
                }
            }
            if (!pending_peer_db_.empty() && (tick_ms - last_db_flush_ms_ >= 1000)) {
                flush_pending_peer_db();
            }

            to_close.clear();
#if defined(__linux__)
            if (epfd_ >= 0) {
                for (auto& [fd, c] : conns_) sync_epoll_conn(fd, c);
                int rc = ::epoll_wait(epfd_, ep_events_.data(), static_cast<int>(ep_events_.size()), 100);
                if (rc < 0 && errno != EINTR) break;
                int64_t ev_ms = now_ms();
                for (int i = 0; i < rc; ++i) {
                    int fd = ep_events_[i].data.fd;
                    uint32_t ev = ep_events_[i].events;
                    if (fd == wake_pipe_[0]) {
                        char drain[128];
                        while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
                    } else if (fd == listen_fd_) {
                        while (true) {
                            int cfd = ::accept(listen_fd_, nullptr, nullptr);
                            if (cfd < 0) break;
                            set_nonblock_cloexec(cfd);
                            tune_tcp_socket(cfd);
                            ConnBuf cb;
                            cb.fd = cfd;
                            cb.role = ConnBuf::Role::InboundUnknown;
                            cb.created_ms = ev_ms;
                            cb.last_active_ms = ev_ms;
                            conns_.emplace(cfd, std::move(cb));
                        }
                    } else {
                        service_conn_event(fd, (ev & EPOLLIN) != 0, (ev & EPOLLOUT) != 0,
                                           (ev & EPOLLERR) != 0, (ev & EPOLLHUP) != 0, ev_ms);
                    }
                }
            } else
#endif
            {
#if !defined(__linux__)
                pfds_.clear();
                pfds_.reserve(2 + conns_.size());
                pfds_.push_back({wake_pipe_[0], POLLIN, 0});
                if (listen_fd_ >= 0) pfds_.push_back({listen_fd_, POLLIN, 0});
                for (const auto& [fd, c] : conns_) {
                    short ev = c.connecting ? POLLOUT : static_cast<short>(POLLIN | (c.out_off < c.out_buf.size() ? POLLOUT : 0));
                    pfds_.push_back({fd, ev, 0});
                }

                int rc = ::poll(pfds_.data(), static_cast<nfds_t>(pfds_.size()), 100);
                if (rc < 0 && errno != EINTR) break;
                int64_t ev_ms = now_ms();

                if (pfds_[0].revents & POLLIN) {
                    char drain[128];
                    while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
                }

                size_t conn_start = 1;
                if (listen_fd_ >= 0) {
                    conn_start = 2;
                    if (pfds_[1].revents & POLLIN) {
                        while (true) {
                            int cfd = ::accept(listen_fd_, nullptr, nullptr);
                            if (cfd < 0) break;
                            set_nonblock_cloexec(cfd);
                            tune_tcp_socket(cfd);
                            ConnBuf cb;
                            cb.fd = cfd;
                            cb.role = ConnBuf::Role::InboundUnknown;
                            cb.created_ms = ev_ms;
                            cb.last_active_ms = ev_ms;
                            conns_.emplace(cfd, std::move(cb));
                        }
                    }
                }

                for (size_t i = conn_start; i < pfds_.size(); ++i) {
                    short rev = pfds_[i].revents;
                    if (rev == 0) continue;
                    service_conn_event(pfds_[i].fd, (rev & POLLIN) != 0, (rev & POLLOUT) != 0,
                                       (rev & (POLLERR | POLLNVAL)) != 0, (rev & POLLHUP) != 0, ev_ms);
                }
#endif
            }

            int64_t now = now_ms();
            for (const auto& [fd, c] : conns_) {
                if (c.connecting && (now - c.created_ms >= connect_timeout_ms_)) {
                    to_close.push_back(fd);
                } else if (c.role == ConnBuf::Role::PeerF && c.f_slot &&
                           c.f_slot->cancelled.load(std::memory_order_relaxed)) {
                    to_close.push_back(fd);
                }
            }

            std::sort(to_close.begin(), to_close.end());
            to_close.erase(std::unique(to_close.begin(), to_close.end()), to_close.end());
            for (int fd : to_close) close_conn(fd);

            // Let file data pile up briefly on slow links instead of waking per packet (see DirectEngine)
            if (round_f_bytes > 0 && round_f_bytes < 64 * 1024) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            round_f_bytes = 0;
        }

        flush_pending_peer_db();
        std::vector<int> all_fds;
        all_fds.reserve(conns_.size());
        for (const auto& [fd, _] : conns_) all_fds.push_back(fd);
        for (int fd : all_fds) close_conn(fd);
#if defined(__linux__)
        if (epfd_ >= 0) { ::close(epfd_); epfd_ = -1; }
#endif
        if (listen_fd_ >= 0) { ::close(listen_fd_); listen_fd_ = -1; }
    }
};

}  // namespace

// =========================================================================
// SoulseekEngine
// =========================================================================

struct SoulseekEngine::Impl {
    CacheDB& db;
    Config cfg;
    std::mutex mu;
    std::map<std::string, std::shared_ptr<SlskSession>> sessions;

    Impl(CacheDB& d, const Config& c) : db(d), cfg(c) {}

    SlskCreds resolve_creds(const SlskSourceSpec& spec) const {
        SlskCreds cr;
        slsk_parse_host_port(cfg.soulseek.server, cr.server_host, cr.server_port);
        cr.username = cfg.soulseek.username;
        cr.password = cfg.soulseek.password;
        cr.listen_port = cfg.soulseek.listen_port;
        if (!spec.server_host.empty() && spec.server_port > 0) {
            cr.server_host = spec.server_host;
            cr.server_port = spec.server_port;
        }
        if (!spec.login_user.empty()) cr.username = spec.login_user;
        if (!spec.login_pass.empty()) cr.password = spec.login_pass;
        return cr;
    }

    std::shared_ptr<SlskSession> get_session(const SlskSourceSpec& spec, std::string& err) {
        SlskCreds cr = resolve_creds(spec);
        if (cr.username.empty() || cr.password.empty()) {
            err = "Soulseek credentials not configured. Add [soulseek] username and password to " +
                  (config_dir() / "config.toml").string() +
                  " (Soulseek automatically registers new accounts on first login), or set FLOWINGSIDE_SLSK_USER and FLOWINGSIDE_SLSK_PASS.";
            return nullptr;
        }
        std::lock_guard<std::mutex> lk(mu);
        std::string k = cr.key();
        auto it = sessions.find(k);
        if (it != sessions.end()) return it->second;
        auto sess = std::make_shared<SlskSession>(db, std::move(cr));
        sessions[k] = sess;
        return sess;
    }
};

SoulseekEngine::SoulseekEngine(CacheDB& db, const Config& cfg)
    : impl_(std::make_unique<Impl>(db, cfg)) {}

SoulseekEngine::~SoulseekEngine() { shutdown(); }

void SoulseekEngine::shutdown() {
    std::vector<std::shared_ptr<SlskSession>> all;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        for (auto& [_, s] : impl_->sessions) all.push_back(s);
        impl_->sessions.clear();
    }
    for (auto& s : all) s->stop();
}

Json SoulseekEngine::status_info() const {
    Json j = Json::object();
    j["configured"] = impl_->cfg.soulseek_is_configured();
    j["server"] = impl_->cfg.soulseek.server;
    bool connected = false;
    int lport = 0;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        for (const auto& [_, s] : impl_->sessions) {
            if (s->is_logged_in()) {
                connected = true;
                lport = s->listen_port();
                break;
            }
        }
    }
    j["connected"] = connected;
    j["listen_port"] = lport;
    return j;
}

Json SoulseekEngine::probe(const std::string& source, bool force_live) {
    auto err_obj = [](const std::string& msg) {
        Json e = Json::object();
        e["kind"] = "soulseek";
        e["error"] = msg;
        return e;
    };

    SlskSourceSpec spec = parse_slsk_source(source);
    if (spec.kind == SlskSourceSpec::Kind::Invalid) {
        return err_obj("Invalid Soulseek source: " + source);
    }

    auto peer_lookup = [this](const std::string& u) { return impl_->db.get_slsk_peer(u); };
    int64_t now = now_unix();

    if (spec.kind == SlskSourceSpec::Kind::Search || spec.kind == SlskSourceSpec::Kind::AlbumSearch) {
        std::string ckey = (spec.kind == SlskSourceSpec::Kind::AlbumSearch ? "album:" : "search:") + spec.query;
        if (!force_live) {
            if (auto cached = impl_->db.get_slsk_search_cache(ckey)) {
                int64_t cat = cached->get("cached_at").as_int(0);
                if (now - cat <= kCacheTtlSeconds) {
                    (*cached)["cache_hit"] = true;
                    return *cached;
                }
            }
        }
        std::string err;
        auto sess = impl_->get_session(spec, err);
        if (!sess) return err_obj(err);
        auto resps = sess->search(spec.query, nullptr, err);
        if (!err.empty() && resps.empty()) return err_obj(err);

        std::string album_name;
        std::vector<SlskGroupedFile> grouped;
        if (spec.kind == SlskSourceSpec::Kind::AlbumSearch) {
            grouped = slsk_pick_best_album(resps, peer_lookup, &album_name);
        } else {
            grouped = slsk_group_search_results(resps, peer_lookup);
        }

        Json out = Json::object();
        out["kind"] = "soulseek";
        out["mode"] = (spec.kind == SlskSourceSpec::Kind::AlbumSearch) ? "album" : "search";
        out["query"] = spec.query;
        if (!album_name.empty()) out["name"] = album_name;
        else out["name"] = spec.query;
        Json files = Json::array();
        for (size_t i = 0; i < grouped.size(); ++i) {
            files.push_back(grouped_file_to_json(grouped[i], i));
        }
        out["files"] = std::move(files);
        out["cache_hit"] = false;
        impl_->db.upsert_slsk_search_cache(ckey, out.dump());
        return out;
    }

    // UserBrowse or UserFile
    std::string ukey = to_lower(spec.target_user);
    Json cached_browse;
    bool have_browse = false;
    if (!force_live) {
        if (auto c = impl_->db.get_slsk_user_shares(ukey)) {
            int64_t cat = c->get("cached_at").as_int(0);
            if (now - cat <= kCacheTtlSeconds) {
                cached_browse = *c;
                have_browse = true;
            }
        }
    }
    if (!have_browse) {
        std::string err;
        auto sess = impl_->get_session(spec, err);
        if (!sess) return err_obj(err);
        std::vector<SlskSharedFolder> folders;
        if (!sess->browse_user(spec.target_user, folders, err)) return err_obj(err);

        Json b = Json::object();
        b["kind"] = "soulseek";
        b["mode"] = "browse";
        b["user"] = spec.target_user;
        b["name"] = spec.target_user;
        Json files = Json::array();
        size_t idx = 0;
        auto pinfo = impl_->db.get_slsk_peer(spec.target_user);
        for (const auto& sf : folders) {
            for (const auto& f : sf.files) {
                std::string full = join_slsk_folder_file(sf.folder, f.path);
                SlskGroupedFile gf;
                gf.display_path = full;
                gf.basename = slsk_basename(full);
                gf.size = f.size;
                gf.quality_str = slsk_format_quality(f);
                SlskCandidate c;
                c.username = spec.target_user;
                c.remote_path = full;
                c.size = f.size;
                c.slots_free = true;
                c.upload_speed = pinfo ? static_cast<uint32_t>(pinfo->reported_bps) : 0;
                c.bitrate = f.bitrate;
                c.sample_rate = f.sample_rate;
                c.bit_depth = f.bit_depth;
                c.duration = f.duration;
                c.score = slsk_score_candidate(c, pinfo);
                gf.candidates.push_back(std::move(c));
                files.push_back(grouped_file_to_json(gf, idx++));
            }
        }
        b["files"] = std::move(files);
        b["cache_hit"] = false;
        impl_->db.upsert_slsk_user_shares(ukey, b.dump());
        cached_browse = std::move(b);
        have_browse = true;
    } else {
        cached_browse["cache_hit"] = true;
    }

    if (spec.kind == SlskSourceSpec::Kind::UserFile) {
        std::string want_low = to_lower(spec.remote_path);
        Json matched = Json::array();
        size_t idx = 0;
        for (const auto& f : cached_browse.get("files").as_array()) {
            std::string fp = to_lower(f.get("path").as_string());
            if (fp == want_low || fp.starts_with(want_low + "\\")) {
                Json item = f;
                item["index"] = static_cast<int64_t>(idx++);
                matched.push_back(std::move(item));
            }
        }
        if (matched.as_array().empty()) {
            Json out = Json::object();
            out["kind"] = "soulseek";
            out["mode"] = "file";
            out["user"] = spec.target_user;
            out["name"] = slsk_basename(spec.remote_path);
            SlskGroupedFile gf;
            gf.display_path = spec.remote_path;
            gf.basename = slsk_basename(spec.remote_path);
            SlskCandidate c;
            c.username = spec.target_user;
            c.remote_path = spec.remote_path;
            c.slots_free = true;
            gf.candidates.push_back(std::move(c));
            matched.push_back(grouped_file_to_json(gf, 0));
            out["files"] = std::move(matched);
            out["cache_hit"] = false;
            return out;
        }
        Json out = Json::object();
        out["kind"] = "soulseek";
        out["mode"] = "file";
        out["user"] = spec.target_user;
        out["name"] = slsk_basename(spec.remote_path);
        out["files"] = std::move(matched);
        out["cache_hit"] = cached_browse.get("cache_hit").as_bool(false);
        return out;
    }

    return cached_browse;
}

bool SoulseekEngine::download(const TaskRecord& task,
                              const std::filesystem::path& output_dir,
                              std::atomic<bool>& pause_flag,
                              std::atomic<bool>& cancel_flag,
                              const std::function<void(const DirectProgress&)>& on_progress,
                              std::string& err) {
    SlskSourceSpec spec = parse_slsk_source(task.source);
    if (spec.kind == SlskSourceSpec::Kind::Invalid) {
        err = "Invalid Soulseek source: " + task.source;
        return false;
    }

    DirectProgress dp;
    dp.task_id = task.id;
    dp.status = "probing";
    if (on_progress) on_progress(dp);

    auto sess = impl_->get_session(spec, err);
    if (!sess) return false;

    Json info = probe(task.source, false);
    if (info.contains("error")) {
        err = info.get("error").as_string();
        return false;
    }

    auto all_files = json_to_grouped_files(info.get("files"));
    if (all_files.empty()) {
        err = "No matching Soulseek files found for: " + task.source;
        return false;
    }

    std::vector<SlskGroupedFile> selected;
    if (!trim(task.selected_files).empty()) {
        std::vector<std::string> paths;
        paths.reserve(all_files.size());
        for (const auto& gf : all_files) paths.push_back(gf.display_path);
        auto mask = parse_file_selection(task.selected_files, paths);
        for (size_t i = 0; i < all_files.size(); ++i) {
            if (mask[i]) selected.push_back(all_files[i]);
        }
    } else if (spec.kind == SlskSourceSpec::Kind::Search) {
        selected.push_back(all_files.front());
    } else {
        selected = all_files;
    }

    if (selected.empty()) {
        err = "No Soulseek files matched --files selection: " + task.selected_files;
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(output_dir, ec);

    bool single_file = (selected.size() == 1);
    std::string group_name = sanitize_name(info.get("name").as_string().empty() ? task.name : info.get("name").as_string());
    std::filesystem::path save_root = single_file ? output_dir : (output_dir / group_name);
    std::filesystem::path tmp_dir = single_file ? output_dir : (output_dir / (".flowingside_slsk_" + std::to_string(task.id)));
    if (!single_file) {
        std::filesystem::create_directories(save_root, ec);
        std::filesystem::create_directories(tmp_dir, ec);
    }

    uint64_t total_expected = 0;
    for (const auto& gf : selected) total_expected += gf.size;

    struct FileJob {
        SlskGroupedFile file;
        std::filesystem::path final_path;
        std::filesystem::path part_path;
        std::atomic<uint64_t> bytes{0};
        std::atomic<double> speed{0.0};
        std::atomic<bool> done{false};
    };

    std::vector<std::shared_ptr<FileJob>> jobs;
    jobs.reserve(selected.size());
    for (size_t i = 0; i < selected.size(); ++i) {
        auto job = std::make_shared<FileJob>();
        job->file = selected[i];
        std::string fname = single_file && !task.output_filename.empty()
                                ? sanitize_name(task.output_filename)
                                : sanitize_name(selected[i].basename);
        job->final_path = save_root / fname;
        job->part_path = single_file
                             ? (output_dir / (".flowingside_slsk_" + std::to_string(task.id) + ".part"))
                             : (tmp_dir / (std::to_string(i) + ".part"));
        if (std::filesystem::exists(job->part_path, ec)) {
            job->bytes.store(static_cast<uint64_t>(std::filesystem::file_size(job->part_path, ec)));
        }
        jobs.push_back(std::move(job));
    }

    Json saved_meta = Json::object();
    Json saved_arr = Json::array();
    for (const auto& j : jobs) saved_arr.push_back(j->final_path.string());
    saved_meta["saved_files"] = std::move(saved_arr);
    if (!single_file) saved_meta["output_dir"] = save_root.string();

    dp.status = "downloading";
    dp.total_bytes = total_expected;
    dp.display_name = single_file ? jobs.front()->final_path.filename().string() : group_name;
    dp.final_filename = single_file ? jobs.front()->final_path.filename().string() : "";
    dp.saved_paths_json = saved_meta.dump();
    if (on_progress) on_progress(dp);

    std::mutex peer_mu;
    std::condition_variable peer_cv;
    std::set<std::string> busy_peers;
    std::atomic<size_t> next_job{0};
    std::atomic<bool> any_failed{false};
    std::mutex err_mu;
    std::string first_err;
    std::mutex prog_mu;
    int64_t last_prog_ms = 0;

    auto emit_agg = [&](bool force) {
        int64_t now = now_ms();
        std::lock_guard<std::mutex> lk(prog_mu);
        if (!force && now - last_prog_ms < 200) return;
        last_prog_ms = now;
        uint64_t sum_b = 0;
        double sum_s = 0.0;
        for (const auto& j : jobs) {
            sum_b += j->bytes.load();
            if (!j->done.load()) sum_s += j->speed.load();
        }
        dp.status = "downloading";
        dp.total_bytes = std::max(total_expected, sum_b);
        dp.downloaded_bytes = sum_b;
        dp.speed_bps = sum_s;
        if (sum_s > 1.0 && dp.total_bytes > sum_b) {
            dp.eta_seconds = static_cast<int64_t>((dp.total_bytes - sum_b) / sum_s);
        } else {
            dp.eta_seconds = -1;
        }
        if (on_progress) on_progress(dp);
    };

    const size_t max_parallel = std::min<size_t>(16, std::max<size_t>(8, static_cast<size_t>(cpu_count()) * 2));
    size_t n_workers = std::min(max_parallel, jobs.size());
    std::vector<std::thread> workers;
    workers.reserve(n_workers);

    for (size_t w = 0; w < n_workers; ++w) {
        workers.emplace_back([&]() {
            while (!pause_flag.load() && !cancel_flag.load()) {
                size_t idx = next_job.fetch_add(1);
                if (idx >= jobs.size()) break;
                auto& job = jobs[idx];

                if (job->file.candidates.empty()) {
                    any_failed.store(true);
                    std::lock_guard<std::mutex> elk(err_mu);
                    if (first_err.empty()) first_err = "No candidate peers for " + job->file.basename;
                    continue;
                }

                // Failover loop across ranked candidates for this exact file
                bool file_ok = false;
                std::set<std::string> tried_peers;
                std::string last_cand_err;

                while (!pause_flag.load() && !cancel_flag.load() && tried_peers.size() < job->file.candidates.size()) {
                    int picked = -1;
                    bool wait_for_busy = false;
                    {
                        std::unique_lock<std::mutex> plk(peer_mu);
                        for (size_t ci = 0; ci < job->file.candidates.size(); ++ci) {
                            std::string lu = to_lower(job->file.candidates[ci].username);
                            if (tried_peers.contains(lu)) continue;
                            if (!busy_peers.contains(lu)) {
                                picked = static_cast<int>(ci);
                                busy_peers.insert(lu);
                                break;
                            }
                            wait_for_busy = true;
                        }
                        if (picked < 0 && wait_for_busy) {
                            peer_cv.wait_for(plk, std::chrono::milliseconds(100));
                            continue;
                        }
                    }
                    if (picked < 0) break;

                    const auto& cand = job->file.candidates[static_cast<size_t>(picked)];
                    std::string lu = to_lower(cand.username);
                    tried_peers.insert(lu);
                    bool has_backup = (tried_peers.size() < job->file.candidates.size());

                    bool denied = false;
                    std::string cerr;
                    bool ok = sess->download_attempt(
                        cand,
                        job->part_path.string(),
                        has_backup,
                        pause_flag,
                        cancel_flag,
                        [&](uint64_t bnow, double sp) {
                            job->bytes.store(bnow);
                            job->speed.store(sp);
                            emit_agg(false);
                        },
                        denied,
                        cerr);

                    {
                        std::lock_guard<std::mutex> plk(peer_mu);
                        busy_peers.erase(lu);
                        peer_cv.notify_all();
                    }

                    if (ok) {
                        std::error_code mv_ec;
                        std::filesystem::remove(job->final_path, mv_ec);
                        mv_ec.clear();
                        std::filesystem::rename(job->part_path, job->final_path, mv_ec);
                        if (mv_ec) {
                            std::filesystem::copy_file(job->part_path, job->final_path,
                                                       std::filesystem::copy_options::overwrite_existing, mv_ec);
                            std::filesystem::remove(job->part_path, mv_ec);
                        }
                        if (!mv_ec) {
                            uint64_t fsz = static_cast<uint64_t>(std::filesystem::file_size(job->final_path, mv_ec));
                            job->bytes.store(fsz);
                            job->speed.store(0.0);
                            job->done.store(true);
                            file_ok = true;
                            emit_agg(true);
                            break;
                        }
                        last_cand_err = "Failed to move completed file: " + mv_ec.message();
                    } else {
                        last_cand_err = cerr;
                        if (pause_flag.load() || cancel_flag.load()) break;
                    }
                }

                if (!file_ok && !pause_flag.load() && !cancel_flag.load()) {
                    any_failed.store(true);
                    std::lock_guard<std::mutex> elk(err_mu);
                    if (first_err.empty()) {
                        first_err = "All Soulseek sources failed for " + job->file.basename +
                                    (last_cand_err.empty() ? "" : (": " + last_cand_err));
                    }
                }
            }
        });
    }

    for (auto& t : workers) {
        if (t.joinable()) t.join();
    }

    if (cancel_flag.load()) {
        if (single_file) {
            std::filesystem::remove(jobs.front()->part_path, ec);
        } else {
            std::filesystem::remove_all(tmp_dir, ec);
        }
        err = "cancelled";
        return false;
    }
    if (pause_flag.load()) {
        err = "paused";
        return false;
    }
    if (any_failed.load()) {
        err = first_err.empty() ? "Soulseek download failed" : first_err;
        return false;
    }

    if (!single_file) {
        std::filesystem::remove_all(tmp_dir, ec);
    }
    emit_agg(true);
    uint64_t final_total = 0;
    for (const auto& j : jobs) final_total += j->bytes.load();
    dp.status = "completed";
    dp.total_bytes = final_total;
    dp.downloaded_bytes = final_total;
    dp.speed_bps = 0.0;
    dp.eta_seconds = 0;
    if (on_progress) on_progress(dp);
    return true;
}

}  // namespace fs_app
