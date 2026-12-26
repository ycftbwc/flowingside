# Changelog

All notable changes to `flowingside` are documented in this file.

## [Unreleased]

### Added
- Expanded project documentation with a command reference, troubleshooting guide, and contribution workflow.

### Changed
- Improved README navigation and release discoverability.

## [2.0.0] - 2026-12-20

### Added
- **Native multi-source Soulseek P2P engine** (`slsk:<query>`, `slskalbum:<query>`, `slsk://<user>[/<path>]`):
  - Full binary little-endian Soulseek wire protocol (direct + indirect `ConnectToPeer`/`PierceFireWall` racing, zlib search/browse compression, reversed-octet IPv4).
  - Multi-source grouping, peer reliability/speed scoring, parallel multi-file downloads, automatic failover with `FileOffset` resume, and SQLite peer/search/share caches.
- **Full Android remote client compatibility** (Tremotesf, Transdroid, Aria2App, AriaNg):
  - Transmission RPC `torrent-get` `format: "table"`, complete field set, `session-get` field filtering, session-scoped `session-set` overrides, `torrent-rename-path`, ancestor walk in `free-space`, and Transmission 4.1 JSON-RPC 2.0 `snake_case` compatibility.
  - Aria2 JSON-RPC `infoHash`, `verifiedLength`/`verifyIntegrityPending`, `system.listMethods`/`listNotifications`, `aria2.getServers`, `aria2.changePosition`, `aria2.changeUri`, and `aria2.saveSession`.
- **HTTP/1.1 persistent connections (`keep-alive`)** in `RemoteApi` with `TCP_NODELAY`, pipelined request slicing, idle reaping, and zero-alloc `std::string_view` header parsing.
- **CLI enhancements**: `-v`/`--version` flag and atomic `flowingside stop` (waits for `daemon.sock` shutdown so `stop && start` never races).
- **Repeatable benchmark suite** (`tests/bench.cpp` via `python3 build.py --bench` / `make bench`).

### Performance
- **DiskWriter**: 32-slot multi-stream write coalescer (fixes 16-segment write thrashing), pooled 512 KiB buffers (zero-fill avoided), 64-slot `O(1)` `io_uring` table with batched submission, and `fdatasync`.
- **Json**: transparent `std::less<>` object map (zero-alloc `string_view` lookups), direct `std::string` serializer with `std::to_chars`, and zero-alloc `std::from_chars` number parser (~5.6× faster dump, ~1.5× faster parse).
- **CacheDB**: `PRAGMA mmap_size=64MiB`, cached prepared statements (`stmt_cache_`), and single-transaction batch upserts (`upsert_peers_batch`, `upsert_slsk_peers_batch`) (~4.9× faster reads).
- **StreamEngine**: OpenSSL 3 hardware AES-NI via `EVP_CIPHER_fetch("AES-128-CBC", "provider=default")` (with silent fallback on legacy-engine hosts), parallel HLS master playlist resolution, pooled 16 `CURL*` handles sharing `CURLSH*` + HTTP/2 multiplexing, and streaming in-order assembly (32 MiB reorder window + `.cursor` resume).
- **DirectEngine & SftpEngine**: `<60s` fresh cached probe reuse, 512 KiB multi-connection threshold, dedicated TCP windows for multi-range transfers, smart ETA/stall work-stealing, `TCP_NODELAY` + 2 MiB `SO_RCVBUF`, lock-free `std::atomic` SFTP progress tracking, and dirty-checked checkpointing.
- **TorrentEngine**: 10s batched peer harvesting, libtorrent 2.x swarm/choker/request-queue tuning, and zero deprecation warnings across libtorrent 2.0.x & 2.1.x.
- **SoulseekEngine**: `in_off` cursor (no `O(N)` memmoves), direct 256 KiB `PeerF` disk writes, `preallocate_file`, 2 MiB `SO_RCVBUF`, `O(1)` peer lookup map, reused `pollfd` buffer, batched off-hot-path DB writes, and `Z_BEST_SPEED` zlib packing.
- **Daemon**: single-pass scheduler/idle DB scan and direct `update_task_progress()` updates during steady torrent downloads.
- **Build**: `-DNDEBUG`, `-ffunction-sections -fdata-sections`, probe-verified `-Wl,--gc-sections -Wl,-O1 -Wl,--as-needed`, and optional `--lto` (`-flto=2` / `-flto=thin`).

### Refactoring & Maintenance
- Centralized `src/version.hpp`, consolidated POSIX socket/file/header helpers in `src/common.{hpp,cpp}`, deduplicated `probe_source_unified()`, decomposed `SlskSession::run_loop()` into focused methods, and replaced the 45-branch `remote_compat.cpp` key map with a static lookup table.
- Eliminated compiler warnings across `g++` and `clang++`, ensured `test_unit.cpp` compiles with `-UNDEBUG`, and added `.editorconfig` plus unit tests for interleaved `DiskWriter`, AES-128-CBC, HTTP `keep-alive`, and `CacheDB` batches.

## [1.2.0]
- Added Transmission RPC (`/transmission/rpc`) and aria2 JSON-RPC (`/jsonrpc`) protocol compatibility.

## [1.1.1]
- Added automatic `yt-dlp` fallback for 1,000+ media sites, playlists, and search queries.

## [1.1.0]
- Single-file downloads save directly without a wrapper directory.
- Added `--files` include/exclude filtering, native distro packages (`.deb`, `.rpm`, `.pkg.tar.zst`, FreeBSD `.pkg`), AUR packages (`flowingside`, `flowingside-bin`), and user-focused `README.md`.

## [1.0.0]
- Initial cross-platform release across 10 Linux and BSD targets (HTTP/HTTPS/FTP/FTPS, SFTP, BitTorrent v1/v2/hybrid, HLS/DASH streams, SQLite caching, auto-downloader, and REST API).
