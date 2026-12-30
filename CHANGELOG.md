# Changelog

All notable changes to `flowingside` are documented in this file.

## [Unreleased]

## [2.1.1] - 2026-12-30

### Fixed
- **Segmented HTTP downloads could be reported as completed with corrupt contents.** All of these now either produce a byte-exact file or fail with an error (covered by the new E2E suite 10):
  - bodies of `429`/`503` and other error responses were written into the file;
  - servers that ignore `Range`, always or occasionally, had their whole response written at each segment's offset. The download now continues over one connection;
  - connections closed early counted as finished segments;
  - resume positions could cover data that was still in memory, leaving holes after a crash. Positions are now saved only after the data has been synced to disk, on a separate thread (`SegmentCheckpointer`; also used for SFTP).
- Servers that limit parallel connections (`429`, `503`, or dropped connections) no longer fail the download: surplus connections are parked and retried sparingly, honouring `Retry-After`. A host's reduced connection count now recovers after clean downloads instead of only ever shrinking.
- A resumed download restarts when the remote file has changed, instead of mixing two versions.
- HLS/DASH: byte-range segments from servers that ignore `Range` are cut correctly, failed segments are retried with backoff, slow links no longer hit a fixed 30 s per-segment limit, and a full disk is reported.
- SFTP: a remote file that ends early, or segments left behind by failed connections, are reported instead of counting as success. One refused parallel login no longer fails the task.
- `DiskWriter` remembers a failed background write and reports it on the next call.
- Progress no longer drops when idle connections take over work.
- `build.py` rebuilds when compiler flags change instead of mixing objects from `--native`, `--release` and other modes.

### Performance
- HTTP, HLS/DASH and Soulseek downloads use far less CPU when the network is the limit: data is collected for up to 5 ms per wakeup instead of waking for every packet or two (1.27 s to 0.18 s CPU per 25 MB over HTTPS at 100 Mbit/s, same throughput).
- `flowingside stop` takes about 16 ms instead of 1 s and no longer waits for a running tracker list update; `start` takes about 50 ms instead of 120 ms.
- Resuming a mostly finished download splits the remainder across all connections.

### Tests
- `tests/test_e2e.py` accepts suite numbers (`test_e2e.py 1 4 9`), so suites can run in parallel.

## [2.1.0] - 2026-12-26

### Performance
- **StreamEngine**: runtime CPUID-dispatched 8-way pipelined AES-NI decryption (immune to host OpenSSL `afalg` issues, 4-thread parallel mode for `>=4 MiB`, in-place and `resize_and_overwrite` paths), raw POSIX `track_fd` + 16-entry segment buffer pool, and concurrent multi-track downloading (~12.6×–27.1× faster vs v2.0.0).
- **Json**: contiguous `FlatJsonObject` (`sizeof(Json)` 56B → 40B), linear raw-pointer `JsonWriteBuf` with 1-pass fused SIMD/scalar `write_escaped_string`, raw-pointer `Parser` with 128-bit Bloom duplicate-key filter, zero-alloc `parse_key_sv`, and Clinger exact fast-float parsing (~2.41× faster parse, ~2.02× faster dump, 1 alloc/doc dump).
- **DiskWriter**: raw 512 KiB slabs, bitmask `active_mask_` (`countr_zero`/`popcount`), L2-aware adaptive flush limit (128 KiB >4 streams / 512 KiB ≤4), zero-copy `pwrite` & `pwritev` scatter-gather writes, and optional `io_uring` fixed-file + 32×256 KiB fixed-buffer registration (~1.98× faster interleaved writes).
- **CacheDB**: `SQLITE_OPEN_NOMUTEX`, `SQLITE_STATIC` binds (deleted rvalue overloads), `cache_size=-32768`, `mmap_size=134217728`, `wal_autocheckpoint=4000`, `journal_size_limit=67108864`, `col_str_into()` zero-temp row decoding, and single combined query for `get_cache_stats()` (~4.01× faster progress updates, ~2.87× faster Soulseek peer ops).
- **RemoteApi & RemoteCompat**: Linux `epoll` (BSD `poll` fallback), slot-reusing `FlatHeaderMap`, empty default `content_type`, single-`send` 1536B stack fast path for small responses, 128-bit/32-bit Transmission & aria2 field bitmasks, lightweight `TorrentSummary` fast path (no peer/tracker/file stalls), and move-out `TaskRecord` strings (~3.64×–4.46× faster Transmission RPC polling; 3 allocs/req HTTP keep-alive).
- **SoulseekEngine**: stack `FastByteBuf` wire packing, zlib `memLevel=4` (L1D-resident hash clearing) + stack compress/decompress buffers, lock-free `PeerF` steady-state data path, zero-copy `recv()` into 512 KiB `f_write_buf`, `SO_RCVBUF=4 MiB`, Linux `epoll`, and `max_parallel` 8–16.
- **DirectEngine / SftpEngine / TorrentEngine / Daemon**: stopped non-probe `CURLOPT_ALTSVC` disk I/O, added `TCP_QUICKACK` + `TCP_KEEPIDLE`/`TCP_KEEPINTVL`, upfront shared SFTP DNS + `1,020,000`-byte pipelined reads + fast cipher preference, `TorrentEngine` swarm/cache tuning + atomic `WorkerHandle::done` reaper + event-driven shutdown.
- **Build & Tooling**: added `--profile` (`-g -fno-omit-frame-pointer`), 2-stage `--pgo`, `-fomit-frame-pointer`/`-fno-plt` probing, `getrusage` + gated `FLOWINGSIDE_BENCH_ALLOC=1` counters, `direct_dl_64m`/`aes128_32m_ip`/`tr_rpc_500`/`tr_rpc_sum` benchmarks, and zero warnings across GCC 16 & Clang 23.

### Fixed
- Fixed `RemoteApi::handle_conn_io()` infinite loop when HTTP POST headers and body arrive in separate TCP packets (regression test added: `remote_api_split_packet`).
- Fixed openSUSE Tumbleweed CI linking with `libboost_charconv-devel` for `libtorrent-rasterbar-devel` 2.1.3.

### Documentation
- Included PR #1 documentation improvements (`CHANGELOG.md`, `CONTRIBUTING.md`, `README.md` command reference, troubleshooting, and release discoverability).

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
