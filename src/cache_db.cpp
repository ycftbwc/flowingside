#include "cache_db.hpp"
#include "common.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <climits>
#include <stdexcept>

namespace fs_app {

namespace {
std::string col_str(sqlite3_stmt* st, int col) {
    const unsigned char* txt = sqlite3_column_text(st, col);
    int len = sqlite3_column_bytes(st, col);
    return txt ? std::string(reinterpret_cast<const char*>(txt), static_cast<size_t>(len)) : std::string();
}

inline void col_str_into(sqlite3_stmt* st, int col, std::string& dst) {
    const unsigned char* txt = sqlite3_column_text(st, col);
    int len = sqlite3_column_bytes(st, col);
    if (txt && len > 0) dst.assign(reinterpret_cast<const char*>(txt), static_cast<size_t>(len));
    else dst.clear();
}

std::vector<uint8_t> col_blob(sqlite3_stmt* st, int col) {
    const void* p = sqlite3_column_blob(st, col);
    int len = sqlite3_column_bytes(st, col);
    if (!p || len <= 0) return {};
    const auto* bp = static_cast<const uint8_t*>(p);
    return std::vector<uint8_t>(bp, bp + len);
}

void bind_str(sqlite3_stmt* st, int idx, const std::string& s) {
    sqlite3_bind_text(st, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_STATIC);
}
void bind_str(sqlite3_stmt*, int, std::string&&) = delete;

void bind_blob(sqlite3_stmt* st, int idx, const std::vector<uint8_t>& b) {
    if (b.empty()) {
        sqlite3_bind_null(st, idx);
    } else {
        sqlite3_bind_blob(st, idx, b.data(), static_cast<int>(b.size()), SQLITE_STATIC);
    }
}
void bind_blob(sqlite3_stmt*, int, std::vector<uint8_t>&&) = delete;

struct CachedStmtReset {
    sqlite3_stmt* st = nullptr;
    explicit CachedStmtReset(sqlite3_stmt* s) : st(s) {}
    ~CachedStmtReset() {
        if (st) {
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
        }
    }
};
}  // namespace

CacheDB::CacheDB(const std::filesystem::path& db_path) {
    std::error_code ec;
    std::filesystem::create_directories(db_path.parent_path(), ec);
    if (sqlite3_open_v2(db_path.c_str(), &db_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
                        nullptr) != SQLITE_OK) {
        std::string err = db_ ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
        if (db_) sqlite3_close(db_);
        db_ = nullptr;
        throw std::runtime_error("Failed to open cache DB: " + err);
    }
    exec_sql("PRAGMA journal_mode=WAL;");
    exec_sql("PRAGMA synchronous=NORMAL;");
    exec_sql("PRAGMA temp_store=MEMORY;");
    exec_sql("PRAGMA busy_timeout=5000;");
    exec_sql("PRAGMA cache_size=-32768;");
    exec_sql("PRAGMA mmap_size=134217728;");
    exec_sql("PRAGMA wal_autocheckpoint=4000;");
    exec_sql("PRAGMA journal_size_limit=67108864;");
    init_schema();
}

CacheDB::~CacheDB() {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& [_, st] : stmt_cache_) {
        if (st) sqlite3_finalize(st);
    }
    stmt_cache_.clear();
    if (db_) {
        sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

sqlite3_stmt* CacheDB::cached_stmt(const char* sql) {
    auto it = stmt_cache_.find(sql);
    if (it != stmt_cache_.end()) return it->second;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK || !st) {
        throw std::runtime_error(std::string("SQL prepare failed: ") + sqlite3_errmsg(db_));
    }
    stmt_cache_.emplace(sql, st);
    return st;
}

void CacheDB::exec_sql(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "SQL error";
        sqlite3_free(err);
        throw std::runtime_error(msg);
    }
}

void CacheDB::init_schema() {
    exec_sql(R"SQL(
        CREATE TABLE IF NOT EXISTS tasks (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            type TEXT NOT NULL,
            source TEXT NOT NULL,
            name TEXT NOT NULL,
            location TEXT NOT NULL,
            caller_cwd TEXT NOT NULL,
            output_filename TEXT NOT NULL DEFAULT '',
            selected_files TEXT NOT NULL DEFAULT '',
            status TEXT NOT NULL,
            created_at INTEGER NOT NULL,
            scheduled_at INTEGER NOT NULL DEFAULT 0,
            started_at INTEGER NOT NULL DEFAULT 0,
            finished_at INTEGER NOT NULL DEFAULT 0,
            total_bytes INTEGER NOT NULL DEFAULT 0,
            downloaded_bytes INTEGER NOT NULL DEFAULT 0,
            uploaded_bytes INTEGER NOT NULL DEFAULT 0,
            speed_bps REAL NOT NULL DEFAULT 0.0,
            eta_seconds INTEGER NOT NULL DEFAULT -1,
            error_msg TEXT NOT NULL DEFAULT '',
            meta_json TEXT NOT NULL DEFAULT '{}'
        );

        CREATE TABLE IF NOT EXISTS kv_state (
            key TEXT PRIMARY KEY,
            value BLOB,
            updated_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS torrent_meta_cache (
            info_hash TEXT PRIMARY KEY,
            info_hash_v1 TEXT NOT NULL DEFAULT '',
            info_hash_v2 TEXT NOT NULL DEFAULT '',
            source_key TEXT NOT NULL DEFAULT '',
            name TEXT NOT NULL DEFAULT '',
            version TEXT NOT NULL DEFAULT '',
            total_size INTEGER NOT NULL DEFAULT 0,
            piece_length INTEGER NOT NULL DEFAULT 0,
            num_pieces INTEGER NOT NULL DEFAULT 0,
            is_private INTEGER NOT NULL DEFAULT 0,
            files_json TEXT NOT NULL DEFAULT '[]',
            trackers_json TEXT NOT NULL DEFAULT '[]',
            web_seeds_json TEXT NOT NULL DEFAULT '[]',
            magnet_uri TEXT NOT NULL DEFAULT '',
            raw_torrent BLOB,
            resume_data BLOB,
            updated_at INTEGER NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_tmc_source ON torrent_meta_cache(source_key);

        CREATE TABLE IF NOT EXISTS discovered_peers (
            info_hash TEXT NOT NULL,
            ip TEXT NOT NULL,
            port INTEGER NOT NULL,
            source TEXT NOT NULL DEFAULT '',
            client TEXT NOT NULL DEFAULT '',
            avg_speed_bps REAL NOT NULL DEFAULT 0.0,
            success_count INTEGER NOT NULL DEFAULT 0,
            fail_count INTEGER NOT NULL DEFAULT 0,
            last_seen INTEGER NOT NULL,
            PRIMARY KEY (info_hash, ip, port)
        );

        CREATE TABLE IF NOT EXISTS trackers (
            url TEXT PRIMARY KEY,
            protocol TEXT NOT NULL,
            source_list TEXT NOT NULL DEFAULT '',
            latency_ms INTEGER NOT NULL DEFAULT 0,
            peers_returned INTEGER NOT NULL DEFAULT 0,
            seeders INTEGER NOT NULL DEFAULT 0,
            leechers INTEGER NOT NULL DEFAULT 0,
            consecutive_failures INTEGER NOT NULL DEFAULT 0,
            score REAL NOT NULL DEFAULT 50.0,
            last_announce_at INTEGER NOT NULL DEFAULT 0,
            last_success_at INTEGER NOT NULL DEFAULT 0
        );
        CREATE INDEX IF NOT EXISTS idx_trackers_score ON trackers(score DESC);

        CREATE TABLE IF NOT EXISTS tracker_list_meta (
            list_url TEXT PRIMARY KEY,
            etag TEXT NOT NULL DEFAULT '',
            last_modified TEXT NOT NULL DEFAULT '',
            last_fetched_at INTEGER NOT NULL DEFAULT 0,
            tracker_count INTEGER NOT NULL DEFAULT 0
        );

        CREATE TABLE IF NOT EXISTS url_meta_cache (
            url TEXT PRIMARY KEY,
            final_url TEXT NOT NULL DEFAULT '',
            protocol TEXT NOT NULL DEFAULT '',
            status_code INTEGER NOT NULL DEFAULT 0,
            content_length INTEGER NOT NULL DEFAULT -1,
            content_type TEXT NOT NULL DEFAULT '',
            accept_ranges INTEGER NOT NULL DEFAULT 0,
            etag TEXT NOT NULL DEFAULT '',
            last_modified TEXT NOT NULL DEFAULT '',
            filename TEXT NOT NULL DEFAULT '',
            http_version TEXT NOT NULL DEFAULT '',
            server_header TEXT NOT NULL DEFAULT '',
            resolved_ips TEXT NOT NULL DEFAULT '',
            rtt_ms REAL NOT NULL DEFAULT 0.0,
            headers_json TEXT NOT NULL DEFAULT '{}',
            probed_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS host_capabilities (
            host TEXT NOT NULL,
            port INTEGER NOT NULL,
            resolved_ips TEXT NOT NULL DEFAULT '',
            rtt_ms REAL NOT NULL DEFAULT 0.0,
            supports_h3 INTEGER NOT NULL DEFAULT 0,
            supports_h2 INTEGER NOT NULL DEFAULT 0,
            supports_range INTEGER NOT NULL DEFAULT 0,
            optimal_connections INTEGER NOT NULL DEFAULT 8,
            max_observed_bps REAL NOT NULL DEFAULT 0.0,
            alt_svc TEXT NOT NULL DEFAULT '',
            updated_at INTEGER NOT NULL,
            PRIMARY KEY (host, port)
        );

        CREATE TABLE IF NOT EXISTS stream_meta_cache (
            url TEXT PRIMARY KEY,
            stream_type TEXT NOT NULL DEFAULT '',
            duration_sec REAL NOT NULL DEFAULT 0.0,
            variants_json TEXT NOT NULL DEFAULT '[]',
            cached_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS ytdlp_meta_cache (
            source TEXT PRIMARY KEY,
            meta_json TEXT NOT NULL,
            cached_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS slsk_peers (
            username TEXT PRIMARY KEY,
            ip TEXT NOT NULL DEFAULT '',
            port INTEGER NOT NULL DEFAULT 0,
            reported_bps REAL NOT NULL DEFAULT 0.0,
            observed_bps REAL NOT NULL DEFAULT 0.0,
            success_count INTEGER NOT NULL DEFAULT 0,
            fail_count INTEGER NOT NULL DEFAULT 0,
            denied_count INTEGER NOT NULL DEFAULT 0,
            last_seen INTEGER NOT NULL DEFAULT 0,
            updated_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS slsk_search_cache (
            query TEXT PRIMARY KEY,
            results_json TEXT NOT NULL,
            cached_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS slsk_user_shares_cache (
            username TEXT PRIMARY KEY,
            files_json TEXT NOT NULL,
            cached_at INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS segment_progress (
            task_id INTEGER NOT NULL,
            seg_idx INTEGER NOT NULL,
            uri TEXT NOT NULL DEFAULT '',
            start_byte INTEGER NOT NULL,
            pos_byte INTEGER NOT NULL,
            end_byte INTEGER NOT NULL,
            status TEXT NOT NULL DEFAULT 'active',
            updated_at INTEGER NOT NULL,
            PRIMARY KEY (task_id, seg_idx)
        );

        CREATE TABLE IF NOT EXISTS rss_seen (
            feed_url TEXT NOT NULL,
            item_guid TEXT NOT NULL,
            title TEXT NOT NULL DEFAULT '',
            link TEXT NOT NULL DEFAULT '',
            task_id INTEGER NOT NULL DEFAULT 0,
            seen_at INTEGER NOT NULL,
            PRIMARY KEY (feed_url, item_guid)
        );

        CREATE TABLE IF NOT EXISTS watch_seen (
            file_path TEXT PRIMARY KEY,
            mtime INTEGER NOT NULL,
            file_size INTEGER NOT NULL,
            task_id INTEGER NOT NULL DEFAULT 0,
            seen_at INTEGER NOT NULL
        );
    )SQL");
}

int64_t CacheDB::create_task(const TaskRecord& t) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        INSERT INTO tasks (type, source, name, location, caller_cwd, output_filename,
                           selected_files, status, created_at, scheduled_at, started_at,
                           finished_at, total_bytes, downloaded_bytes, uploaded_bytes,
                           speed_bps, eta_seconds, error_msg, meta_json)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, t.type);
    bind_str(st, 2, t.source);
    bind_str(st, 3, t.name);
    bind_str(st, 4, t.location);
    bind_str(st, 5, t.caller_cwd);
    bind_str(st, 6, t.output_filename);
    bind_str(st, 7, t.selected_files);
    bind_str(st, 8, t.status);
    sqlite3_bind_int64(st, 9, t.created_at ? t.created_at : now_unix());
    sqlite3_bind_int64(st, 10, t.scheduled_at);
    sqlite3_bind_int64(st, 11, t.started_at);
    sqlite3_bind_int64(st, 12, t.finished_at);
    sqlite3_bind_int64(st, 13, static_cast<int64_t>(t.total_bytes));
    sqlite3_bind_int64(st, 14, static_cast<int64_t>(t.downloaded_bytes));
    sqlite3_bind_int64(st, 15, static_cast<int64_t>(t.uploaded_bytes));
    sqlite3_bind_double(st, 16, t.speed_bps);
    sqlite3_bind_int64(st, 17, t.eta_seconds);
    bind_str(st, 18, t.error_msg);
    bind_str(st, 19, t.meta_json);
    if (sqlite3_step(st) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
    return sqlite3_last_insert_rowid(db_);
}

bool CacheDB::update_task(const TaskRecord& t) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        UPDATE tasks SET type=?, source=?, name=?, location=?, caller_cwd=?,
            output_filename=?, selected_files=?, status=?, scheduled_at=?,
            started_at=?, finished_at=?, total_bytes=?, downloaded_bytes=?,
            uploaded_bytes=?, speed_bps=?, eta_seconds=?, error_msg=?, meta_json=?
        WHERE id=?
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, t.type);
    bind_str(st, 2, t.source);
    bind_str(st, 3, t.name);
    bind_str(st, 4, t.location);
    bind_str(st, 5, t.caller_cwd);
    bind_str(st, 6, t.output_filename);
    bind_str(st, 7, t.selected_files);
    bind_str(st, 8, t.status);
    sqlite3_bind_int64(st, 9, t.scheduled_at);
    sqlite3_bind_int64(st, 10, t.started_at);
    sqlite3_bind_int64(st, 11, t.finished_at);
    sqlite3_bind_int64(st, 12, static_cast<int64_t>(t.total_bytes));
    sqlite3_bind_int64(st, 13, static_cast<int64_t>(t.downloaded_bytes));
    sqlite3_bind_int64(st, 14, static_cast<int64_t>(t.uploaded_bytes));
    sqlite3_bind_double(st, 15, t.speed_bps);
    sqlite3_bind_int64(st, 16, t.eta_seconds);
    bind_str(st, 17, t.error_msg);
    bind_str(st, 18, t.meta_json);
    sqlite3_bind_int64(st, 19, t.id);
    if (sqlite3_step(st) != SQLITE_DONE) return false;
    return sqlite3_changes(db_) > 0;
}

bool CacheDB::update_task_progress(int64_t id, const std::string& status, uint64_t total_bytes,
                                   uint64_t downloaded_bytes, uint64_t uploaded_bytes,
                                   double speed_bps, int64_t eta_seconds,
                                   const std::string& error_msg) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        UPDATE tasks SET status=?, total_bytes=?, downloaded_bytes=?, uploaded_bytes=?,
            speed_bps=?, eta_seconds=?, error_msg=?
        WHERE id=?
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, status);
    sqlite3_bind_int64(st, 2, static_cast<int64_t>(total_bytes));
    sqlite3_bind_int64(st, 3, static_cast<int64_t>(downloaded_bytes));
    sqlite3_bind_int64(st, 4, static_cast<int64_t>(uploaded_bytes));
    sqlite3_bind_double(st, 5, speed_bps);
    sqlite3_bind_int64(st, 6, eta_seconds);
    bind_str(st, 7, error_msg);
    sqlite3_bind_int64(st, 8, id);
    return sqlite3_step(st) == SQLITE_DONE;
}

namespace {
TaskRecord row_to_task(sqlite3_stmt* st) {
    TaskRecord t;
    t.id = sqlite3_column_int64(st, 0);
    col_str_into(st, 1, t.type);
    col_str_into(st, 2, t.source);
    col_str_into(st, 3, t.name);
    col_str_into(st, 4, t.location);
    col_str_into(st, 5, t.caller_cwd);
    col_str_into(st, 6, t.output_filename);
    col_str_into(st, 7, t.selected_files);
    col_str_into(st, 8, t.status);
    t.created_at = sqlite3_column_int64(st, 9);
    t.scheduled_at = sqlite3_column_int64(st, 10);
    t.started_at = sqlite3_column_int64(st, 11);
    t.finished_at = sqlite3_column_int64(st, 12);
    t.total_bytes = static_cast<uint64_t>(sqlite3_column_int64(st, 13));
    t.downloaded_bytes = static_cast<uint64_t>(sqlite3_column_int64(st, 14));
    t.uploaded_bytes = static_cast<uint64_t>(sqlite3_column_int64(st, 15));
    t.speed_bps = sqlite3_column_double(st, 16);
    t.eta_seconds = sqlite3_column_int64(st, 17);
    col_str_into(st, 18, t.error_msg);
    col_str_into(st, 19, t.meta_json);
    return t;
}
}  // namespace

std::optional<TaskRecord> CacheDB::get_task(int64_t id) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        SELECT id, type, source, name, location, caller_cwd, output_filename, selected_files,
               status, created_at, scheduled_at, started_at, finished_at, total_bytes,
               downloaded_bytes, uploaded_bytes, speed_bps, eta_seconds, error_msg, meta_json
        FROM tasks WHERE id=?
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        return row_to_task(st);
    }
    return std::nullopt;
}

std::vector<TaskRecord> CacheDB::list_tasks() {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        SELECT id, type, source, name, location, caller_cwd, output_filename, selected_files,
               status, created_at, scheduled_at, started_at, finished_at, total_bytes,
               downloaded_bytes, uploaded_bytes, speed_bps, eta_seconds, error_msg, meta_json
        FROM tasks ORDER BY id ASC
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    std::vector<TaskRecord> out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        out.push_back(row_to_task(st));
    }
    return out;
}

bool CacheDB::delete_task(int64_t id) {
    std::lock_guard<std::mutex> lk(mu_);
    {
        static constexpr const char kDelSeg[] = "DELETE FROM segment_progress WHERE task_id=?";
        sqlite3_stmt* st = cached_stmt(kDelSeg);
        CachedStmtReset reset(st);
        sqlite3_bind_int64(st, 1, id);
        sqlite3_step(st);
    }
    static constexpr const char kDelTask[] = "DELETE FROM tasks WHERE id=?";
    sqlite3_stmt* st = cached_stmt(kDelTask);
    CachedStmtReset reset(st);
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) != SQLITE_DONE) return false;
    return sqlite3_changes(db_) > 0;
}

void CacheDB::set_kv(const std::string& key, const std::vector<uint8_t>& val) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "INSERT INTO kv_state(key, value, updated_at) VALUES(?, ?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=excluded.updated_at";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, key);
    bind_blob(st, 2, val);
    sqlite3_bind_int64(st, 3, now_unix());
    sqlite3_step(st);
}

std::optional<std::vector<uint8_t>> CacheDB::get_kv(const std::string& key) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = "SELECT value FROM kv_state WHERE key=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, key);
    if (sqlite3_step(st) == SQLITE_ROW) {
        return col_blob(st, 0);
    }
    return std::nullopt;
}

void CacheDB::upsert_torrent_meta(const TorrentMetaRecord& r) {
    std::lock_guard<std::mutex> lk(mu_);
    std::string key = !r.info_hash_v2.empty() ? r.info_hash_v2 : r.info_hash_v1;
    if (key.empty()) key = r.source_key;
    static constexpr const char kSql[] = R"SQL(
        INSERT INTO torrent_meta_cache (
            info_hash, info_hash_v1, info_hash_v2, source_key, name, version,
            total_size, piece_length, num_pieces, is_private, files_json,
            trackers_json, web_seeds_json, magnet_uri, raw_torrent, resume_data, updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(info_hash) DO UPDATE SET
            info_hash_v1=CASE WHEN excluded.info_hash_v1!='' THEN excluded.info_hash_v1 ELSE torrent_meta_cache.info_hash_v1 END,
            info_hash_v2=CASE WHEN excluded.info_hash_v2!='' THEN excluded.info_hash_v2 ELSE torrent_meta_cache.info_hash_v2 END,
            source_key=CASE WHEN excluded.source_key!='' THEN excluded.source_key ELSE torrent_meta_cache.source_key END,
            name=excluded.name,
            version=excluded.version,
            total_size=excluded.total_size,
            piece_length=excluded.piece_length,
            num_pieces=excluded.num_pieces,
            is_private=excluded.is_private,
            files_json=excluded.files_json,
            trackers_json=excluded.trackers_json,
            web_seeds_json=excluded.web_seeds_json,
            magnet_uri=excluded.magnet_uri,
            raw_torrent=COALESCE(excluded.raw_torrent, torrent_meta_cache.raw_torrent),
            resume_data=COALESCE(excluded.resume_data, torrent_meta_cache.resume_data),
            updated_at=excluded.updated_at
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, key);
    bind_str(st, 2, r.info_hash_v1);
    bind_str(st, 3, r.info_hash_v2);
    bind_str(st, 4, r.source_key);
    bind_str(st, 5, r.name);
    bind_str(st, 6, r.version);
    sqlite3_bind_int64(st, 7, static_cast<int64_t>(r.total_size));
    sqlite3_bind_int64(st, 8, r.piece_length);
    sqlite3_bind_int64(st, 9, r.num_pieces);
    sqlite3_bind_int(st, 10, r.is_private ? 1 : 0);
    bind_str(st, 11, r.files_json);
    bind_str(st, 12, r.trackers_json);
    bind_str(st, 13, r.web_seeds_json);
    bind_str(st, 14, r.magnet_uri);
    bind_blob(st, 15, r.raw_torrent);
    bind_blob(st, 16, r.resume_data);
    sqlite3_bind_int64(st, 17, r.updated_at ? r.updated_at : now_unix());
    sqlite3_step(st);
}

void CacheDB::update_torrent_resume_data(const std::string& info_hash, const std::vector<uint8_t>& resume_data) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "UPDATE torrent_meta_cache SET resume_data=?, updated_at=? "
        "WHERE info_hash=? OR info_hash_v1=? OR info_hash_v2=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_blob(st, 1, resume_data);
    sqlite3_bind_int64(st, 2, now_unix());
    bind_str(st, 3, info_hash);
    bind_str(st, 4, info_hash);
    bind_str(st, 5, info_hash);
    sqlite3_step(st);
}

namespace {
TorrentMetaRecord row_to_torrent_meta(sqlite3_stmt* st) {
    TorrentMetaRecord r;
    r.info_hash_v1 = col_str(st, 0);
    r.info_hash_v2 = col_str(st, 1);
    r.source_key = col_str(st, 2);
    r.name = col_str(st, 3);
    r.version = col_str(st, 4);
    r.total_size = static_cast<uint64_t>(sqlite3_column_int64(st, 5));
    r.piece_length = sqlite3_column_int64(st, 6);
    r.num_pieces = sqlite3_column_int64(st, 7);
    r.is_private = sqlite3_column_int(st, 8) != 0;
    r.files_json = col_str(st, 9);
    r.trackers_json = col_str(st, 10);
    r.web_seeds_json = col_str(st, 11);
    r.magnet_uri = col_str(st, 12);
    r.raw_torrent = col_blob(st, 13);
    r.resume_data = col_blob(st, 14);
    r.updated_at = sqlite3_column_int64(st, 15);
    return r;
}
}  // namespace

std::optional<TorrentMetaRecord> CacheDB::find_torrent_meta_by_hash(const std::string& info_hash) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        SELECT info_hash_v1, info_hash_v2, source_key, name, version, total_size, piece_length,
               num_pieces, is_private, files_json, trackers_json, web_seeds_json, magnet_uri,
               raw_torrent, resume_data, updated_at
        FROM torrent_meta_cache
        WHERE info_hash=? OR info_hash_v1=? OR info_hash_v2=?
        LIMIT 1
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, info_hash);
    bind_str(st, 2, info_hash);
    bind_str(st, 3, info_hash);
    if (sqlite3_step(st) == SQLITE_ROW) return row_to_torrent_meta(st);
    return std::nullopt;
}

std::optional<TorrentMetaRecord> CacheDB::find_torrent_meta_by_source(const std::string& source_key) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        SELECT info_hash_v1, info_hash_v2, source_key, name, version, total_size, piece_length,
               num_pieces, is_private, files_json, trackers_json, web_seeds_json, magnet_uri,
               raw_torrent, resume_data, updated_at
        FROM torrent_meta_cache
        WHERE source_key=?
        LIMIT 1
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, source_key);
    if (sqlite3_step(st) == SQLITE_ROW) return row_to_torrent_meta(st);
    return std::nullopt;
}

namespace {
constexpr const char kUpsertPeerSql[] = R"SQL(
    INSERT INTO discovered_peers(info_hash, ip, port, source, client, avg_speed_bps, success_count, fail_count, last_seen)
    VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?)
    ON CONFLICT(info_hash, ip, port) DO UPDATE SET
        source=CASE WHEN excluded.source!='' THEN excluded.source ELSE discovered_peers.source END,
        client=CASE WHEN excluded.client!='' THEN excluded.client ELSE discovered_peers.client END,
        avg_speed_bps=MAX(discovered_peers.avg_speed_bps, excluded.avg_speed_bps),
        success_count=discovered_peers.success_count + excluded.success_count,
        fail_count=discovered_peers.fail_count + excluded.fail_count,
        last_seen=excluded.last_seen
)SQL";

void bind_peer_row(sqlite3_stmt* st, const PeerRecord& p, int64_t default_ts) {
    bind_str(st, 1, p.info_hash);
    bind_str(st, 2, p.ip);
    sqlite3_bind_int(st, 3, p.port);
    bind_str(st, 4, p.source);
    bind_str(st, 5, p.client);
    sqlite3_bind_double(st, 6, p.avg_speed_bps);
    sqlite3_bind_int(st, 7, p.success_count);
    sqlite3_bind_int(st, 8, p.fail_count);
    sqlite3_bind_int64(st, 9, p.last_seen ? p.last_seen : default_ts);
}
}  // namespace

void CacheDB::upsert_peer(const PeerRecord& p) {
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st = cached_stmt(kUpsertPeerSql);
    CachedStmtReset reset(st);
    bind_peer_row(st, p, now_unix());
    sqlite3_step(st);
}

void CacheDB::upsert_peers_batch(const std::vector<PeerRecord>& peers) {
    if (peers.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    int64_t ts = now_unix();
    exec_sql("BEGIN IMMEDIATE;");
    try {
        sqlite3_stmt* st = cached_stmt(kUpsertPeerSql);
        for (const auto& p : peers) {
            CachedStmtReset reset(st);
            bind_peer_row(st, p, ts);
            sqlite3_step(st);
        }
        exec_sql("COMMIT;");
    } catch (...) {
        exec_sql("ROLLBACK;");
        throw;
    }
}

std::vector<PeerRecord> CacheDB::get_peers_for_hash(const std::string& info_hash, size_t limit) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT info_hash, ip, port, source, client, avg_speed_bps, success_count, fail_count, last_seen "
        "FROM discovered_peers WHERE info_hash=? ORDER BY avg_speed_bps DESC, last_seen DESC LIMIT ?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, info_hash);
    sqlite3_bind_int64(st, 2, static_cast<int64_t>(limit));
    std::vector<PeerRecord> out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        PeerRecord p;
        p.info_hash = col_str(st, 0);
        p.ip = col_str(st, 1);
        p.port = sqlite3_column_int(st, 2);
        p.source = col_str(st, 3);
        p.client = col_str(st, 4);
        p.avg_speed_bps = sqlite3_column_double(st, 5);
        p.success_count = sqlite3_column_int(st, 6);
        p.fail_count = sqlite3_column_int(st, 7);
        p.last_seen = sqlite3_column_int64(st, 8);
        out.push_back(std::move(p));
    }
    return out;
}

void CacheDB::upsert_trackers_batch(const std::vector<TrackerRecord>& trackers) {
    if (trackers.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    exec_sql("BEGIN IMMEDIATE;");
    try {
        static constexpr const char kSql[] =
            "INSERT INTO trackers(url, protocol, source_list, score) VALUES(?, ?, ?, ?) "
            "ON CONFLICT(url) DO UPDATE SET "
            "protocol=excluded.protocol, "
            "source_list=CASE WHEN excluded.source_list!='' THEN excluded.source_list ELSE trackers.source_list END";
        sqlite3_stmt* st = cached_stmt(kSql);
        for (const auto& t : trackers) {
            CachedStmtReset reset(st);
            bind_str(st, 1, t.url);
            bind_str(st, 2, t.protocol);
            bind_str(st, 3, t.source_list);
            sqlite3_bind_double(st, 4, t.score);
            sqlite3_step(st);
        }
        exec_sql("COMMIT;");
    } catch (...) {
        exec_sql("ROLLBACK;");
        throw;
    }
}

void CacheDB::record_tracker_result(const std::string& url, bool ok, int latency_ms, int peers) {
    std::lock_guard<std::mutex> lk(mu_);
    int64_t ts = now_unix();
    if (ok) {
        static constexpr const char kOkSql[] =
            "UPDATE trackers SET latency_ms=?, peers_returned=?, consecutive_failures=0, "
            "score=MIN(100.0, MAX(10.0, score * 0.6 + 50.0 + ?)), "
            "last_announce_at=?, last_success_at=? WHERE url=?";
        double bonus = std::min(40.0, peers * 0.5) - std::min(15.0, latency_ms * 0.01);
        sqlite3_stmt* st = cached_stmt(kOkSql);
        CachedStmtReset reset(st);
        sqlite3_bind_int(st, 1, latency_ms);
        sqlite3_bind_int(st, 2, peers);
        sqlite3_bind_double(st, 3, bonus);
        sqlite3_bind_int64(st, 4, ts);
        sqlite3_bind_int64(st, 5, ts);
        bind_str(st, 6, url);
        sqlite3_step(st);
    } else {
        static constexpr const char kFailSql[] =
            "UPDATE trackers SET consecutive_failures=consecutive_failures+1, "
            "score=MAX(0.0, score * 0.7 - 10.0), last_announce_at=? WHERE url=?";
        sqlite3_stmt* st = cached_stmt(kFailSql);
        CachedStmtReset reset(st);
        sqlite3_bind_int64(st, 1, ts);
        bind_str(st, 2, url);
        sqlite3_step(st);
    }
}

std::vector<TrackerRecord> CacheDB::get_best_trackers(size_t limit) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT url, protocol, source_list, latency_ms, peers_returned, seeders, leechers, "
        "consecutive_failures, score, last_announce_at, last_success_at "
        "FROM trackers WHERE consecutive_failures < 8 ORDER BY score DESC, peers_returned DESC LIMIT ?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    sqlite3_bind_int64(st, 1, static_cast<int64_t>(limit));
    std::vector<TrackerRecord> out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        TrackerRecord r;
        r.url = col_str(st, 0);
        r.protocol = col_str(st, 1);
        r.source_list = col_str(st, 2);
        r.latency_ms = sqlite3_column_int(st, 3);
        r.peers_returned = sqlite3_column_int(st, 4);
        r.seeders = sqlite3_column_int(st, 5);
        r.leechers = sqlite3_column_int(st, 6);
        r.consecutive_failures = sqlite3_column_int(st, 7);
        r.score = sqlite3_column_double(st, 8);
        r.last_announce_at = sqlite3_column_int64(st, 9);
        r.last_success_at = sqlite3_column_int64(st, 10);
        out.push_back(std::move(r));
    }
    return out;
}

void CacheDB::set_tracker_list_meta(const std::string& list_url, const std::string& etag,
                                    const std::string& last_modified, int count) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "INSERT INTO tracker_list_meta(list_url, etag, last_modified, last_fetched_at, tracker_count) "
        "VALUES(?, ?, ?, ?, ?) ON CONFLICT(list_url) DO UPDATE SET "
        "etag=excluded.etag, last_modified=excluded.last_modified, "
        "last_fetched_at=excluded.last_fetched_at, tracker_count=excluded.tracker_count";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, list_url);
    bind_str(st, 2, etag);
    bind_str(st, 3, last_modified);
    sqlite3_bind_int64(st, 4, now_unix());
    sqlite3_bind_int(st, 5, count);
    sqlite3_step(st);
}

std::optional<std::pair<std::string, std::string>> CacheDB::get_tracker_list_validators(
    const std::string& list_url, int64_t& last_fetched_at) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT etag, last_modified, last_fetched_at FROM tracker_list_meta WHERE list_url=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, list_url);
    if (sqlite3_step(st) == SQLITE_ROW) {
        last_fetched_at = sqlite3_column_int64(st, 2);
        return std::make_pair(col_str(st, 0), col_str(st, 1));
    }
    last_fetched_at = 0;
    return std::nullopt;
}

void CacheDB::upsert_url_meta(const UrlMetaRecord& r) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        INSERT INTO url_meta_cache (
            url, final_url, protocol, status_code, content_length, content_type,
            accept_ranges, etag, last_modified, filename, http_version, server_header,
            resolved_ips, rtt_ms, headers_json, probed_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(url) DO UPDATE SET
            final_url=excluded.final_url, protocol=excluded.protocol, status_code=excluded.status_code,
            content_length=excluded.content_length, content_type=excluded.content_type,
            accept_ranges=excluded.accept_ranges, etag=excluded.etag, last_modified=excluded.last_modified,
            filename=excluded.filename, http_version=excluded.http_version, server_header=excluded.server_header,
            resolved_ips=excluded.resolved_ips, rtt_ms=excluded.rtt_ms,
            headers_json=excluded.headers_json, probed_at=excluded.probed_at
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, r.url);
    bind_str(st, 2, r.final_url);
    bind_str(st, 3, r.protocol);
    sqlite3_bind_int(st, 4, r.status_code);
    sqlite3_bind_int64(st, 5, r.content_length);
    bind_str(st, 6, r.content_type);
    sqlite3_bind_int(st, 7, r.accept_ranges ? 1 : 0);
    bind_str(st, 8, r.etag);
    bind_str(st, 9, r.last_modified);
    bind_str(st, 10, r.filename);
    bind_str(st, 11, r.http_version);
    bind_str(st, 12, r.server_header);
    bind_str(st, 13, r.resolved_ips);
    sqlite3_bind_double(st, 14, r.rtt_ms);
    bind_str(st, 15, r.headers_json);
    sqlite3_bind_int64(st, 16, r.probed_at ? r.probed_at : now_unix());
    sqlite3_step(st);
}

std::optional<UrlMetaRecord> CacheDB::get_url_meta(const std::string& url) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT url, final_url, protocol, status_code, content_length, content_type, "
        "accept_ranges, etag, last_modified, filename, http_version, server_header, "
        "resolved_ips, rtt_ms, headers_json, probed_at FROM url_meta_cache WHERE url=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, url);
    if (sqlite3_step(st) == SQLITE_ROW) {
        UrlMetaRecord r;
        r.url = col_str(st, 0);
        r.final_url = col_str(st, 1);
        r.protocol = col_str(st, 2);
        r.status_code = sqlite3_column_int(st, 3);
        r.content_length = sqlite3_column_int64(st, 4);
        r.content_type = col_str(st, 5);
        r.accept_ranges = sqlite3_column_int(st, 6) != 0;
        r.etag = col_str(st, 7);
        r.last_modified = col_str(st, 8);
        r.filename = col_str(st, 9);
        r.http_version = col_str(st, 10);
        r.server_header = col_str(st, 11);
        r.resolved_ips = col_str(st, 12);
        r.rtt_ms = sqlite3_column_double(st, 13);
        r.headers_json = col_str(st, 14);
        r.probed_at = sqlite3_column_int64(st, 15);
        return r;
    }
    return std::nullopt;
}

void CacheDB::upsert_host_capability(const HostCapabilityRecord& r) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        INSERT INTO host_capabilities (
            host, port, resolved_ips, rtt_ms, supports_h3, supports_h2, supports_range,
            optimal_connections, max_observed_bps, alt_svc, updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
        ON CONFLICT(host, port) DO UPDATE SET
            resolved_ips=CASE WHEN excluded.resolved_ips!='' THEN excluded.resolved_ips ELSE host_capabilities.resolved_ips END,
            rtt_ms=CASE WHEN excluded.rtt_ms>0 THEN excluded.rtt_ms ELSE host_capabilities.rtt_ms END,
            supports_h3=MAX(host_capabilities.supports_h3, excluded.supports_h3),
            supports_h2=MAX(host_capabilities.supports_h2, excluded.supports_h2),
            supports_range=MAX(host_capabilities.supports_range, excluded.supports_range),
            optimal_connections=excluded.optimal_connections,
            max_observed_bps=MAX(host_capabilities.max_observed_bps, excluded.max_observed_bps),
            alt_svc=CASE WHEN excluded.alt_svc!='' THEN excluded.alt_svc ELSE host_capabilities.alt_svc END,
            updated_at=excluded.updated_at
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, r.host);
    sqlite3_bind_int(st, 2, r.port);
    bind_str(st, 3, r.resolved_ips);
    sqlite3_bind_double(st, 4, r.rtt_ms);
    sqlite3_bind_int(st, 5, r.supports_h3 ? 1 : 0);
    sqlite3_bind_int(st, 6, r.supports_h2 ? 1 : 0);
    sqlite3_bind_int(st, 7, r.supports_range ? 1 : 0);
    sqlite3_bind_int(st, 8, r.optimal_connections);
    sqlite3_bind_double(st, 9, r.max_observed_bps);
    bind_str(st, 10, r.alt_svc);
    sqlite3_bind_int64(st, 11, r.updated_at ? r.updated_at : now_unix());
    sqlite3_step(st);
}

std::optional<HostCapabilityRecord> CacheDB::get_host_capability(const std::string& host, int port) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT host, port, resolved_ips, rtt_ms, supports_h3, supports_h2, supports_range, "
        "optimal_connections, max_observed_bps, alt_svc, updated_at "
        "FROM host_capabilities WHERE host=? AND port=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, host);
    sqlite3_bind_int(st, 2, port);
    if (sqlite3_step(st) == SQLITE_ROW) {
        HostCapabilityRecord r;
        r.host = col_str(st, 0);
        r.port = sqlite3_column_int(st, 1);
        r.resolved_ips = col_str(st, 2);
        r.rtt_ms = sqlite3_column_double(st, 3);
        r.supports_h3 = sqlite3_column_int(st, 4) != 0;
        r.supports_h2 = sqlite3_column_int(st, 5) != 0;
        r.supports_range = sqlite3_column_int(st, 6) != 0;
        r.optimal_connections = sqlite3_column_int(st, 7);
        r.max_observed_bps = sqlite3_column_double(st, 8);
        r.alt_svc = col_str(st, 9);
        r.updated_at = sqlite3_column_int64(st, 10);
        return r;
    }
    return std::nullopt;
}

void CacheDB::upsert_stream_meta(const std::string& url, const std::string& stream_type,
                                 double duration_sec, const std::string& variants_json) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "INSERT INTO stream_meta_cache(url, stream_type, duration_sec, variants_json, cached_at) "
        "VALUES(?, ?, ?, ?, ?) ON CONFLICT(url) DO UPDATE SET "
        "stream_type=excluded.stream_type, duration_sec=excluded.duration_sec, "
        "variants_json=excluded.variants_json, cached_at=excluded.cached_at";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, url);
    bind_str(st, 2, stream_type);
    sqlite3_bind_double(st, 3, duration_sec);
    bind_str(st, 4, variants_json);
    sqlite3_bind_int64(st, 5, now_unix());
    sqlite3_step(st);
}

std::optional<Json> CacheDB::get_stream_meta(const std::string& url) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT stream_type, duration_sec, variants_json, cached_at FROM stream_meta_cache WHERE url=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, url);
    if (sqlite3_step(st) == SQLITE_ROW) {
        Json j = Json::object();
        j["url"] = url;
        j["stream_type"] = col_str(st, 0);
        j["duration_sec"] = sqlite3_column_double(st, 1);
        try {
            j["variants"] = Json::parse(col_str(st, 2));
        } catch (...) {
            j["variants"] = Json::array();
        }
        j["cached_at"] = static_cast<int64_t>(sqlite3_column_int64(st, 3));
        return j;
    }
    return std::nullopt;
}

void CacheDB::upsert_ytdlp_meta(const std::string& source, const std::string& meta_json) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "INSERT INTO ytdlp_meta_cache(source, meta_json, cached_at) "
        "VALUES(?, ?, ?) ON CONFLICT(source) DO UPDATE SET "
        "meta_json=excluded.meta_json, cached_at=excluded.cached_at";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, source);
    bind_str(st, 2, meta_json);
    sqlite3_bind_int64(st, 3, now_unix());
    sqlite3_step(st);
}

std::optional<Json> CacheDB::get_ytdlp_meta(const std::string& source) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT meta_json, cached_at FROM ytdlp_meta_cache WHERE source=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, source);
    if (sqlite3_step(st) == SQLITE_ROW) {
        try {
            Json j = Json::parse(col_str(st, 0));
            if (j.is_object()) {
                j["cached_at"] = static_cast<int64_t>(sqlite3_column_int64(st, 1));
                return j;
            }
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

namespace {
constexpr const char kUpsertSlskPeerSql[] = R"SQL(
    INSERT INTO slsk_peers(username, ip, port, reported_bps, observed_bps,
                           success_count, fail_count, denied_count, last_seen, updated_at)
    VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    ON CONFLICT(username) DO UPDATE SET
        ip=CASE WHEN excluded.ip!='' THEN excluded.ip ELSE slsk_peers.ip END,
        port=CASE WHEN excluded.port>0 THEN excluded.port ELSE slsk_peers.port END,
        reported_bps=CASE WHEN excluded.reported_bps>0 THEN excluded.reported_bps ELSE slsk_peers.reported_bps END,
        observed_bps=CASE WHEN excluded.observed_bps>0 THEN MAX(slsk_peers.observed_bps, excluded.observed_bps) ELSE slsk_peers.observed_bps END,
        success_count=slsk_peers.success_count + excluded.success_count,
        fail_count=slsk_peers.fail_count + excluded.fail_count,
        denied_count=slsk_peers.denied_count + excluded.denied_count,
        last_seen=MAX(slsk_peers.last_seen, excluded.last_seen),
        updated_at=excluded.updated_at
)SQL";

void bind_slsk_peer_row(sqlite3_stmt* st, const SlskPeerRecord& p, int64_t ts) {
    bind_str(st, 1, p.username);
    bind_str(st, 2, p.ip);
    sqlite3_bind_int(st, 3, p.port);
    sqlite3_bind_double(st, 4, p.reported_bps);
    sqlite3_bind_double(st, 5, p.observed_bps);
    sqlite3_bind_int(st, 6, p.success_count);
    sqlite3_bind_int(st, 7, p.fail_count);
    sqlite3_bind_int(st, 8, p.denied_count);
    sqlite3_bind_int64(st, 9, p.last_seen ? p.last_seen : ts);
    sqlite3_bind_int64(st, 10, ts);
}
}  // namespace

void CacheDB::upsert_slsk_peer(const SlskPeerRecord& p) {
    if (p.username.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    sqlite3_stmt* st = cached_stmt(kUpsertSlskPeerSql);
    CachedStmtReset reset(st);
    bind_slsk_peer_row(st, p, now_unix());
    sqlite3_step(st);
}

void CacheDB::upsert_slsk_peers_batch(const std::vector<SlskPeerRecord>& peers) {
    if (peers.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    int64_t ts = now_unix();
    exec_sql("BEGIN IMMEDIATE;");
    try {
        sqlite3_stmt* st = cached_stmt(kUpsertSlskPeerSql);
        for (const auto& p : peers) {
            if (p.username.empty()) continue;
            CachedStmtReset reset(st);
            bind_slsk_peer_row(st, p, ts);
            sqlite3_step(st);
        }
        exec_sql("COMMIT;");
    } catch (...) {
        exec_sql("ROLLBACK;");
        throw;
    }
}

void CacheDB::record_slsk_transfer_result(const std::string& username, bool ok, bool denied, double observed_bps) {
    SlskPeerRecord p;
    p.username = username;
    p.observed_bps = (ok && observed_bps > 0.0) ? observed_bps : 0.0;
    p.success_count = ok ? 1 : 0;
    p.fail_count = (!ok && !denied) ? 1 : 0;
    p.denied_count = denied ? 1 : 0;
    p.last_seen = now_unix();
    upsert_slsk_peer(p);
}

std::optional<SlskPeerRecord> CacheDB::get_slsk_peer(const std::string& username) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT username, ip, port, reported_bps, observed_bps, "
        "success_count, fail_count, denied_count, last_seen "
        "FROM slsk_peers WHERE username=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, username);
    if (sqlite3_step(st) == SQLITE_ROW) {
        SlskPeerRecord p;
        p.username = col_str(st, 0);
        p.ip = col_str(st, 1);
        p.port = sqlite3_column_int(st, 2);
        p.reported_bps = sqlite3_column_double(st, 3);
        p.observed_bps = sqlite3_column_double(st, 4);
        p.success_count = sqlite3_column_int(st, 5);
        p.fail_count = sqlite3_column_int(st, 6);
        p.denied_count = sqlite3_column_int(st, 7);
        p.last_seen = sqlite3_column_int64(st, 8);
        return p;
    }
    return std::nullopt;
}

void CacheDB::upsert_slsk_search_cache(const std::string& query, const std::string& results_json) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "INSERT INTO slsk_search_cache(query, results_json, cached_at) "
        "VALUES(?, ?, ?) ON CONFLICT(query) DO UPDATE SET "
        "results_json=excluded.results_json, cached_at=excluded.cached_at";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, query);
    bind_str(st, 2, results_json);
    sqlite3_bind_int64(st, 3, now_unix());
    sqlite3_step(st);
}

std::optional<Json> CacheDB::get_slsk_search_cache(const std::string& query) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT results_json, cached_at FROM slsk_search_cache WHERE query=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, query);
    if (sqlite3_step(st) == SQLITE_ROW) {
        try {
            Json j = Json::parse(col_str(st, 0));
            if (j.is_object()) {
                j["cached_at"] = static_cast<int64_t>(sqlite3_column_int64(st, 1));
                return j;
            }
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

void CacheDB::upsert_slsk_user_shares(const std::string& username, const std::string& files_json) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "INSERT INTO slsk_user_shares_cache(username, files_json, cached_at) "
        "VALUES(?, ?, ?) ON CONFLICT(username) DO UPDATE SET "
        "files_json=excluded.files_json, cached_at=excluded.cached_at";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, username);
    bind_str(st, 2, files_json);
    sqlite3_bind_int64(st, 3, now_unix());
    sqlite3_step(st);
}

std::optional<Json> CacheDB::get_slsk_user_shares(const std::string& username) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT files_json, cached_at FROM slsk_user_shares_cache WHERE username=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, username);
    if (sqlite3_step(st) == SQLITE_ROW) {
        try {
            Json j = Json::parse(col_str(st, 0));
            if (j.is_object()) {
                j["cached_at"] = static_cast<int64_t>(sqlite3_column_int64(st, 1));
                return j;
            }
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

void CacheDB::replace_segments(int64_t task_id, const std::vector<SegmentRecord>& segs) {
    std::lock_guard<std::mutex> lk(mu_);
    exec_sql("BEGIN IMMEDIATE;");
    try {
        {
            static constexpr const char kDelSql[] = "DELETE FROM segment_progress WHERE task_id=?";
            sqlite3_stmt* st = cached_stmt(kDelSql);
            CachedStmtReset reset(st);
            sqlite3_bind_int64(st, 1, task_id);
            sqlite3_step(st);
        }
        static constexpr const char kInsSql[] =
            "INSERT INTO segment_progress(task_id, seg_idx, uri, start_byte, pos_byte, end_byte, status, updated_at) "
            "VALUES(?, ?, ?, ?, ?, ?, ?, ?)";
        sqlite3_stmt* st = cached_stmt(kInsSql);
        int64_t ts = now_unix();
        for (const auto& s : segs) {
            CachedStmtReset reset(st);
            sqlite3_bind_int64(st, 1, task_id);
            sqlite3_bind_int(st, 2, s.seg_idx);
            bind_str(st, 3, s.uri);
            sqlite3_bind_int64(st, 4, static_cast<int64_t>(s.start_byte));
            sqlite3_bind_int64(st, 5, static_cast<int64_t>(s.pos_byte));
            sqlite3_bind_int64(st, 6, static_cast<int64_t>(s.end_byte));
            bind_str(st, 7, s.status);
            sqlite3_bind_int64(st, 8, ts);
            sqlite3_step(st);
        }
        exec_sql("COMMIT;");
    } catch (...) {
        exec_sql("ROLLBACK;");
        throw;
    }
}

std::vector<SegmentRecord> CacheDB::get_segments(int64_t task_id) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "SELECT task_id, seg_idx, uri, start_byte, pos_byte, end_byte, status, updated_at "
        "FROM segment_progress WHERE task_id=? ORDER BY seg_idx ASC";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    sqlite3_bind_int64(st, 1, task_id);
    std::vector<SegmentRecord> out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        SegmentRecord s;
        s.task_id = sqlite3_column_int64(st, 0);
        s.seg_idx = sqlite3_column_int(st, 1);
        s.uri = col_str(st, 2);
        s.start_byte = static_cast<uint64_t>(sqlite3_column_int64(st, 3));
        s.pos_byte = static_cast<uint64_t>(sqlite3_column_int64(st, 4));
        s.end_byte = static_cast<uint64_t>(sqlite3_column_int64(st, 5));
        s.status = col_str(st, 6);
        s.updated_at = sqlite3_column_int64(st, 7);
        out.push_back(std::move(s));
    }
    return out;
}

void CacheDB::clear_segments(int64_t task_id) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = "DELETE FROM segment_progress WHERE task_id=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    sqlite3_bind_int64(st, 1, task_id);
    sqlite3_step(st);
}

bool CacheDB::is_rss_seen(const std::string& feed_url, const std::string& guid) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = "SELECT 1 FROM rss_seen WHERE feed_url=? AND item_guid=? LIMIT 1";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, feed_url);
    bind_str(st, 2, guid);
    return sqlite3_step(st) == SQLITE_ROW;
}

void CacheDB::mark_rss_seen(const std::string& feed_url, const std::string& guid,
                            const std::string& title, const std::string& link, int64_t task_id) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "INSERT OR IGNORE INTO rss_seen(feed_url, item_guid, title, link, task_id, seen_at) "
        "VALUES(?, ?, ?, ?, ?, ?)";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, feed_url);
    bind_str(st, 2, guid);
    bind_str(st, 3, title);
    bind_str(st, 4, link);
    sqlite3_bind_int64(st, 5, task_id);
    sqlite3_bind_int64(st, 6, now_unix());
    sqlite3_step(st);
}

bool CacheDB::is_watch_seen(const std::string& path, int64_t mtime, int64_t size) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = "SELECT mtime, file_size FROM watch_seen WHERE file_path=?";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, path);
    if (sqlite3_step(st) == SQLITE_ROW) {
        return sqlite3_column_int64(st, 0) == mtime && sqlite3_column_int64(st, 1) == size;
    }
    return false;
}

void CacheDB::mark_watch_seen(const std::string& path, int64_t mtime, int64_t size, int64_t task_id) {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] =
        "INSERT INTO watch_seen(file_path, mtime, file_size, task_id, seen_at) VALUES(?, ?, ?, ?, ?) "
        "ON CONFLICT(file_path) DO UPDATE SET mtime=excluded.mtime, file_size=excluded.file_size, "
        "task_id=excluded.task_id, seen_at=excluded.seen_at";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    bind_str(st, 1, path);
    sqlite3_bind_int64(st, 2, mtime);
    sqlite3_bind_int64(st, 3, size);
    sqlite3_bind_int64(st, 4, task_id);
    sqlite3_bind_int64(st, 5, now_unix());
    sqlite3_step(st);
}

Json CacheDB::get_cache_stats() {
    std::lock_guard<std::mutex> lk(mu_);
    static constexpr const char kSql[] = R"SQL(
        SELECT
            (SELECT COUNT(*) FROM tasks),
            (SELECT COUNT(*) FROM torrent_meta_cache),
            (SELECT COUNT(*) FROM discovered_peers),
            (SELECT COUNT(*) FROM trackers),
            (SELECT COUNT(*) FROM url_meta_cache),
            (SELECT COUNT(*) FROM host_capabilities),
            (SELECT COUNT(*) FROM stream_meta_cache),
            (SELECT COUNT(*) FROM ytdlp_meta_cache),
            (SELECT COUNT(*) FROM slsk_peers),
            (SELECT COUNT(*) FROM slsk_search_cache),
            (SELECT COUNT(*) FROM slsk_user_shares_cache)
    )SQL";
    sqlite3_stmt* st = cached_stmt(kSql);
    CachedStmtReset reset(st);
    Json j = Json::object();
    bool ok = (sqlite3_step(st) == SQLITE_ROW);
    auto col_i64 = [&](int col) -> int64_t {
        return ok ? static_cast<int64_t>(sqlite3_column_int64(st, col)) : int64_t(0);
    };
    j["tasks"] = col_i64(0);
    j["torrents_cached"] = col_i64(1);
    j["peers_cached"] = col_i64(2);
    j["trackers_cached"] = col_i64(3);
    j["urls_cached"] = col_i64(4);
    j["hosts_cached"] = col_i64(5);
    j["streams_cached"] = col_i64(6);
    j["ytdlp_cached"] = col_i64(7);
    j["slsk_peers"] = col_i64(8);
    j["slsk_searches_cached"] = col_i64(9);
    j["slsk_shares_cached"] = col_i64(10);
    return j;
}

void sort_tasks_by_eta(std::vector<TaskRecord>& tasks, int64_t now_ts) {
    auto rank_key = [now_ts](const TaskRecord& t) -> std::pair<int, int64_t> {
        if (t.status == "downloading" || t.status == "probing") {
            if (t.eta_seconds >= 0) return {0, t.eta_seconds};
            return {2, INT64_MAX / 2};
        }
        if (t.status == "queued") {
            return {1, t.eta_seconds >= 0 ? t.eta_seconds : INT64_MAX / 4};
        }
        if (t.status == "scheduled") {
            int64_t rem = (t.scheduled_at > 0) ? std::max<int64_t>(0, t.scheduled_at - now_ts) : INT64_MAX / 2;
            return {1, rem};
        }
        if (t.status == "paused") return {3, t.eta_seconds >= 0 ? t.eta_seconds : INT64_MAX / 2};
        if (t.status == "completed") return {4, t.finished_at};
        return {5, t.created_at};
    };
    std::stable_sort(tasks.begin(), tasks.end(), [&](const TaskRecord& a, const TaskRecord& b) {
        auto ka = rank_key(a);
        auto kb = rank_key(b);
        if (ka != kb) return ka < kb;
        return a.id < b.id;
    });
}

}  // namespace fs_app
