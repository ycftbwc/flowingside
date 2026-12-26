#include "remote_compat.hpp"
#include "common.hpp"
#include "version.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs_app {

namespace {

enum TrFieldBit : uint8_t {
    TR_ID = 0,
    TR_NAME,
    TR_HASH_STRING,
    TR_STATUS,
    TR_TOTAL_SIZE,
    TR_SIZE_WHEN_DONE,
    TR_LEFT_UNTIL_DONE,
    TR_DESIRED_AVAILABLE,
    TR_HAVE_VALID,
    TR_HAVE_UNCHECKED,
    TR_CORRUPT_EVER,
    TR_DOWNLOADED_EVER,
    TR_UPLOADED_EVER,
    TR_PERCENT_DONE,
    TR_PERCENT_COMPLETE,
    TR_METADATA_PERCENT_COMPLETE,
    TR_RECHECK_PROGRESS,
    TR_RATE_DOWNLOAD,
    TR_RATE_UPLOAD,
    TR_ETA,
    TR_ETA_IDLE,
    TR_UPLOAD_RATIO,
    TR_DOWNLOAD_DIR,
    TR_ADDED_DATE,
    TR_START_DATE,
    TR_DONE_DATE,
    TR_ACTIVITY_DATE,
    TR_DATE_CREATED,
    TR_COMMENT,
    TR_CREATOR,
    TR_PRIMARY_MIME_TYPE,
    TR_SEQUENTIAL_DOWNLOAD,
    TR_GROUP,
    TR_IS_FINISHED,
    TR_IS_STALLED,
    TR_IS_PRIVATE,
    TR_ERROR,
    TR_ERROR_STRING,
    TR_PEERS_CONNECTED,
    TR_PEERS_SENDING,
    TR_PEERS_GETTING,
    TR_WEBSEEDS_SENDING,
    TR_PEER_LIMIT,
    TR_QUEUE_POSITION,
    TR_BANDWIDTH_PRIORITY,
    TR_LABELS,
    TR_MAGNET_LINK,
    TR_PIECE_COUNT,
    TR_PIECE_SIZE,
    TR_FILES,
    TR_FILE_STATS,
    TR_WANTED,
    TR_PRIORITIES,
    TR_TRACKERS,
    TR_TRACKER_STATS,
    TR_TRACKER_LIST,
    TR_PEERS,
    TR_WEBSEEDS,
    TR_DOWNLOAD_LIMIT,
    TR_DOWNLOAD_LIMITED,
    TR_UPLOAD_LIMIT,
    TR_UPLOAD_LIMITED,
    TR_SEED_RATIO_LIMIT,
    TR_SEED_RATIO_MODE,
    TR_SEED_IDLE_LIMIT,
    TR_SEED_IDLE_MODE,
    TR_HONORS_SESSION_LIMITS,
    TR_FIELD_COUNT
};

struct TrFieldMask {
    uint64_t lo = 0;
    uint64_t hi = 0;

    constexpr void set(TrFieldBit b) {
        if (b < 64) lo |= (1ULL << b);
        else hi |= (1ULL << (b - 64));
    }
    constexpr bool has(TrFieldBit b) const {
        return (b < 64) ? ((lo & (1ULL << b)) != 0) : ((hi & (1ULL << (b - 64))) != 0);
    }
    constexpr bool any(const TrFieldMask& o) const {
        return ((lo & o.lo) | (hi & o.hi)) != 0;
    }
    constexpr bool empty() const { return (lo | hi) == 0; }
    constexpr size_t count() const {
        return static_cast<size_t>(std::popcount(lo) + std::popcount(hi));
    }
    static constexpr TrFieldMask bit(TrFieldBit b) {
        TrFieldMask m;
        m.set(b);
        return m;
    }
    static constexpr TrFieldMask all() {
        TrFieldMask m;
        m.lo = ~0ULL;
        m.hi = (1ULL << (TR_FIELD_COUNT - 64)) - 1ULL;
        return m;
    }
    constexpr TrFieldMask operator|(const TrFieldMask& o) const {
        return TrFieldMask{lo | o.lo, hi | o.hi};
    }
    constexpr TrFieldMask operator~() const {
        return TrFieldMask{~lo, ~hi};
    }
    constexpr TrFieldMask operator&(const TrFieldMask& o) const {
        return TrFieldMask{lo & o.lo, hi & o.hi};
    }
};

constexpr TrFieldMask kTrSummaryMask =
    TrFieldMask::bit(TR_HASH_STRING) | TrFieldMask::bit(TR_RATE_UPLOAD) |
    TrFieldMask::bit(TR_PEERS_CONNECTED);

constexpr TrFieldMask kTrFilesMask =
    TrFieldMask::bit(TR_FILES) | TrFieldMask::bit(TR_FILE_STATS) |
    TrFieldMask::bit(TR_WANTED) | TrFieldMask::bit(TR_PRIORITIES);

constexpr TrFieldMask kTrTrackersMask =
    TrFieldMask::bit(TR_TRACKERS) | TrFieldMask::bit(TR_TRACKER_STATS) |
    TrFieldMask::bit(TR_TRACKER_LIST) | TrFieldMask::bit(TR_WEBSEEDS);

constexpr TrFieldMask kTrPeersMask =
    TrFieldMask::bit(TR_PEERS) | TrFieldMask::bit(TR_PEERS_SENDING) |
    TrFieldMask::bit(TR_PEERS_GETTING) | TrFieldMask::bit(TR_WEBSEEDS_SENDING);

constexpr TrFieldMask kTrMetaMask =
    TrFieldMask::bit(TR_DATE_CREATED) | TrFieldMask::bit(TR_COMMENT) |
    TrFieldMask::bit(TR_CREATOR) | TrFieldMask::bit(TR_IS_PRIVATE) |
    TrFieldMask::bit(TR_MAGNET_LINK) | TrFieldMask::bit(TR_PIECE_COUNT) |
    TrFieldMask::bit(TR_PIECE_SIZE);

constexpr uint32_t kTdPeersFlag = 1u << 0;
constexpr uint32_t kTdTrackersFlag = 1u << 1;
constexpr uint32_t kTdFilesFlag = 1u << 2;
constexpr uint32_t kTdMetaFlag = 1u << 3;

const std::unordered_map<std::string_view, TrFieldBit>& tr_field_map() {
    static const std::unordered_map<std::string_view, TrFieldBit> kMap = {
        {"id", TR_ID},
        {"name", TR_NAME},
        {"hashString", TR_HASH_STRING},
        {"status", TR_STATUS},
        {"totalSize", TR_TOTAL_SIZE},
        {"sizeWhenDone", TR_SIZE_WHEN_DONE},
        {"leftUntilDone", TR_LEFT_UNTIL_DONE},
        {"desiredAvailable", TR_DESIRED_AVAILABLE},
        {"haveValid", TR_HAVE_VALID},
        {"haveUnchecked", TR_HAVE_UNCHECKED},
        {"corruptEver", TR_CORRUPT_EVER},
        {"downloadedEver", TR_DOWNLOADED_EVER},
        {"uploadedEver", TR_UPLOADED_EVER},
        {"percentDone", TR_PERCENT_DONE},
        {"percentComplete", TR_PERCENT_COMPLETE},
        {"metadataPercentComplete", TR_METADATA_PERCENT_COMPLETE},
        {"recheckProgress", TR_RECHECK_PROGRESS},
        {"rateDownload", TR_RATE_DOWNLOAD},
        {"rateUpload", TR_RATE_UPLOAD},
        {"eta", TR_ETA},
        {"etaIdle", TR_ETA_IDLE},
        {"uploadRatio", TR_UPLOAD_RATIO},
        {"downloadDir", TR_DOWNLOAD_DIR},
        {"addedDate", TR_ADDED_DATE},
        {"startDate", TR_START_DATE},
        {"doneDate", TR_DONE_DATE},
        {"activityDate", TR_ACTIVITY_DATE},
        {"dateCreated", TR_DATE_CREATED},
        {"comment", TR_COMMENT},
        {"creator", TR_CREATOR},
        {"primary-mime-type", TR_PRIMARY_MIME_TYPE},
        {"sequentialDownload", TR_SEQUENTIAL_DOWNLOAD},
        {"group", TR_GROUP},
        {"isFinished", TR_IS_FINISHED},
        {"isStalled", TR_IS_STALLED},
        {"isPrivate", TR_IS_PRIVATE},
        {"error", TR_ERROR},
        {"errorString", TR_ERROR_STRING},
        {"peersConnected", TR_PEERS_CONNECTED},
        {"peersSendingToUs", TR_PEERS_SENDING},
        {"peersGettingFromUs", TR_PEERS_GETTING},
        {"webseedsSendingToUs", TR_WEBSEEDS_SENDING},
        {"peer-limit", TR_PEER_LIMIT},
        {"queuePosition", TR_QUEUE_POSITION},
        {"bandwidthPriority", TR_BANDWIDTH_PRIORITY},
        {"labels", TR_LABELS},
        {"magnetLink", TR_MAGNET_LINK},
        {"pieceCount", TR_PIECE_COUNT},
        {"pieceSize", TR_PIECE_SIZE},
        {"files", TR_FILES},
        {"fileStats", TR_FILE_STATS},
        {"wanted", TR_WANTED},
        {"priorities", TR_PRIORITIES},
        {"trackers", TR_TRACKERS},
        {"trackerStats", TR_TRACKER_STATS},
        {"trackerList", TR_TRACKER_LIST},
        {"peers", TR_PEERS},
        {"webseeds", TR_WEBSEEDS},
        {"downloadLimit", TR_DOWNLOAD_LIMIT},
        {"downloadLimited", TR_DOWNLOAD_LIMITED},
        {"uploadLimit", TR_UPLOAD_LIMIT},
        {"uploadLimited", TR_UPLOAD_LIMITED},
        {"seedRatioLimit", TR_SEED_RATIO_LIMIT},
        {"seedRatioMode", TR_SEED_RATIO_MODE},
        {"seedIdleLimit", TR_SEED_IDLE_LIMIT},
        {"seedIdleMode", TR_SEED_IDLE_MODE},
        {"honorsSessionLimits", TR_HONORS_SESSION_LIMITS},
    };
    return kMap;
}

enum Aria2FieldBit : uint32_t {
    A2_GID            = 1u << 0,
    A2_STATUS         = 1u << 1,
    A2_TOTAL_LEN      = 1u << 2,
    A2_COMPLETED_LEN  = 1u << 3,
    A2_UPLOAD_LEN     = 1u << 4,
    A2_BITFIELD       = 1u << 5,
    A2_DL_SPEED       = 1u << 6,
    A2_UP_SPEED       = 1u << 7,
    A2_VERIFIED_LEN   = 1u << 8,
    A2_VERIFY_PENDING = 1u << 9,
    A2_INFO_HASH      = 1u << 10,
    A2_NUM_SEEDERS    = 1u << 11,
    A2_SEEDER         = 1u << 12,
    A2_BITTORRENT     = 1u << 13,
    A2_PIECE_LEN      = 1u << 14,
    A2_NUM_PIECES     = 1u << 15,
    A2_CONNECTIONS    = 1u << 16,
    A2_ERROR_CODE     = 1u << 17,
    A2_ERROR_MSG      = 1u << 18,
    A2_DIR            = 1u << 19,
    A2_FILES          = 1u << 20,
    A2_ALL            = (1u << 21) - 1u,
};

constexpr uint32_t kA2SummaryMask = A2_INFO_HASH | A2_UP_SPEED | A2_NUM_SEEDERS | A2_CONNECTIONS;
constexpr uint32_t kA2HeavyMask = A2_FILES | A2_BITTORRENT | A2_PIECE_LEN | A2_NUM_PIECES;

uint32_t parse_aria2_field_mask(const Json& arr) {
    if (!arr.is_array() || arr.as_array().empty()) return A2_ALL;
    static const std::unordered_map<std::string_view, uint32_t> kMap = {
        {"gid", A2_GID},
        {"status", A2_STATUS},
        {"totalLength", A2_TOTAL_LEN},
        {"completedLength", A2_COMPLETED_LEN},
        {"uploadLength", A2_UPLOAD_LEN},
        {"bitfield", A2_BITFIELD},
        {"downloadSpeed", A2_DL_SPEED},
        {"uploadSpeed", A2_UP_SPEED},
        {"verifiedLength", A2_VERIFIED_LEN},
        {"verifyIntegrityPending", A2_VERIFY_PENDING},
        {"infoHash", A2_INFO_HASH},
        {"numSeeders", A2_NUM_SEEDERS},
        {"seeder", A2_SEEDER},
        {"bittorrent", A2_BITTORRENT},
        {"pieceLength", A2_PIECE_LEN},
        {"numPieces", A2_NUM_PIECES},
        {"connections", A2_CONNECTIONS},
        {"errorCode", A2_ERROR_CODE},
        {"errorMessage", A2_ERROR_MSG},
        {"dir", A2_DIR},
        {"files", A2_FILES},
    };
    uint32_t mask = 0;
    for (const auto& v : arr.as_array()) {
        if (v.is_string()) {
            if (auto it = kMap.find(v.as_string()); it != kMap.end()) {
                mask |= it->second;
            }
        }
    }
    return mask;
}

double fetch_upload_speed_bps(const TaskRecord& t, const RemoteCompatDeps& deps) {
    if (t.type != "torrent") return 0.0;
    if (deps.get_torrent_summary) {
        if (auto s = deps.get_torrent_summary(t.id)) return std::max(0.0, s->upload_speed_bps);
        return 0.0;
    }
    Json ti = deps.get_torrent_details_flags
                  ? deps.get_torrent_details_flags(t.id, t.source, 0)
                  : deps.get_torrent_details(t.id, t.source);
    return std::max(0.0, ti.get("upload_speed_bps").as_double(0.0));
}

std::string task_hash_from_str(const TaskRecord& t, const std::string& ih) {
    if (!ih.empty()) return to_lower(ih);
    return sha256_hex("fs-task-" + std::to_string(t.id)).substr(0, 40);
}

std::string task_hash_string(const TaskRecord& t, const Json& tinfo) {
    return task_hash_from_str(t, tinfo.get("info_hash").as_string());
}

std::string effective_task_filename(const TaskRecord& t) {
    if (!t.output_filename.empty()) return t.output_filename;
    if (!t.name.empty()) return t.name;
    return derive_name_from_source(t.source);
}

std::string effective_task_dir(const TaskRecord& t, const RemoteCompatDeps& deps) {
    if (!t.location.empty() && t.location != "-") return t.location;
    return deps.get_download_dir();
}

bool parse_json_bool_loose(const Json& v, bool def = false) {
    if (v.is_bool()) return v.as_bool();
    if (v.is_int()) return v.as_int() != 0;
    if (v.is_string()) {
        std::string s = to_lower(trim(v.as_string()));
        if (s == "true" || s == "1" || s == "yes") return true;
        if (s == "false" || s == "0" || s == "no") return false;
    }
    return def;
}

std::vector<int> parse_int_array(const Json& arr) {
    std::vector<int> out;
    if (!arr.is_array()) return out;
    for (const auto& v : arr.as_array()) {
        if (v.is_int() || v.is_double()) {
            out.push_back(static_cast<int>(v.as_int()));
        }
    }
    return out;
}

std::string build_tr_selection_spec(const std::vector<int>& wanted, const std::vector<int>& unwanted) {
    std::string out;
    out.reserve((wanted.size() + unwanted.size()) * 4);
    for (int idx : wanted) {
        if (idx < 0) continue;
        if (!out.empty()) out.push_back(',');
        out += std::to_string(idx);
    }
    for (int idx : unwanted) {
        if (idx < 0) continue;
        if (!out.empty()) out.push_back(',');
        out.push_back('!');
        out += std::to_string(idx);
    }
    return out;
}

double safe_finite_double(double v) {
    return std::isfinite(v) ? v : 0.0;
}

std::string build_tracker_list_string(const Json& trackers_arr) {
    std::map<int64_t, std::vector<std::string>> tiers;
    for (const auto& tr : trackers_arr.as_array()) {
        std::string url = tr.is_object() ? tr.get("url").as_string() : tr.as_string();
        int64_t tier = tr.is_object() ? tr.get("tier").as_int(0) : 0;
        if (!url.empty()) tiers[tier].push_back(std::move(url));
    }
    std::string out;
    for (const auto& [tier, urls] : tiers) {
        (void)tier;
        if (!out.empty()) out.append("\n\n", 2);
        for (size_t i = 0; i < urls.size(); ++i) {
            if (i > 0) out.push_back('\n');
            out.append(urls[i]);
        }
    }
    return out;
}

std::mutex& session_overrides_mutex() {
    static std::mutex mu;
    return mu;
}

std::map<std::string, Json>& session_overrides_store() {
    static std::map<std::string, Json> store;
    return store;
}

Json normalize_tr_jsonrpc2_args(const Json& params) {
    if (!params.is_object()) return Json::object();
    static const std::unordered_map<std::string_view, const char*> kKeyMap = {
        {"download_dir", "download-dir"},
        {"delete_local_data", "delete-local-data"},
        {"files_wanted", "files-wanted"},
        {"files_unwanted", "files-unwanted"},
        {"tracker_list", "trackerList"},
        {"tracker_add", "trackerAdd"},
        {"tracker_remove", "trackerRemove"},
        {"tracker_replace", "trackerReplace"},
        {"priority_high", "priority-high"},
        {"priority_low", "priority-low"},
        {"priority_normal", "priority-normal"},
        {"bandwidth_priority", "bandwidthPriority"},
        {"peer_limit", "peer-limit"},
        {"honors_session_limits", "honorsSessionLimits"},
        {"download_limit", "downloadLimit"},
        {"download_limited", "downloadLimited"},
        {"upload_limit", "uploadLimit"},
        {"upload_limited", "uploadLimited"},
        {"seed_ratio_limit", "seedRatioLimit"},
        {"seed_ratio_mode", "seedRatioMode"},
        {"seed_idle_limit", "seedIdleLimit"},
        {"seed_idle_mode", "seedIdleMode"},
        {"incomplete_dir", "incomplete-dir"},
        {"incomplete_dir_enabled", "incomplete-dir-enabled"},
        {"rename_partial_files", "rename-partial-files"},
        {"start_added_torrents", "start-added-torrents"},
        {"alt_speed_enabled", "alt-speed-enabled"},
        {"alt_speed_down", "alt-speed-down"},
        {"alt_speed_up", "alt-speed-up"},
        {"alt_speed_time_enabled", "alt-speed-time-enabled"},
        {"alt_speed_time_begin", "alt-speed-time-begin"},
        {"alt_speed_time_end", "alt-speed-time-end"},
        {"alt_speed_time_day", "alt-speed-time-day"},
        {"speed_limit_down", "speed-limit-down"},
        {"speed_limit_down_enabled", "speed-limit-down-enabled"},
        {"speed_limit_up", "speed-limit-up"},
        {"speed_limit_up_enabled", "speed-limit-up-enabled"},
        {"peer_limit_per_torrent", "peer-limit-per-torrent"},
        {"peer_limit_global", "peer-limit-global"},
        {"download_queue_enabled", "download-queue-enabled"},
        {"download_queue_size", "download-queue-size"},
        {"seed_queue_enabled", "seed-queue-enabled"},
        {"seed_queue_size", "seed-queue-size"},
        {"queue_stalled_enabled", "queue-stalled-enabled"},
        {"queue_stalled_minutes", "queue-stalled-minutes"},
        {"idle_seeding_limit", "idle-seeding-limit"},
        {"idle_seeding_limit_enabled", "idle-seeding-limit-enabled"},
    };
    Json out = Json::object();
    for (const auto& [k, v] : params.as_object()) {
        auto it = kKeyMap.find(k);
        std::string_view nk = (it != kKeyMap.end()) ? std::string_view(it->second) : std::string_view(k);
        if (nk == "ids" && v.is_string() && v.as_string() == "recently_active") {
            out[nk] = "recently-active";
        } else {
            out[nk] = v;
        }
    }
    return out;
}

std::filesystem::path nearest_existing_dir(const std::string& p) {
    std::error_code ec;
    std::filesystem::path cur(p);
    while (!cur.empty() && !std::filesystem::exists(cur, ec)) {
        auto parent = cur.parent_path();
        if (parent == cur) break;
        cur = parent;
    }
    return cur.empty() ? std::filesystem::path("/") : cur;
}

std::vector<TaskRecord> list_download_tasks(const RemoteCompatDeps& deps) {
    std::vector<TaskRecord> out = deps.list_tasks();
    std::erase_if(out, [](const TaskRecord& t) { return t.type == "shutdown"; });
    return out;
}

std::vector<int64_t> resolve_transmission_ids(const Json& ids_val,
                                              const std::vector<TaskRecord>& all_tasks,
                                              const RemoteCompatDeps& deps) {
    std::vector<int64_t> matched;
    if (ids_val.is_null() || (ids_val.is_string() && ids_val.as_string() == "recently-active")) {
        for (const auto& t : all_tasks) matched.push_back(t.id);
        return matched;
    }

    auto match_single = [&](const Json& elem) {
        if (elem.is_int() || elem.is_double()) {
            int64_t want_id = elem.as_int(-1);
            for (const auto& t : all_tasks) {
                if (t.id == want_id) {
                    matched.push_back(t.id);
                    return;
                }
            }
        } else if (elem.is_string()) {
            std::string want_hash = to_lower(elem.as_string());
            for (const auto& t : all_tasks) {
                Json tinfo = (t.type == "torrent") ? deps.get_torrent_details(t.id, t.source) : Json::object();
                if (task_hash_string(t, tinfo) == want_hash) {
                    matched.push_back(t.id);
                    return;
                }
            }
        }
    };

    if (ids_val.is_array()) {
        for (const auto& elem : ids_val.as_array()) match_single(elem);
    } else {
        match_single(ids_val);
    }
    return matched;
}

Json build_transmission_torrent_object(TaskRecord& t,
                                       int64_t queue_pos,
                                       const RemoteCompatDeps& deps,
                                       TrFieldMask mask) {
    Json obj = Json::object();
    if (mask.empty()) return obj;

    int64_t total_size = static_cast<int64_t>(t.total_bytes);
    int64_t downloaded = static_cast<int64_t>(t.downloaded_bytes);
    if (t.status == "completed" && total_size == 0 && downloaded > 0) total_size = downloaded;
    if (t.status == "completed" && downloaded < total_size) downloaded = total_size;

    const bool need_files = mask.any(kTrFilesMask);
    const bool need_trackers = mask.any(kTrTrackersMask);
    const bool need_peers = mask.any(kTrPeersMask);
    const bool need_meta = mask.any(kTrMetaMask);
    const bool need_files_for_meta =
        (t.type == "torrent" && total_size == 0 && mask.has(TR_METADATA_PERCENT_COMPLETE));
    const bool need_heavy = need_files || need_trackers || need_peers || need_meta || need_files_for_meta;

    Json tinfo;
    bool have_tinfo = false;
    TorrentSummaryInfo tsum;
    bool have_sum = false;
    if (t.type == "torrent" && (need_heavy || mask.any(kTrSummaryMask))) {
        if (!need_heavy && deps.get_torrent_summary) {
            if (auto s = deps.get_torrent_summary(t.id)) {
                tsum = std::move(*s);
                have_sum = true;
            }
        } else {
            uint32_t td_flags = 0;
            if (need_files || need_files_for_meta) td_flags |= kTdFilesFlag;
            if (need_trackers) td_flags |= kTdTrackersFlag;
            if (need_peers) td_flags |= kTdPeersFlag;
            if (need_meta) td_flags |= kTdMetaFlag;
            tinfo = deps.get_torrent_details_flags
                        ? deps.get_torrent_details_flags(t.id, t.source, td_flags)
                        : deps.get_torrent_details(t.id, t.source);
            have_tinfo = true;
        }
    }

    auto get_ih = [&]() -> std::string {
        if (have_sum) return task_hash_from_str(t, tsum.info_hash);
        if (have_tinfo) return task_hash_string(t, tinfo);
        return task_hash_from_str(t, {});
    };

    auto& entries = obj.as_object_mut();
    entries.reserve(std::min<size_t>(mask.count(), TR_FIELD_COUNT));

    if (mask.has(TR_ID)) entries.emplace_back_unchecked("id", static_cast<int64_t>(t.id));
    if (mask.has(TR_NAME)) {
        if (t.name.empty()) {
            entries.emplace_back_unchecked("name", effective_task_filename(t));
        } else if (!need_files) {
            entries.emplace_back_unchecked("name", std::move(t.name));
        } else {
            entries.emplace_back_unchecked("name", t.name);
        }
    }
    if (mask.has(TR_HASH_STRING)) entries.emplace_back_unchecked("hashString", get_ih());
    if (mask.has(TR_STATUS)) entries.emplace_back_unchecked("status", static_cast<int64_t>(task_status_to_transmission(t.status)));
    if (mask.has(TR_TOTAL_SIZE)) entries.emplace_back_unchecked("totalSize", total_size);
    if (mask.has(TR_SIZE_WHEN_DONE)) entries.emplace_back_unchecked("sizeWhenDone", total_size);

    if (mask.has(TR_LEFT_UNTIL_DONE) || mask.has(TR_DESIRED_AVAILABLE)) {
        int64_t left = (t.status == "completed") ? 0 : std::max<int64_t>(0, total_size - downloaded);
        if (mask.has(TR_LEFT_UNTIL_DONE)) entries.emplace_back_unchecked("leftUntilDone", left);
        if (mask.has(TR_DESIRED_AVAILABLE)) entries.emplace_back_unchecked("desiredAvailable", left);
    }

    if (mask.has(TR_HAVE_VALID)) entries.emplace_back_unchecked("haveValid", downloaded);
    if (mask.has(TR_HAVE_UNCHECKED)) entries.emplace_back_unchecked("haveUnchecked", int64_t(0));
    if (mask.has(TR_CORRUPT_EVER)) entries.emplace_back_unchecked("corruptEver", int64_t(0));
    if (mask.has(TR_DOWNLOADED_EVER)) entries.emplace_back_unchecked("downloadedEver", downloaded);
    if (mask.has(TR_UPLOADED_EVER)) entries.emplace_back_unchecked("uploadedEver", static_cast<int64_t>(t.uploaded_bytes));

    if (mask.has(TR_PERCENT_DONE) || mask.has(TR_PERCENT_COMPLETE)) {
        double pct = 0.0;
        if (t.status == "completed") pct = 1.0;
        else if (total_size > 0) pct = std::min(1.0, static_cast<double>(downloaded) / static_cast<double>(total_size));
        pct = safe_finite_double(pct);
        if (mask.has(TR_PERCENT_DONE)) entries.emplace_back_unchecked("percentDone", pct);
        if (mask.has(TR_PERCENT_COMPLETE)) entries.emplace_back_unchecked("percentComplete", pct);
    }

    if (mask.has(TR_METADATA_PERCENT_COMPLETE)) {
        bool has_meta = (t.type != "torrent") || total_size > 0 ||
                        (have_tinfo && !tinfo.get("files").as_array().empty());
        entries.emplace_back_unchecked("metadataPercentComplete", has_meta ? 1.0 : 0.0);
    }
    if (mask.has(TR_RECHECK_PROGRESS)) entries.emplace_back_unchecked("recheckProgress", 0.0);
    if (mask.has(TR_RATE_DOWNLOAD)) {
        entries.emplace_back_unchecked("rateDownload", static_cast<int64_t>(std::max(0.0, t.speed_bps)));
    }
    if (mask.has(TR_RATE_UPLOAD)) {
        double up = have_sum ? tsum.upload_speed_bps
                             : (have_tinfo ? tinfo.get("upload_speed_bps").as_double(0.0) : 0.0);
        entries.emplace_back_unchecked("rateUpload", static_cast<int64_t>(std::max(0.0, up)));
    }
    if (mask.has(TR_ETA)) {
        int64_t eta = (t.status == "completed" || t.eta_seconds < 0) ? -1 : t.eta_seconds;
        entries.emplace_back_unchecked("eta", eta);
    }
    if (mask.has(TR_ETA_IDLE)) entries.emplace_back_unchecked("etaIdle", int64_t(-1));
    if (mask.has(TR_UPLOAD_RATIO)) {
        double upload_ratio = (downloaded > 0)
                                  ? (static_cast<double>(t.uploaded_bytes) / static_cast<double>(downloaded))
                                  : 0.0;
        entries.emplace_back_unchecked("uploadRatio", safe_finite_double(upload_ratio));
    }
    if (mask.has(TR_DOWNLOAD_DIR)) {
        if (!t.location.empty() && t.location != "-") {
            entries.emplace_back_unchecked("downloadDir", std::move(t.location));
        } else {
            entries.emplace_back_unchecked("downloadDir", deps.get_download_dir());
        }
    }
    if (mask.has(TR_ADDED_DATE)) entries.emplace_back_unchecked("addedDate", static_cast<int64_t>(t.created_at));
    if (mask.has(TR_START_DATE)) entries.emplace_back_unchecked("startDate", static_cast<int64_t>(t.started_at));
    if (mask.has(TR_DONE_DATE)) entries.emplace_back_unchecked("doneDate", static_cast<int64_t>(t.finished_at));
    if (mask.has(TR_ACTIVITY_DATE)) {
        int64_t act_date = (t.finished_at > 0) ? t.finished_at : ((t.started_at > 0) ? t.started_at : t.created_at);
        entries.emplace_back_unchecked("activityDate", act_date);
    }
    if (mask.has(TR_DATE_CREATED)) {
        entries.emplace_back_unchecked("dateCreated", have_tinfo ? tinfo.get("creation_date").as_int(0) : int64_t(0));
    }
    if (mask.has(TR_COMMENT)) {
        entries.emplace_back_unchecked("comment", have_tinfo ? tinfo.get("comment").as_string() : std::string());
    }
    if (mask.has(TR_CREATOR)) {
        entries.emplace_back_unchecked("creator", have_tinfo ? tinfo.get("creator").as_string() : std::string());
    }
    if (mask.has(TR_PRIMARY_MIME_TYPE)) entries.emplace_back_unchecked("primary-mime-type", "");
    if (mask.has(TR_SEQUENTIAL_DOWNLOAD)) entries.emplace_back_unchecked("sequentialDownload", false);
    if (mask.has(TR_GROUP)) entries.emplace_back_unchecked("group", "");
    if (mask.has(TR_IS_FINISHED)) entries.emplace_back_unchecked("isFinished", t.status == "completed");
    if (mask.has(TR_IS_STALLED)) entries.emplace_back_unchecked("isStalled", false);
    if (mask.has(TR_IS_PRIVATE)) {
        entries.emplace_back_unchecked("isPrivate", have_tinfo ? tinfo.get("is_private").as_bool(false) : false);
    }
    if (mask.has(TR_ERROR)) entries.emplace_back_unchecked("error", int64_t(t.status == "failed" ? 3 : 0));
    if (mask.has(TR_ERROR_STRING)) {
        if (!mask.has(TR_TRACKER_STATS)) {
            entries.emplace_back_unchecked("errorString", std::move(t.error_msg));
        } else {
            entries.emplace_back_unchecked("errorString", t.error_msg);
        }
    }
    if (mask.has(TR_PEERS_CONNECTED)) {
        int64_t pc = have_sum ? tsum.peers : (have_tinfo ? tinfo.get("peers").as_int(0) : int64_t(0));
        entries.emplace_back_unchecked("peersConnected", pc);
    }
    if (mask.has(TR_PEERS_SENDING)) {
        entries.emplace_back_unchecked("peersSendingToUs", have_tinfo ? tinfo.get("peers_sending").as_int(0) : int64_t(0));
    }
    if (mask.has(TR_PEERS_GETTING)) {
        entries.emplace_back_unchecked("peersGettingFromUs", have_tinfo ? tinfo.get("peers_getting").as_int(0) : int64_t(0));
    }
    if (mask.has(TR_WEBSEEDS_SENDING)) {
        entries.emplace_back_unchecked("webseedsSendingToUs", have_tinfo ? tinfo.get("webseeds_sending").as_int(0) : int64_t(0));
    }
    if (mask.has(TR_PEER_LIMIT)) entries.emplace_back_unchecked("peer-limit", int64_t(200));
    if (mask.has(TR_QUEUE_POSITION)) entries.emplace_back_unchecked("queuePosition", queue_pos);
    if (mask.has(TR_BANDWIDTH_PRIORITY)) entries.emplace_back_unchecked("bandwidthPriority", int64_t(0));
    if (mask.has(TR_LABELS)) entries.emplace_back_unchecked("labels", Json::array());
    if (mask.has(TR_MAGNET_LINK)) {
        entries.emplace_back_unchecked("magnetLink", have_tinfo ? tinfo.get("magnet_uri").as_string() : std::string());
    }
    if (mask.has(TR_PIECE_COUNT)) {
        entries.emplace_back_unchecked("pieceCount", have_tinfo ? tinfo.get("piece_count").as_int(0) : int64_t(0));
    }
    if (mask.has(TR_PIECE_SIZE)) {
        entries.emplace_back_unchecked("pieceSize", have_tinfo ? tinfo.get("piece_size").as_int(0) : int64_t(0));
    }

    if (need_files) {
        static const JsonArray kEmptyArr;
        const auto& tfiles = have_tinfo ? tinfo.get("files").as_array() : kEmptyArr;
        Json files_out = Json::array();
        Json file_stats_out = Json::array();
        Json wanted_out = Json::array();
        Json prios_out = Json::array();
        if (!tfiles.empty()) {
            for (const auto& f : tfiles) {
                int64_t flen = f.get("size").as_int(0);
                int64_t fcomp = (t.status == "completed") ? flen : f.get("completed").as_int(0);
                bool fw = f.get("wanted").as_bool(true);
                if (mask.has(TR_FILES)) {
                    Json fo = Json::object();
                    fo["bytesCompleted"] = fcomp;
                    fo["length"] = flen;
                    fo["name"] = f.get("path").as_string();
                    files_out.push_back(std::move(fo));
                }
                if (mask.has(TR_FILE_STATS)) {
                    Json fs = Json::object();
                    fs["bytesCompleted"] = fcomp;
                    fs["wanted"] = fw;
                    fs["priority"] = 0;
                    file_stats_out.push_back(std::move(fs));
                }
                if (mask.has(TR_WANTED)) wanted_out.push_back(fw ? 1 : 0);
                if (mask.has(TR_PRIORITIES)) prios_out.push_back(0);
            }
        } else {
            if (mask.has(TR_FILES)) {
                Json fo = Json::object();
                fo["bytesCompleted"] = downloaded;
                fo["length"] = total_size;
                fo["name"] = effective_task_filename(t);
                files_out.push_back(std::move(fo));
            }
            if (mask.has(TR_FILE_STATS)) {
                Json fs = Json::object();
                fs["bytesCompleted"] = downloaded;
                fs["wanted"] = true;
                fs["priority"] = 0;
                file_stats_out.push_back(std::move(fs));
            }
            if (mask.has(TR_WANTED)) wanted_out.push_back(1);
            if (mask.has(TR_PRIORITIES)) prios_out.push_back(0);
        }
        if (mask.has(TR_FILES)) entries.emplace_back_unchecked("files", std::move(files_out));
        if (mask.has(TR_FILE_STATS)) entries.emplace_back_unchecked("fileStats", std::move(file_stats_out));
        if (mask.has(TR_WANTED)) entries.emplace_back_unchecked("wanted", std::move(wanted_out));
        if (mask.has(TR_PRIORITIES)) entries.emplace_back_unchecked("priorities", std::move(prios_out));
    }

    if (need_trackers) {
        if (mask.has(TR_TRACKERS) || mask.has(TR_TRACKER_STATS)) {
            Json trackers_out = Json::array();
            Json tracker_stats_out = Json::array();
            int64_t now_ts = now_unix();
            int64_t tidx = 0;
            if (have_tinfo) {
                for (const auto& tr : tinfo.get("trackers").as_array()) {
                    std::string url = tr.is_object() ? tr.get("url").as_string() : tr.as_string();
                    int64_t tier = tr.is_object() ? tr.get("tier").as_int(0) : 0;
                    if (url.empty()) continue;

                    if (mask.has(TR_TRACKERS)) {
                        Json to = Json::object();
                        to["id"] = tidx;
                        to["announce"] = url;
                        to["scrape"] = "";
                        to["tier"] = tier;
                        trackers_out.push_back(std::move(to));
                    }
                    if (mask.has(TR_TRACKER_STATS)) {
                        Json ts = Json::object();
                        ts["id"] = tidx;
                        ts["announce"] = url;
                        ts["scrape"] = "";
                        ts["tier"] = tier;
                        ts["announceState"] = int64_t((t.status == "downloading" || t.status == "probing") ? 1 : 0);
                        ts["hasAnnounced"] = (t.started_at > 0);
                        ts["lastAnnounceSucceeded"] = (t.status != "failed");
                        ts["lastAnnounceTime"] = int64_t(t.started_at > 0 ? t.started_at : 0);
                        ts["nextAnnounceTime"] = int64_t(t.started_at > 0 ? (now_ts + 1800) : 0);
                        ts["lastAnnounceResult"] = (t.status == "failed") ? t.error_msg : "Success";
                        ts["lastAnnouncePeerCount"] = static_cast<int64_t>(tinfo.get("peers").as_int(0));
                        ts["hasScraped"] = false;
                        ts["lastScrapeSucceeded"] = false;
                        ts["lastScrapeTime"] = int64_t(0);
                        ts["nextScrapeTime"] = int64_t(0);
                        ts["lastScrapeResult"] = "";
                        ts["scrapeState"] = int64_t(0);
                        ts["downloadCount"] = int64_t(-1);
                        ts["seederCount"] = static_cast<int64_t>(tinfo.get("seeds").as_int(0));
                        ts["leecherCount"] = static_cast<int64_t>(tinfo.get("peers").as_int(0));
                        tracker_stats_out.push_back(std::move(ts));
                    }
                    ++tidx;
                }
            }
            if (mask.has(TR_TRACKERS)) entries.emplace_back_unchecked("trackers", std::move(trackers_out));
            if (mask.has(TR_TRACKER_STATS)) entries.emplace_back_unchecked("trackerStats", std::move(tracker_stats_out));
        }
        if (mask.has(TR_TRACKER_LIST)) {
            entries.emplace_back_unchecked("trackerList",
                                           have_tinfo ? build_tracker_list_string(tinfo.get("trackers"))
                                                      : std::string());
        }
    }

    if (mask.has(TR_PEERS)) {
        Json peers_out = Json::array();
        if (have_tinfo && tinfo.get("peer_list").is_array()) {
            for (const auto& p : tinfo.get("peer_list").as_array()) {
                Json po = Json::object();
                po["address"] = p.get("address").as_string();
                po["port"] = static_cast<int64_t>(p.get("port").as_int(0));
                po["clientName"] = p.get("clientName").as_string();
                po["rateToClient"] = static_cast<int64_t>(p.get("rateToClient").as_int(0));
                po["rateToPeer"] = static_cast<int64_t>(p.get("rateToPeer").as_int(0));
                po["progress"] = safe_finite_double(p.get("progress").as_double(0.0));
                po["flagStr"] = p.get("flagStr").as_string();
                peers_out.push_back(std::move(po));
            }
        }
        entries.emplace_back_unchecked("peers", std::move(peers_out));
    }

    if (mask.has(TR_WEBSEEDS)) {
        entries.emplace_back_unchecked(
            "webseeds", (have_tinfo && tinfo.get("web_seeds").is_array()) ? tinfo.get("web_seeds") : Json::array());
    }
    if (mask.has(TR_DOWNLOAD_LIMIT)) entries.emplace_back_unchecked("downloadLimit", int64_t(0));
    if (mask.has(TR_DOWNLOAD_LIMITED)) entries.emplace_back_unchecked("downloadLimited", false);
    if (mask.has(TR_UPLOAD_LIMIT)) entries.emplace_back_unchecked("uploadLimit", int64_t(0));
    if (mask.has(TR_UPLOAD_LIMITED)) entries.emplace_back_unchecked("uploadLimited", false);
    if (mask.has(TR_SEED_RATIO_LIMIT)) entries.emplace_back_unchecked("seedRatioLimit", 0.0);
    if (mask.has(TR_SEED_RATIO_MODE)) entries.emplace_back_unchecked("seedRatioMode", int64_t(0));
    if (mask.has(TR_SEED_IDLE_LIMIT)) entries.emplace_back_unchecked("seedIdleLimit", int64_t(0));
    if (mask.has(TR_SEED_IDLE_MODE)) entries.emplace_back_unchecked("seedIdleMode", int64_t(0));
    if (mask.has(TR_HONORS_SESSION_LIMITS)) entries.emplace_back_unchecked("honorsSessionLimits", true);
    return obj;
}

Json build_aria2_status_object(const TaskRecord& t,
                               const RemoteCompatDeps& deps,
                               uint32_t mask) {
    Json obj = Json::object();
    if (mask == 0) return obj;

    const bool need_files = (mask & A2_FILES) != 0;
    const bool need_heavy = (mask & kA2HeavyMask) != 0;
    Json tinfo;
    bool have_tinfo = false;
    TorrentSummaryInfo tsum;
    bool have_sum = false;
    if (t.type == "torrent" && (need_heavy || (mask & kA2SummaryMask) != 0)) {
        if (!need_heavy && deps.get_torrent_summary) {
            if (auto s = deps.get_torrent_summary(t.id)) {
                tsum = std::move(*s);
                have_sum = true;
            }
        } else {
            uint32_t td_flags = 0;
            if (need_files) td_flags |= kTdFilesFlag;
            if (mask & A2_BITTORRENT) td_flags |= kTdTrackersFlag;
            if (mask & (A2_PIECE_LEN | A2_NUM_PIECES)) td_flags |= kTdMetaFlag;
            tinfo = deps.get_torrent_details_flags
                        ? deps.get_torrent_details_flags(t.id, t.source, td_flags)
                        : deps.get_torrent_details(t.id, t.source);
            have_tinfo = true;
        }
    }

    uint64_t total_len = t.total_bytes;
    uint64_t completed_len = t.downloaded_bytes;
    if (t.status == "completed" && total_len == 0 && completed_len > 0) total_len = completed_len;
    if (t.status == "completed" && completed_len < total_len) completed_len = total_len;

    std::string dl_dir = (mask & (A2_DIR | A2_FILES)) ? effective_task_dir(t, deps) : std::string();

    auto& entries = obj.as_object_mut();
    entries.reserve(static_cast<size_t>(std::popcount(mask)));

    if (mask & A2_GID) entries.emplace_back_unchecked("gid", task_id_to_gid(t.id));
    if (mask & A2_STATUS) entries.emplace_back_unchecked("status", task_status_to_aria2(t.status));
    if (mask & A2_TOTAL_LEN) entries.emplace_back_unchecked("totalLength", std::to_string(total_len));
    if (mask & A2_COMPLETED_LEN) entries.emplace_back_unchecked("completedLength", std::to_string(completed_len));
    if (mask & A2_UPLOAD_LEN) entries.emplace_back_unchecked("uploadLength", std::to_string(t.uploaded_bytes));
    if (mask & A2_BITFIELD) entries.emplace_back_unchecked("bitfield", "");
    if (mask & A2_DL_SPEED) {
        entries.emplace_back_unchecked("downloadSpeed", std::to_string(static_cast<int64_t>(std::max(0.0, t.speed_bps))));
    }
    if (mask & A2_UP_SPEED) {
        double up = have_sum ? tsum.upload_speed_bps
                             : (have_tinfo ? tinfo.get("upload_speed_bps").as_double(0.0) : 0.0);
        entries.emplace_back_unchecked("uploadSpeed", std::to_string(static_cast<int64_t>(std::max(0.0, up))));
    }
    if (mask & A2_VERIFIED_LEN) entries.emplace_back_unchecked("verifiedLength", "0");
    if (mask & A2_VERIFY_PENDING) entries.emplace_back_unchecked("verifyIntegrityPending", "false");
    if (t.type == "torrent") {
        if (mask & A2_INFO_HASH) {
            entries.emplace_back_unchecked(
                "infoHash", have_sum ? task_hash_from_str(t, tsum.info_hash)
                                     : (have_tinfo ? task_hash_string(t, tinfo) : task_hash_from_str(t, {})));
        }
        if (mask & A2_NUM_SEEDERS) {
            int64_t sd = have_sum ? tsum.seeds : (have_tinfo ? tinfo.get("seeds").as_int(0) : int64_t(0));
            entries.emplace_back_unchecked("numSeeders", std::to_string(sd));
        }
        if (mask & A2_SEEDER) {
            entries.emplace_back_unchecked("seeder", (t.status == "completed") ? "true" : "false");
        }
        if (mask & A2_BITTORRENT) {
            Json bt = Json::object();
            Json bt_info = Json::object();
            bt_info["name"] = t.name.empty() ? effective_task_filename(t) : t.name;
            bt["info"] = std::move(bt_info);
            if (have_tinfo) {
                Json al = Json::array();
                for (const auto& tr : tinfo.get("trackers").as_array()) {
                    std::string u = tr.is_object() ? tr.get("url").as_string() : tr.as_string();
                    if (!u.empty()) {
                        Json tier = Json::array();
                        tier.push_back(u);
                        al.push_back(std::move(tier));
                    }
                }
                if (!al.as_array().empty()) bt["announceList"] = std::move(al);
            }
            entries.emplace_back_unchecked("bittorrent", std::move(bt));
        }
    } else if (mask & A2_NUM_SEEDERS) {
        entries.emplace_back_unchecked("numSeeders", "0");
    }
    if (mask & A2_PIECE_LEN) {
        entries.emplace_back_unchecked("pieceLength",
                                       std::to_string(have_tinfo ? tinfo.get("piece_size").as_int(0) : int64_t(0)));
    }
    if (mask & A2_NUM_PIECES) {
        entries.emplace_back_unchecked("numPieces",
                                       std::to_string(have_tinfo ? tinfo.get("piece_count").as_int(0) : int64_t(0)));
    }
    if (mask & A2_CONNECTIONS) {
        int64_t conn = (t.type == "torrent")
                           ? (have_sum ? tsum.peers : (have_tinfo ? tinfo.get("peers").as_int(0) : int64_t(0)))
                           : (t.status == "downloading" ? 1 : 0);
        entries.emplace_back_unchecked("connections", std::to_string(conn));
    }
    if (mask & A2_ERROR_CODE) entries.emplace_back_unchecked("errorCode", (t.status == "failed") ? "1" : "0");
    if (mask & A2_ERROR_MSG) entries.emplace_back_unchecked("errorMessage", t.error_msg);
    if (mask & A2_DIR) entries.emplace_back_unchecked("dir", std::move(dl_dir));
    if (need_files) {
        Json files = Json::array();
        static const JsonArray kEmptyArr;
        const auto& tfiles = have_tinfo ? tinfo.get("files").as_array() : kEmptyArr;
        if (!tfiles.empty()) {
            int idx = 1;
            for (const auto& f : tfiles) {
                int64_t flen = f.get("size").as_int(0);
                int64_t fcomp = (t.status == "completed") ? flen : f.get("completed").as_int(0);
                bool fw = f.get("wanted").as_bool(true);
                std::filesystem::path full_p = std::filesystem::path(dl_dir) / f.get("path").as_string();

                Json fj = Json::object();
                fj["index"] = std::to_string(idx++);
                fj["path"] = full_p.string();
                fj["length"] = std::to_string(std::max<int64_t>(0, flen));
                fj["completedLength"] = std::to_string(std::max<int64_t>(0, fcomp));
                fj["selected"] = fw ? "true" : "false";
                fj["uris"] = Json::array();
                files.push_back(std::move(fj));
            }
        } else {
            std::filesystem::path full_p = std::filesystem::path(dl_dir) / effective_task_filename(t);
            Json uris = Json::array();
            if (!t.source.empty()) {
                Json u = Json::object();
                u["uri"] = t.source;
                u["status"] = (t.status == "downloading") ? "used" : "waiting";
                uris.push_back(std::move(u));
            }
            Json fj = Json::object();
            fj["index"] = "1";
            fj["path"] = full_p.string();
            fj["length"] = std::to_string(total_len);
            fj["completedLength"] = std::to_string(completed_len);
            fj["selected"] = "true";
            fj["uris"] = std::move(uris);
            files.push_back(std::move(fj));
        }
        entries.emplace_back_unchecked("files", std::move(files));
    }
    return obj;
}

std::string query_param(std::string_view query, std::string_view key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string_view part = (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        size_t eq = part.find('=');
        if (eq != std::string_view::npos) {
            if (url_decode(part.substr(0, eq)) == key) {
                std::string raw_v = std::string(part.substr(eq + 1));
                for (char& c : raw_v) if (c == '+') c = ' ';
                return url_decode(raw_v);
            }
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return "";
}

Json aria2_ok(const Json& id, Json result) {
    Json r = Json::object();
    r["jsonrpc"] = "2.0";
    r["id"] = id;
    r["result"] = std::move(result);
    return r;
}

Json aria2_err(const Json& id, int64_t code, const std::string& message) {
    Json e = Json::object();
    e["code"] = code;
    e["message"] = message;
    Json r = Json::object();
    r["jsonrpc"] = "2.0";
    r["id"] = id;
    r["error"] = std::move(e);
    return r;
}

const std::vector<std::string>& aria2_supported_methods() {
    static const std::vector<std::string> kMethods = {
        "aria2.addUri",
        "aria2.addTorrent",
        "aria2.remove",
        "aria2.forceRemove",
        "aria2.pause",
        "aria2.pauseAll",
        "aria2.forcePause",
        "aria2.forcePauseAll",
        "aria2.unpause",
        "aria2.unpauseAll",
        "aria2.tellStatus",
        "aria2.getUris",
        "aria2.getFiles",
        "aria2.getPeers",
        "aria2.getServers",
        "aria2.tellActive",
        "aria2.tellWaiting",
        "aria2.tellStopped",
        "aria2.changePosition",
        "aria2.changeUri",
        "aria2.changeOption",
        "aria2.getOption",
        "aria2.getGlobalOption",
        "aria2.changeGlobalOption",
        "aria2.getGlobalStat",
        "aria2.saveSession",
        "aria2.purgeDownloadResult",
        "aria2.removeDownloadResult",
        "aria2.getVersion",
        "aria2.getSessionInfo",
        "aria2.shutdown",
        "aria2.forceShutdown",
        "system.multicall",
        "system.listMethods",
        "system.listNotifications",
    };
    return kMethods;
}

Json dispatch_aria2_single(const std::string& method,
                           const JsonArray& raw_params,
                           const Json& id,
                           bool http_authed,
                           const RemoteCompatDeps& deps,
                           bool& out_is_error,
                           bool allow_nested_multicall = true) {
    out_is_error = false;

    // system.multicall carries auth per sub-call; handle before top-level auth gate.
    if (method == "system.multicall") {
        if (!allow_nested_multicall) {
            out_is_error = true;
            return aria2_err(id, -32600, "Nested system.multicall not allowed");
        }
        if (raw_params.empty() || !raw_params[0].is_array()) {
            out_is_error = true;
            return aria2_err(id, -32602, "system.multicall expects array parameter");
        }
        const Json& calls = raw_params[0];
        Json out_arr = Json::array();
        for (const auto& item : calls.as_array()) {
            std::string sub_method = item.get("methodName").as_string();
            JsonArray sub_params = item.get("params").as_array();
            bool sub_err = false;
            Json sub_resp = dispatch_aria2_single(sub_method, sub_params, Json(nullptr), http_authed, deps, sub_err, false);
            if (sub_err) {
                out_arr.push_back(sub_resp.get("error"));
            } else {
                Json wrap = Json::array();
                wrap.push_back(sub_resp.get("result"));
                out_arr.push_back(std::move(wrap));
            }
        }
        return aria2_ok(id, std::move(out_arr));
    }

    // Authenticate per call (HTTP auth OR params[0] == "token:<secret>"),
    // except system.listMethods / system.listNotifications which are public discovery methods.
    bool authed = http_authed;
    size_t param_start = 0;
    if (!raw_params.empty() && raw_params[0].is_string()) {
        const std::string& first = raw_params[0].as_string();
        if (first.starts_with("token:")) {
            if (deps.check_secret_token(first.substr(6))) {
                authed = true;
                param_start = 1;
            } else if (method != "system.listMethods" && method != "system.listNotifications") {
                out_is_error = true;
                return aria2_err(id, 1, "Unauthorized");
            } else {
                param_start = 1;
            }
        }
    }
    if (method == "system.listMethods") {
        Json arr = Json::array();
        for (const auto& m : aria2_supported_methods()) arr.push_back(m);
        return aria2_ok(id, std::move(arr));
    }
    if (method == "system.listNotifications") {
        return aria2_ok(id, Json::array());
    }
    if (!authed) {
        out_is_error = true;
        return aria2_err(id, 1, "Unauthorized");
    }

    auto arg = [&](size_t idx) -> const Json& {
        static const Json kNull;
        size_t pos = param_start + idx;
        return (pos < raw_params.size()) ? raw_params[pos] : kNull;
    };

    if (method == "aria2.getVersion") {
        Json res = Json::object();
        res["version"] = "1.37.0";
        Json feats = Json::array();
        for (const char* f : {"Async DNS", "BitTorrent", "Firefox3 Cookie", "GZip", "HTTPS", "Message Digest", "Metalink", "XML-RPC", "SFTP"}) {
            feats.push_back(f);
        }
        res["enabledFeatures"] = std::move(feats);
        return aria2_ok(id, std::move(res));
    }
    if (method == "aria2.getSessionInfo") {
        Json res = Json::object();
        res["sessionId"] = deps.get_session_id();
        return aria2_ok(id, std::move(res));
    }
    if (method == "aria2.getGlobalStat") {
        int64_t active = 0, waiting = 0, stopped = 0;
        double down_bps = 0.0, up_bps = 0.0;
        for (const auto& t : list_download_tasks(deps)) {
            if (t.status == "downloading" || t.status == "probing") {
                ++active;
                down_bps += t.speed_bps;
                up_bps += fetch_upload_speed_bps(t, deps);
            } else if (t.status == "queued" || t.status == "scheduled" || t.status == "paused") {
                ++waiting;
            } else {
                ++stopped;
            }
        }
        Json res = Json::object();
        res["downloadSpeed"] = std::to_string(static_cast<int64_t>(std::max(0.0, down_bps)));
        res["uploadSpeed"] = std::to_string(static_cast<int64_t>(std::max(0.0, up_bps)));
        res["numActive"] = std::to_string(active);
        res["numWaiting"] = std::to_string(waiting);
        res["numStopped"] = std::to_string(stopped);
        res["numStoppedTotal"] = std::to_string(stopped);
        return aria2_ok(id, std::move(res));
    }
    if (method == "aria2.addUri") {
        const Json& uris = arg(0);
        if (!uris.is_array() || uris.as_array().empty()) {
            out_is_error = true;
            return aria2_err(id, -32602, "aria2.addUri requires non-empty uris array");
        }
        std::string uri = uris.as_array().front().as_string();
        if (uri.empty()) {
            out_is_error = true;
            return aria2_err(id, -32602, "Empty URI");
        }
        const Json& opts = arg(1);
        std::string dir = opts.get("dir").as_string();
        if (dir.empty()) dir = deps.get_download_dir();
        std::string out_fn = opts.get("out").as_string();
        std::string sel = aria2_select_file_to_spec(opts.get("select-file").as_string());
        bool paused = parse_json_bool_loose(opts.get("pause"), false);
        int64_t tid = deps.enqueue_download(uri, dir, out_fn, sel, paused);
        return aria2_ok(id, task_id_to_gid(tid));
    }
    if (method == "aria2.addTorrent") {
        std::string b64 = arg(0).as_string();
        if (b64.empty()) {
            out_is_error = true;
            return aria2_err(id, -32602, "aria2.addTorrent requires base64 torrent string");
        }
        std::string raw = base64_decode(b64);
        if (raw.empty()) {
            out_is_error = true;
            return aria2_err(id, 1, "Invalid base64 torrent data");
        }
        std::string saved_path = deps.save_torrent_bytes(raw);
        if (saved_path.empty()) {
            out_is_error = true;
            return aria2_err(id, 1, "Failed to persist torrent metadata");
        }
        // Tolerate options either at arg(2) (spec: torrent, uris, options) or arg(1) if object
        const Json& opts = arg(1).is_object() ? arg(1) : arg(2);
        std::string dir = opts.get("dir").as_string();
        if (dir.empty()) dir = deps.get_download_dir();
        std::string out_fn = opts.get("out").as_string();
        std::string sel = aria2_select_file_to_spec(opts.get("select-file").as_string());
        bool paused = parse_json_bool_loose(opts.get("pause"), false);
        int64_t tid = deps.enqueue_download(saved_path, dir, out_fn, sel, paused);
        return aria2_ok(id, task_id_to_gid(tid));
    }
    if (method == "aria2.tellStatus") {
        auto tid = gid_to_task_id(arg(0).as_string());
        if (!tid) {
            out_is_error = true;
            return aria2_err(id, 1, "Invalid GID");
        }
        auto t = deps.get_task(*tid);
        if (!t || t->type == "shutdown") {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        uint32_t mask = parse_aria2_field_mask(arg(1));
        return aria2_ok(id, build_aria2_status_object(*t, deps, mask));
    }
    if (method == "aria2.tellActive") {
        uint32_t mask = parse_aria2_field_mask(arg(0));
        Json arr = Json::array();
        for (const auto& t : list_download_tasks(deps)) {
            if (t.status == "downloading" || t.status == "probing") {
                arr.push_back(build_aria2_status_object(t, deps, mask));
            }
        }
        return aria2_ok(id, std::move(arr));
    }
    if (method == "aria2.tellWaiting" || method == "aria2.tellStopped") {
        int64_t offset = arg(0).as_int(0);
        int64_t num = arg(1).as_int(1000);
        uint32_t mask = parse_aria2_field_mask(arg(2));
        bool want_waiting = (method == "aria2.tellWaiting");

        std::vector<TaskRecord> filtered;
        for (const auto& t : list_download_tasks(deps)) {
            bool is_wait = (t.status == "queued" || t.status == "scheduled" || t.status == "paused");
            bool is_stop = (t.status == "completed" || t.status == "failed" || t.status == "cancelled");
            if ((want_waiting && is_wait) || (!want_waiting && is_stop)) {
                filtered.push_back(t);
            }
        }
        if (offset < 0) {
            std::reverse(filtered.begin(), filtered.end());
            offset = (-offset) - 1;
        }
        Json arr = Json::array();
        if (num > 0 && offset < static_cast<int64_t>(filtered.size())) {
            int64_t end = std::min<int64_t>(static_cast<int64_t>(filtered.size()), offset + num);
            for (int64_t i = offset; i < end; ++i) {
                arr.push_back(build_aria2_status_object(filtered[static_cast<size_t>(i)], deps, mask));
            }
        }
        return aria2_ok(id, std::move(arr));
    }
    if (method == "aria2.getFiles") {
        auto tid = gid_to_task_id(arg(0).as_string());
        auto t = tid ? deps.get_task(*tid) : std::nullopt;
        if (!t || t->type == "shutdown") {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        Json st = build_aria2_status_object(*t, deps, A2_DIR | A2_FILES);
        return aria2_ok(id, st.get("files"));
    }
    if (method == "aria2.getUris") {
        auto tid = gid_to_task_id(arg(0).as_string());
        auto t = tid ? deps.get_task(*tid) : std::nullopt;
        if (!t || t->type == "shutdown") {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        Json uris = Json::array();
        if (!t->source.empty()) {
            Json u = Json::object();
            u["uri"] = t->source;
            u["status"] = (t->status == "downloading") ? "used" : "waiting";
            uris.push_back(std::move(u));
        }
        return aria2_ok(id, std::move(uris));
    }
    if (method == "aria2.getPeers") {
        return aria2_ok(id, Json::array());
    }
    if (method == "aria2.getServers") {
        auto tid = gid_to_task_id(arg(0).as_string());
        auto t = tid ? deps.get_task(*tid) : std::nullopt;
        if (!t || t->type == "shutdown") {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        Json out_arr = Json::array();
        if (t->type != "torrent" && !t->source.empty()) {
            Json srv = Json::object();
            srv["uri"] = t->source;
            srv["currentUri"] = t->source;
            srv["downloadSpeed"] = std::to_string(static_cast<int64_t>(std::max(0.0, t->speed_bps)));
            Json servers = Json::array();
            servers.push_back(std::move(srv));
            Json entry = Json::object();
            entry["index"] = "1";
            entry["servers"] = std::move(servers);
            out_arr.push_back(std::move(entry));
        }
        return aria2_ok(id, std::move(out_arr));
    }
    if (method == "aria2.changePosition") {
        auto tid = gid_to_task_id(arg(0).as_string());
        auto t = tid ? deps.get_task(*tid) : std::nullopt;
        if (!t || t->type == "shutdown") {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        return aria2_ok(id, int64_t(0));
    }
    if (method == "aria2.changeUri") {
        auto tid = gid_to_task_id(arg(0).as_string());
        auto t = tid ? deps.get_task(*tid) : std::nullopt;
        if (!t || t->type == "shutdown") {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        Json counts = Json::array();
        counts.push_back(int64_t(0));
        counts.push_back(int64_t(0));
        return aria2_ok(id, std::move(counts));
    }
    if (method == "aria2.saveSession") {
        return aria2_ok(id, "OK");
    }
    if (method == "aria2.pause" || method == "aria2.forcePause") {
        std::string gid = arg(0).as_string();
        auto tid = gid_to_task_id(gid);
        if (!tid || !deps.pause_task(*tid)) {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        return aria2_ok(id, task_id_to_gid(*tid));
    }
    if (method == "aria2.pauseAll" || method == "aria2.forcePauseAll") {
        for (const auto& t : list_download_tasks(deps)) {
            if (t.status == "downloading" || t.status == "queued" || t.status == "probing") {
                deps.pause_task(t.id);
            }
        }
        return aria2_ok(id, "OK");
    }
    if (method == "aria2.unpause") {
        std::string gid = arg(0).as_string();
        auto tid = gid_to_task_id(gid);
        if (!tid || !deps.resume_task(*tid)) {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        return aria2_ok(id, task_id_to_gid(*tid));
    }
    if (method == "aria2.unpauseAll") {
        for (const auto& t : list_download_tasks(deps)) {
            if (t.status == "paused" || t.status == "failed") {
                deps.resume_task(t.id);
            }
        }
        return aria2_ok(id, "OK");
    }
    if (method == "aria2.remove" || method == "aria2.forceRemove") {
        auto tid = gid_to_task_id(arg(0).as_string());
        if (!tid || !deps.cancel_task(*tid)) {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        return aria2_ok(id, task_id_to_gid(*tid));
    }
    if (method == "aria2.removeDownloadResult") {
        auto tid = gid_to_task_id(arg(0).as_string());
        if (!tid || !deps.delete_task_record(*tid)) {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        return aria2_ok(id, "OK");
    }
    if (method == "aria2.purgeDownloadResult") {
        for (const auto& t : list_download_tasks(deps)) {
            if (t.status == "completed" || t.status == "failed" || t.status == "cancelled") {
                deps.delete_task_record(t.id);
            }
        }
        return aria2_ok(id, "OK");
    }
    if (method == "aria2.getGlobalOption") {
        Json opts = Json::object();
        opts["dir"] = deps.get_download_dir();
        opts["continue"] = "true";
        opts["max-concurrent-downloads"] = "16";
        opts["max-connection-per-server"] = "16";
        opts["max-overall-download-limit"] = "0";
        opts["max-overall-upload-limit"] = "0";
        opts["split"] = "16";
        opts["seed-ratio"] = "0.0";
        opts["follow-torrent"] = "true";
        opts["bt-enable-lpd"] = "true";
        opts["enable-dht"] = deps.get_dht_enabled() ? "true" : "false";
        opts["listen-port"] = std::to_string(deps.get_listen_port());
        return aria2_ok(id, std::move(opts));
    }
    if (method == "aria2.changeGlobalOption") {
        const Json& opts = arg(0);
        if (opts.is_object() && opts.contains("dir")) {
            std::string d = opts.get("dir").as_string();
            if (!d.empty()) deps.set_download_dir(d);
        }
        return aria2_ok(id, "OK");
    }
    if (method == "aria2.getOption") {
        auto tid = gid_to_task_id(arg(0).as_string());
        auto t = tid ? deps.get_task(*tid) : std::nullopt;
        if (!t || t->type == "shutdown") {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        Json opts = Json::object();
        opts["dir"] = effective_task_dir(*t, deps);
        if (!t->output_filename.empty()) opts["out"] = t->output_filename;
        if (!t->selected_files.empty()) opts["select-file"] = t->selected_files;
        return aria2_ok(id, std::move(opts));
    }
    if (method == "aria2.changeOption") {
        auto tid = gid_to_task_id(arg(0).as_string());
        auto t = tid ? deps.get_task(*tid) : std::nullopt;
        if (!t || t->type == "shutdown") {
            out_is_error = true;
            return aria2_err(id, 1, "GID not found");
        }
        const Json& opts = arg(1);
        if (opts.is_object() && opts.contains("select-file")) {
            std::string spec = aria2_select_file_to_spec(opts.get("select-file").as_string());
            deps.set_task_selected_files(*tid, spec);
        }
        return aria2_ok(id, "OK");
    }
    if (method == "aria2.shutdown" || method == "aria2.forceShutdown") {
        deps.request_stop();
        return aria2_ok(id, "OK");
    }

    out_is_error = true;
    return aria2_err(id, -32601, "Method not found: " + method);
}

}  // namespace

std::string task_id_to_gid(int64_t id) {
    if (id < 0) id = 0;
    uint64_t u = static_cast<uint64_t>(id);
    static constexpr char kHex[] = "0123456789abcdef";
    char buf[16];
    for (int i = 15; i >= 0; --i) {
        buf[i] = kHex[u & 0xF];
        u >>= 4;
    }
    return std::string(buf, 16);
}

std::optional<int64_t> gid_to_task_id(std::string_view gid) {
    std::string s = trim(gid);
    if (s.empty() || s.size() > 16) return std::nullopt;
    bool all_hex = std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return std::isxdigit(c) != 0;
    });
    if (!all_hex) return std::nullopt;
    try {
        uint64_t v = std::stoull(s, nullptr, 16);
        if (v == 0) return std::nullopt;
        return static_cast<int64_t>(v);
    } catch (...) {
        return std::nullopt;
    }
}

std::string aria2_select_file_to_spec(std::string_view select_file) {
    std::string s = trim(select_file);
    if (s.empty()) return "";
    auto parse_pos_int = [](std::string_view tok) -> std::optional<int64_t> {
        std::string t = trim(tok);
        if (t.empty() || !std::all_of(t.begin(), t.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            return std::nullopt;
        }
        try {
            int64_t v = std::stoll(t);
            return (v >= 1) ? std::optional<int64_t>(v) : std::nullopt;
        } catch (...) {
            return std::nullopt;
        }
    };

    std::ostringstream oss;
    bool first = true;
    std::istringstream iss(s);
    std::string part;
    while (std::getline(iss, part, ',')) {
        std::string tok = trim(part);
        if (tok.empty()) continue;
        size_t dash = tok.find('-');
        if (dash != std::string::npos) {
            auto a = parse_pos_int(tok.substr(0, dash));
            auto b = parse_pos_int(tok.substr(dash + 1));
            if (a && b) {
                if (*a > *b) std::swap(*a, *b);
                if (!first) oss << ',';
                oss << (*a - 1) << '-' << (*b - 1);
                first = false;
            }
        } else if (auto n = parse_pos_int(tok)) {
            if (!first) oss << ',';
            oss << (*n - 1);
            first = false;
        }
    }
    return oss.str();
}

int task_status_to_transmission(std::string_view status) {
    if (status == "downloading" || status == "probing") return 4;
    if (status == "queued" || status == "scheduled") return 3;
    if (status == "completed") return 6;
    return 0;  // paused, cancelled, failed
}

std::string task_status_to_aria2(std::string_view status) {
    if (status == "downloading" || status == "probing") return "active";
    if (status == "queued" || status == "scheduled") return "waiting";
    if (status == "paused") return "paused";
    if (status == "completed") return "complete";
    if (status == "failed") return "error";
    if (status == "cancelled") return "removed";
    return "waiting";
}

HttpResponse handle_transmission_rpc(const HttpRequest& req, const RemoteCompatDeps& deps) {
    Json body;
    try {
        body = req.raw_body.empty() ? Json::object() : Json::parse(req.raw_body);
    } catch (const std::exception& e) {
        Json err = Json::object();
        err["result"] = std::string("invalid JSON: ") + e.what();
        return HttpResponse::json(err, 400);
    }

    bool is_jsonrpc2 = (body.get("jsonrpc").as_string() == "2.0");
    bool is_notification = is_jsonrpc2 && !body.contains("id");
    Json rpc2_id = is_notification ? Json(nullptr) : body.get("id");

    std::string method = body.get("method").as_string();
    if (is_jsonrpc2) {
        std::replace(method.begin(), method.end(), '_', '-');
    }
    static const Json kEmptyObj = Json::object();
    Json normalized_args;
    const Json& args = is_jsonrpc2
                           ? (normalized_args = normalize_tr_jsonrpc2_args(body.get("params")))
                           : (body.get("arguments").is_object() ? body.get("arguments") : kEmptyObj);

    bool has_tag = !is_jsonrpc2 && body.contains("tag");
    Json tag = has_tag ? body.get("tag") : Json(nullptr);

    auto reply = [&](const std::string& result_str, Json out_args) -> HttpResponse {
        if (is_jsonrpc2) {
            if (is_notification) {
                HttpResponse r;
                r.status_code = 204;
                r.content_type = "application/json";
                return r;
            }
            Json resp = Json::object();
            resp.as_object_mut().reserve(3);
            resp.as_object_mut().emplace_back_unchecked("jsonrpc", "2.0");
            resp.as_object_mut().emplace_back_unchecked("id", rpc2_id);
            if (result_str == "success") {
                resp.as_object_mut().emplace_back_unchecked("result", std::move(out_args));
            } else {
                Json err = Json::object();
                err.as_object_mut().reserve(2);
                err.as_object_mut().emplace_back_unchecked("code", int64_t(1));
                err.as_object_mut().emplace_back_unchecked("message", result_str);
                resp.as_object_mut().emplace_back_unchecked("error", std::move(err));
            }
            return HttpResponse::json(resp, 200);
        }
        Json resp = Json::object();
        resp.as_object_mut().reserve(3);
        resp.as_object_mut().emplace_back_unchecked("result", result_str);
        resp.as_object_mut().emplace_back_unchecked("arguments", std::move(out_args));
        if (has_tag) resp.as_object_mut().emplace_back_unchecked("tag", tag);
        return HttpResponse::json(resp, 200);
    };

    if (method == "session-get") {
        std::string dl_dir = deps.get_download_dir();
        int64_t free_bytes = 0;
        std::error_code ec;
        auto sp = std::filesystem::space(nearest_existing_dir(dl_dir), ec);
        if (!ec) free_bytes = static_cast<int64_t>(sp.available);

        Json units = Json::object();
        units["speed-bytes"] = int64_t(1000);
        Json speed_u = Json::array();
        for (const char* u : {"kB/s", "MB/s", "GB/s", "TB/s"}) speed_u.push_back(u);
        units["speed-units"] = std::move(speed_u);
        units["size-bytes"] = int64_t(1000);
        Json size_u = Json::array();
        for (const char* u : {"kB", "MB", "GB", "TB"}) size_u.push_back(u);
        units["size-units"] = std::move(size_u);
        units["memory-bytes"] = int64_t(1024);
        Json mem_u = Json::array();
        for (const char* u : {"KiB", "MiB", "GiB", "TiB"}) mem_u.push_back(u);
        units["memory-units"] = std::move(mem_u);

        Json a = Json::object();
        a["rpc-version"] = int64_t(17);
        a["rpc-version-minimum"] = int64_t(14);
        a["rpc-version-semver"] = "5.3.0";
        a["version"] = std::string("4.0.5 (flowingside ") + kVersion + ")";
        a["download-dir"] = dl_dir;
        a["download-dir-free-space"] = free_bytes;
        a["incomplete-dir"] = dl_dir;
        a["incomplete-dir-enabled"] = false;
        a["rename-partial-files"] = false;
        a["peer-port"] = static_cast<int64_t>(deps.get_listen_port());
        a["peer-port-random-on-start"] = false;
        a["port-forwarding-enabled"] = true;
        a["dht-enabled"] = deps.get_dht_enabled();
        a["pex-enabled"] = true;
        a["lpd-enabled"] = true;
        a["utp-enabled"] = true;
        a["encryption"] = "preferred";
        a["peer-limit-per-torrent"] = int64_t(200);
        a["peer-limit-global"] = int64_t(1000);
        a["speed-limit-down"] = int64_t(0);
        a["speed-limit-down-enabled"] = false;
        a["speed-limit-up"] = int64_t(0);
        a["speed-limit-up-enabled"] = false;
        a["alt-speed-enabled"] = false;
        a["alt-speed-down"] = int64_t(0);
        a["alt-speed-up"] = int64_t(0);
        a["alt-speed-time-enabled"] = false;
        a["alt-speed-time-begin"] = int64_t(540);
        a["alt-speed-time-end"] = int64_t(1020);
        a["alt-speed-time-day"] = int64_t(127);
        a["seedRatioLimit"] = 0.0;
        a["seedRatioLimited"] = false;
        a["idle-seeding-limit"] = int64_t(0);
        a["idle-seeding-limit-enabled"] = false;
        a["download-queue-enabled"] = false;
        a["download-queue-size"] = int64_t(100);
        a["seed-queue-enabled"] = false;
        a["seed-queue-size"] = int64_t(100);
        a["queue-stalled-enabled"] = false;
        a["queue-stalled-minutes"] = int64_t(30);
        a["start-added-torrents"] = true;
        a["trash-original-torrent-files"] = false;
        a["blocklist-enabled"] = false;
        a["blocklist-size"] = int64_t(0);
        a["cache-size-mb"] = int64_t(16);
        a["config-dir"] = config_dir().string();
        a["script-torrent-done-enabled"] = false;
        a["script-torrent-done-filename"] = "";
        a["units"] = std::move(units);

        // Apply any runtime session-set overrides scoped to this daemon session
        {
            std::string sid = deps.get_session_id();
            std::lock_guard<std::mutex> lk(session_overrides_mutex());
            auto it = session_overrides_store().find(sid);
            if (it != session_overrides_store().end() && it->second.is_object()) {
                for (const auto& [k, v] : it->second.as_object()) {
                    if (k != "download-dir" && a.contains(k)) {
                        a[k] = v;
                    }
                }
            }
        }

        if (args.contains("fields") && args.get("fields").is_array() && !args.get("fields").as_array().empty()) {
            Json filtered = Json::object();
            for (const auto& f : args.get("fields").as_array()) {
                if (f.is_string()) {
                    const std::string& key = f.as_string();
                    if (a.contains(key)) filtered[key] = a.get(key);
                }
            }
            return reply("success", std::move(filtered));
        }
        return reply("success", std::move(a));
    }
    if (method == "session-set") {
        if (args.is_object()) {
            if (args.contains("download-dir")) {
                std::string d = args.get("download-dir").as_string();
                if (!d.empty()) deps.set_download_dir(d);
            }
            std::string sid = deps.get_session_id();
            std::lock_guard<std::mutex> lk(session_overrides_mutex());
            Json& ov = session_overrides_store()[sid];
            if (!ov.is_object()) ov = Json::object();
            for (const auto& [k, v] : args.as_object()) {
                ov[k] = v;
            }
        }
        return reply("success", Json::object());
    }
    if (method == "session-stats") {
        int64_t active = 0, paused = 0, total = 0;
        int64_t dl_speed = 0, up_speed = 0;
        int64_t dl_total = 0, up_total = 0;
        for (const auto& t : list_download_tasks(deps)) {
            ++total;
            dl_total += static_cast<int64_t>(t.downloaded_bytes);
            up_total += static_cast<int64_t>(t.uploaded_bytes);
            if (t.status == "downloading" || t.status == "probing" || t.status == "queued") {
                ++active;
                dl_speed += static_cast<int64_t>(std::max(0.0, t.speed_bps));
                up_speed += static_cast<int64_t>(fetch_upload_speed_bps(t, deps));
            } else if (t.status == "paused" || t.status == "cancelled" || t.status == "failed") {
                ++paused;
            }
        }
        Json stats = Json::object();
        stats["uploadedBytes"] = up_total;
        stats["downloadedBytes"] = dl_total;
        stats["filesAdded"] = total;
        stats["sessionCount"] = int64_t(1);
        stats["secondsActive"] = int64_t(0);

        Json a = Json::object();
        a["activeTorrentCount"] = active;
        a["pausedTorrentCount"] = paused;
        a["torrentCount"] = total;
        a["downloadSpeed"] = dl_speed;
        a["uploadSpeed"] = up_speed;
        a["cumulative-stats"] = stats;
        a["current-stats"] = stats;
        return reply("success", std::move(a));
    }
    if (method == "free-space") {
        std::string p = args.get("path").as_string();
        if (p.empty()) p = deps.get_download_dir();
        int64_t avail = 0, total = 0;
        std::error_code ec;
        auto sp = std::filesystem::space(nearest_existing_dir(p), ec);
        if (!ec) {
            avail = static_cast<int64_t>(sp.available);
            total = static_cast<int64_t>(sp.capacity);
        }
        Json a = Json::object();
        a["path"] = p;
        a["size-bytes"] = avail;
        a["total_size"] = total;
        return reply("success", std::move(a));
    }
    if (method == "torrent-get") {
        auto all_tasks = list_download_tasks(deps);
        const Json& ids_val = args.get("ids");
        const bool match_all =
            ids_val.is_null() || (ids_val.is_string() && ids_val.as_string() == "recently-active");
        std::unordered_set<int64_t> id_set;
        if (!match_all) {
            auto ids = resolve_transmission_ids(ids_val, all_tasks, deps);
            id_set.insert(ids.begin(), ids.end());
        }

        const std::string& fmt_raw = args.get("format").as_string();
        const bool is_table = (fmt_raw.size() == 5 &&
                               (fmt_raw[0] == 't' || fmt_raw[0] == 'T') &&
                               to_lower(fmt_raw) == "table");

        TrFieldMask mask = TrFieldMask::all();
        std::vector<std::string_view> requested_fields;
        const Json& fields_json = args.get("fields");
        if (fields_json.is_array() && !fields_json.as_array().empty()) {
            const auto& farr = fields_json.as_array();
            const auto& fmap = tr_field_map();
            mask = TrFieldMask{};
            if (is_table) requested_fields.reserve(farr.size());
            for (const auto& f : farr) {
                if (!f.is_string()) continue;
                const std::string& name = f.as_string();
                auto it = fmap.find(name);
                if (it != fmap.end()) {
                    bool already = mask.has(it->second);
                    mask.set(it->second);
                    if (is_table && !already) requested_fields.push_back(name);
                }
            }
        }

        Json arr = Json::array();
        if (is_table) {
            std::vector<Json> objs;
            objs.reserve(all_tasks.size());
            int64_t qpos = 0;
            for (auto& t : all_tasks) {
                if (match_all || id_set.contains(t.id)) {
                    objs.push_back(build_transmission_torrent_object(t, qpos++, deps, mask));
                }
            }
            std::vector<std::string_view> cols;
            if (!objs.empty()) {
                if (!requested_fields.empty()) {
                    for (std::string_view col : requested_fields) {
                        if (objs[0].contains(col)) cols.push_back(col);
                    }
                } else if (!fields_json.is_array() || fields_json.as_array().empty()) {
                    for (const auto& [k, _] : objs[0].as_object()) cols.push_back(k);
                }
            } else {
                cols = requested_fields;
            }
            arr.as_array_mut().reserve(objs.size() + 1);
            Json header = Json::array();
            header.as_array_mut().reserve(cols.size());
            for (std::string_view col : cols) header.push_back(col);
            arr.push_back(std::move(header));
            for (const auto& obj : objs) {
                Json row = Json::array();
                row.as_array_mut().reserve(cols.size());
                for (std::string_view col : cols) {
                    row.push_back(obj.contains(col) ? obj.get(col) : Json(nullptr));
                }
                arr.push_back(std::move(row));
            }
        } else {
            arr.as_array_mut().reserve(all_tasks.size());
            int64_t qpos = 0;
            for (auto& t : all_tasks) {
                if (match_all || id_set.contains(t.id)) {
                    arr.push_back(build_transmission_torrent_object(t, qpos++, deps, mask));
                }
            }
        }

        Json a = Json::object();
        a.as_object_mut().reserve(2);
        a.as_object_mut().emplace_back_unchecked("torrents", std::move(arr));
        if (ids_val.is_string() && ids_val.as_string() == "recently-active") {
            a.as_object_mut().emplace_back_unchecked("removed", Json::array());
        }
        return reply("success", std::move(a));
    }
    if (method == "torrent-add") {
        std::string source;
        if (args.contains("metainfo") && !args.get("metainfo").as_string().empty()) {
            std::string raw = base64_decode(args.get("metainfo").as_string());
            if (raw.empty()) return reply("invalid metainfo base64", Json::object());
            source = deps.save_torrent_bytes(raw);
            if (source.empty()) return reply("failed to store torrent metainfo", Json::object());
        } else {
            source = args.get("filename").as_string();
        }
        if (source.empty()) return reply("no filename or metainfo specified", Json::object());

        std::string dl_dir = args.get("download-dir").as_string();
        if (dl_dir.empty()) dl_dir = deps.get_download_dir();
        bool paused = parse_json_bool_loose(args.get("paused"), false);
        auto wanted = parse_int_array(args.get("files-wanted"));
        auto unwanted = parse_int_array(args.get("files-unwanted"));
        std::string sel = build_tr_selection_spec(wanted, unwanted);

        int64_t tid = deps.enqueue_download(source, dl_dir, "", sel, paused);
        auto t = deps.get_task(tid);
        Json added = Json::object();
        added["id"] = tid;
        if (t) {
            Json tinfo = (t->type == "torrent") ? deps.get_torrent_details(t->id, t->source) : Json::object();
            added["name"] = t->name;
            added["hashString"] = task_hash_string(*t, tinfo);
        } else {
            added["name"] = derive_name_from_source(source);
            added["hashString"] = sha256_hex("fs-task-" + std::to_string(tid)).substr(0, 40);
        }
        Json a = Json::object();
        a["torrent-added"] = std::move(added);
        return reply("success", std::move(a));
    }
    if (method == "torrent-start" || method == "torrent-start-now") {
        auto all_tasks = list_download_tasks(deps);
        auto ids = resolve_transmission_ids(args.get("ids"), all_tasks, deps);
        for (int64_t id : ids) {
            auto t = deps.get_task(id);
            if (t && (t->status == "paused" || t->status == "failed" || t->status == "cancelled" || t->status == "scheduled")) {
                deps.resume_task(id);
            }
        }
        return reply("success", Json::object());
    }
    if (method == "torrent-stop") {
        auto all_tasks = list_download_tasks(deps);
        auto ids = resolve_transmission_ids(args.get("ids"), all_tasks, deps);
        for (int64_t id : ids) {
            deps.pause_task(id);
        }
        return reply("success", Json::object());
    }
    if (method == "torrent-remove") {
        auto all_tasks = list_download_tasks(deps);
        auto ids = resolve_transmission_ids(args.get("ids"), all_tasks, deps);
        bool del_data = parse_json_bool_loose(args.get("delete-local-data"), false);
        for (int64_t id : ids) {
            deps.remove_task(id, del_data);
        }
        return reply("success", Json::object());
    }
    if (method == "torrent-set") {
        auto all_tasks = list_download_tasks(deps);
        auto ids = resolve_transmission_ids(args.get("ids"), all_tasks, deps);
        bool has_w = args.contains("files-wanted");
        bool has_u = args.contains("files-unwanted");
        auto wanted = parse_int_array(args.get("files-wanted"));
        auto unwanted = parse_int_array(args.get("files-unwanted"));
        for (int64_t id : ids) {
            if (has_w || has_u) {
                if (!deps.set_torrent_files_wanted(id, wanted, unwanted)) {
                    deps.set_task_selected_files(id, build_tr_selection_spec(wanted, unwanted));
                }
            }
            if (args.contains("trackerAdd") && args.get("trackerAdd").is_array()) {
                for (const auto& u : args.get("trackerAdd").as_array()) {
                    if (u.is_string() && !u.as_string().empty()) {
                        deps.add_tracker(id, u.as_string());
                    }
                }
            }
            if (args.contains("trackerList") && args.get("trackerList").is_string()) {
                std::istringstream tlss(args.get("trackerList").as_string());
                std::string line;
                while (std::getline(tlss, line)) {
                    std::string u = trim(line);
                    if (!u.empty()) deps.add_tracker(id, u);
                }
            }
        }
        return reply("success", Json::object());
    }
    if (method == "torrent-rename-path") {
        auto all_tasks = list_download_tasks(deps);
        auto ids = resolve_transmission_ids(args.get("ids"), all_tasks, deps);
        if (ids.empty()) return reply("torrent not found", Json::object());
        Json a = Json::object();
        a["id"] = ids.front();
        a["path"] = args.get("path").as_string();
        a["name"] = args.get("name").as_string();
        return reply("success", std::move(a));
    }
    if (method == "torrent-set-location") {
        std::string loc = args.get("location").as_string();
        if (!loc.empty()) {
            auto all_tasks = list_download_tasks(deps);
            for (int64_t id : resolve_transmission_ids(args.get("ids"), all_tasks, deps)) {
                deps.set_task_location(id, loc);
            }
        }
        return reply("success", Json::object());
    }
    if (method == "torrent-reannounce") {
        auto all_tasks = list_download_tasks(deps);
        for (int64_t id : resolve_transmission_ids(args.get("ids"), all_tasks, deps)) {
            deps.reannounce_task(id);
        }
        return reply("success", Json::object());
    }
    if (method == "torrent-verify") {
        auto all_tasks = list_download_tasks(deps);
        for (int64_t id : resolve_transmission_ids(args.get("ids"), all_tasks, deps)) {
            deps.verify_task(id);
        }
        return reply("success", Json::object());
    }
    if (method == "port-test") {
        Json a = Json::object();
        a["port-is-open"] = (deps.get_listen_port() > 0);
        return reply("success", std::move(a));
    }
    if (method == "session-close") {
        deps.request_stop();
        return reply("success", Json::object());
    }

    return reply("no method name", Json::object());
}

HttpResponse handle_aria2_jsonrpc(const HttpRequest& req, const RemoteCompatDeps& deps) {
    Json parsed;
    if (req.method == "GET") {
        std::string method = query_param(req.query, "method");
        std::string id_str = query_param(req.query, "id");
        std::string params_b64 = query_param(req.query, "params");
        if (method.empty()) {
            return HttpResponse::json(aria2_err(Json(nullptr), -32600, "Missing method query parameter"), 400);
        }
        Json call = Json::object();
        call["jsonrpc"] = "2.0";
        call["method"] = method;
        if (!id_str.empty()) call["id"] = id_str;
        else call["id"] = nullptr;
        if (!params_b64.empty()) {
            try {
                call["params"] = Json::parse(base64_decode(params_b64));
            } catch (...) {
                return HttpResponse::json(aria2_err(call["id"], -32700, "Invalid base64 params JSON"), 400);
            }
        } else {
            call["params"] = Json::array();
        }
        parsed = std::move(call);
    } else {
        try {
            parsed = Json::parse(req.raw_body);
        } catch (const std::exception& e) {
            return HttpResponse::json(aria2_err(Json(nullptr), -32700, std::string("Parse error: ") + e.what()), 400);
        }
    }

    if (parsed.is_array()) {
        Json out_batch = Json::array();
        for (const auto& item : parsed.as_array()) {
            Json id = item.contains("id") ? item.get("id") : Json(nullptr);
            std::string method = item.get("method").as_string();
            JsonArray params = item.get("params").as_array();
            bool is_err = false;
            out_batch.push_back(dispatch_aria2_single(method, params, id, req.http_authed, deps, is_err));
        }
        return HttpResponse::json(out_batch, 200);
    }

    if (!parsed.is_object()) {
        return HttpResponse::json(aria2_err(Json(nullptr), -32600, "Invalid Request"), 400);
    }

    Json id = parsed.contains("id") ? parsed.get("id") : Json(nullptr);
    std::string method = parsed.get("method").as_string();
    JsonArray params = parsed.get("params").as_array();
    bool is_err = false;
    Json resp = dispatch_aria2_single(method, params, id, req.http_authed, deps, is_err);
    return HttpResponse::json(resp, is_err ? 400 : 200);
}

}  // namespace fs_app
