# flowingside

An ultra-fast, zero-hassle C++23 CLI download manager supporting BitTorrent (v1, v2, and hybrid), HTTP/HTTPS (HTTP/1.1, HTTP/2, HTTP/3), FTP/FTPS, SFTP, and HLS/DASH streams.

Designed around speed-first unconfigurable defaults, aggressive SQLite WAL caching, and non-blocking terminal behavior (automatically detaches and exits when all tasks finish).

## Key Features

- **BitTorrent Engine (`libtorrent-rasterbar 2.1.2`)**
  - Supports `.torrent` files, `.torrent` URLs, and `magnet:` URIs (BitTorrent v1, v2 / BEP 52, and hybrid torrents).
  - Peer discovery: DHT (aggressive lookups + persistent routing table), PEX, LSD, WebTorrent (`STUN`), HTTP/HTTPS/UDP trackers, and Web Seeds.
  - Automatic tracker list syncing & health scoring from `ngosang/trackerslist`, `XIU2/TrackersListCollection`, and `kris3713/UltimateBTTrackersList` (with `ETag`/`If-Modified-Since` caching).
  - Transports & NAT: TCP + µTP, IPv4 + IPv6, Protocol Encryption with plaintext fallback, automatic UPnP / NAT-PMP port mapping, and randomized free listening port selection.
  - Auto-selects `pread_disk_io` (spinning HDD / low RAM) or `mmap_disk_io` (NVMe / high RAM).
  - Selective file download (`--files` indices/ranges/globs) and fast-resume data caching.
- **Direct & Stream Engines (`libcurl` + `libssh2` + `io_uring` + `ffmpeg`)**
  - **HTTP/HTTPS/FTP/FTPS**: shared DNS/SSL session cache (`CURLSH*`), persistent `Alt-Svc` cache, HTTP/3 (`ngtcp2`/`nghttp3`) + HTTP/2 multiplexing, and **IDM-style dynamic work-stealing multi-connection segmentation**.
  - **SFTP**: native `libssh2` multi-connection segmented downloads with 480 KB pipelined reads and agent/key/password auth.
  - **HLS & DASH**: master/media `.m3u8` and `.mpd` (`SegmentTemplate`, `SegmentTimeline`, `SegmentList`, `SegmentBase`) parsing, parallel segment downloads, in-process AES-128-CBC decryption, and lossless `ffmpeg -c copy` MP4 remuxing.
  - **Disk I/O**: `fallocate` preallocation + `io_uring` coalesced async writes (automatic `pwrite` fallback).
- **Zero-Touch UX & Automation**
  - Detaches immediately without blocking the terminal and auto-exits when idle.
  - Aggressive SQLite WAL cache (`cache.db`) for torrent metadata, fast-resume, peers, trackers, URL headers, host capabilities, and stream manifests.
  - Minimal `config.toml` **only** for `[shutdown]`, `[remote]` (Basic/Bearer HTTP JSON API), and `[auto_download]` (`inotify` `.torrent` watch directories + RSS/Atom feed polling).

## Supported Operating Systems & Prebuilt Releases

Prebuilt binaries (verified via unit + E2E tests in GitHub Actions) are published on [GitHub Releases](https://github.com/ycftbwc/flowingside/releases) for:
- **Linux**: Ubuntu (`x86_64`, `arm64`), Debian (`x86_64`), Fedora (`x86_64`), Arch Linux (`x86_64`), openSUSE Tumbleweed (`x86_64`), Alpine Linux (`x86_64` musl)
- **BSD**: FreeBSD (`amd64`), OpenBSD (`amd64`), NetBSD (`amd64`)

## Build & Test

System dependencies: C++23 compiler (`g++` or `clang++`), `pkg-config`/`pkgconf`, `libtorrent-rasterbar`, `boost`, `libcurl`, `libssh2`, `sqlite3`, `pugixml`, `openssl`, `zlib`, `zstd`, `ffmpeg`, and `liburing` (optional on Linux).

```bash
# Incremental parallel build -> build/flowingside
python3 build.py

# Portable optimized release build (-O3)
python3 build.py --release

# CPU-native release build (-O3 -march=native)
python3 build.py --native

# Build & run C++ unit tests
python3 build.py --test

# Run end-to-end test suite
python3 tests/test_e2e.py
```

Or with GNU Make: `make` / `make release` / `make test`.

## Usage

```bash
# Add downloads (downloads into <cwd>/<source_name>/ by default, or <location>/<source_name>/)
flowingside add <source1> [source2 ...] [--location <dir>] [--filename <name>] [--files <spec>] [--shutdown <time>] [--schedule <time>]

# Probe & cache metadata without starting downloads
flowingside info <source1> [source2 ...]

# List tasks sorted soonest-to-finish -> longest-wait
flowingside tasks

# Edit, pause, resume, or remove tasks
flowingside edit <task_id> [--location <dir>] [--filename <name>] [--files <spec>] [--schedule <time>] [--shutdown <time>] [--add-tracker <url>]
flowingside pause <task_id | all>
flowingside resume <task_id | all>
flowingside remove <task_id...> [--delete-files]

# Daemon lifecycle & diagnostics
flowingside status
flowingside start
flowingside stop
```

Duration arguments accept `24h`, `1w`, `30m`, `1d12h`, raw seconds (`3600`), or `0`/`finish` (for `--shutdown` when all downloads complete).

## Optional Configuration (`~/.config/flowingside/config.toml`)

```toml
[shutdown]
command = "systemctl poweroff"

[remote]
enabled = false
bind = "127.0.0.1"
port = 9191
username = ""
password = ""
token = ""

[auto_download]
enabled = false
poll_interval_seconds = 300

# [[auto_download.watch_dir]]
# input = "/path/to/torrents"
# output = "/path/to/downloads"

# [[auto_download.rss_feed]]
# url = "https://example.org/feed.xml"
# output = "/path/to/rss_downloads"
# filter = "1080p"
```
