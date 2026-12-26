#pragma once

#include "cache_db.hpp"
#include "direct_engine.hpp"
#include "json.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace fs_app {

struct StreamSegment {
    int index = 0;
    std::string uri;
    int64_t byte_offset = -1;
    int64_t byte_length = -1;
    double duration = 0.0;
    std::string key_method;  // "", "NONE", "AES-128"
    std::string key_uri;
    std::string iv_hex;      // empty -> use sequence number
    uint64_t media_seq = 0;
    bool is_init = false;
};

struct StreamTrack {
    std::string id;
    std::string kind;        // video, audio, muxed
    int64_t bandwidth = 0;
    std::string resolution;
    std::string codecs;
    std::string language;
    std::string playlist_url;
    std::string audio_group;
    std::vector<StreamSegment> segments;
};

struct ParsedStreamManifest {
    std::string type;        // hls, dash
    bool is_master = false;
    double total_duration = 0.0;
    std::vector<StreamTrack> tracks;
};

// Pure manifest parsers & AES-128-CBC decrypt helper (also tested/benchmarked directly)
bool parse_hls_playlist(const std::string& content, const std::string& base_url, ParsedStreamManifest& out, std::string& err);
bool parse_dash_mpd(const std::string& xml_content, const std::string& base_url, ParsedStreamManifest& out, std::string& err);
bool aes128_cbc_decrypt_bytes(std::string_view cipher, const uint8_t key[16], const uint8_t iv[16], std::string& plain);
bool aes128_cbc_decrypt_inplace(std::string& buf, const uint8_t key[16], const uint8_t iv[16]);

class StreamEngine {
public:
    StreamEngine(CacheDB& db, DirectEngine& direct);

    Json probe(const std::string& url, bool force_live = false);

    bool download(const TaskRecord& task,
                  const std::filesystem::path& output_dir,
                  std::atomic<bool>& pause_flag,
                  std::atomic<bool>& cancel_flag,
                  const std::function<void(const DirectProgress&)>& on_progress,
                  std::string& err);

private:
    CacheDB& db_;
    DirectEngine& direct_;

    bool resolve_stream(const std::string& url, ParsedStreamManifest& out, std::string& err);
    bool download_track_segments(int64_t task_id,
                                 const StreamTrack& track,
                                 const std::filesystem::path& track_out,
                                 const std::filesystem::path& seg_dir,
                                 std::atomic<bool>& pause_flag,
                                 std::atomic<bool>& cancel_flag,
                                 std::atomic<uint64_t>& total_dl_bytes,
                                 std::string& err);
};

}  // namespace fs_app
