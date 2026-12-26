# flowingside

**A fast, no-fuss command-line download manager for web links, torrents, magnets, SFTP, Soulseek, and video streams.**

Paste a link or `.torrent`, press Enter, and get your terminal back right away — `flowingside` runs in the background and exits cleanly as soon as your downloads finish.

[![CI & Release](https://github.com/ycftbwc/flowingside/actions/workflows/ci.yml/badge.svg)](https://github.com/ycftbwc/flowingside/actions/workflows/ci.yml)
[![Latest release](https://img.shields.io/github/v/release/ycftbwc/flowingside)](https://github.com/ycftbwc/flowingside/releases/latest)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

## Contents

- [Why flowingside](#why-flowingside)
- [Install](#install)
- [Quick Start](#quick-start)
- [Optional Settings](#optional-settings)
- [Command Reference](#command-reference)
- [Troubleshooting](#troubleshooting)
- [Contributing](#contributing)

## Why flowingside?

- **Clean folders:** Single files (links, single-file torrents, streams) save directly into your folder without creating an extra wrapper directory. Multi-file torrents automatically group their files inside their own folder.
- **Pick or skip files:** Preview what's inside any torrent first, then download only what you want or exclude junk like samples and `.nfo` files.
- **Fast by default:** Multi-connection downloads with resume support, multi-stream write coalescing, HTTP/2 & HTTP/3 connection reuse, hardware AES-NI stream decryption, automatic BitTorrent tracker updates, and zero tuning required.
- **All-in-one:** Handles `http://`, `https://`, `ftp://`, `ftps://`, `sftp://`, `magnet:`, `.torrent` files/URLs, Soulseek (`slsk:`), and `.m3u8` / `.mpd` video streams — and automatically hands off media sites (YouTube, Twitch, Vimeo, SoundCloud, etc.), embedded videos, playlists, and search queries to `yt-dlp` when installed.
- **Automation built in:** Schedule downloads for later, shut down your PC when everything finishes, watch a folder for `.torrent` files, or follow RSS feeds.

---

## Install

Download the package for your OS from the [Latest Release](https://github.com/ycftbwc/flowingside/releases/latest) (or install straight from the AUR on Arch Linux):

### Arch Linux (AUR)

```bash
# Prebuilt binary (fast install, no compiling)
yay -S flowingside-bin

# Or compile from source
yay -S flowingside
```

Or download `flowingside-<ver>-1-x86_64.pkg.tar.zst` from [Releases](https://github.com/ycftbwc/flowingside/releases/latest) and run:
```bash
sudo pacman -U ./flowingside-*-x86_64.pkg.tar.zst
```

### Ubuntu (24.04+) & Debian (13+)

Download the matching `.deb` (`ubuntu2404_amd64`, `ubuntu2404_arm64`, or `debian13_amd64`) from [Releases](https://github.com/ycftbwc/flowingside/releases/latest) and run:
```bash
sudo apt install ./flowingside_*.deb
```

### Fedora

Download `flowingside-<ver>-1.fedora.x86_64.rpm` from [Releases](https://github.com/ycftbwc/flowingside/releases/latest) and run:
```bash
sudo dnf install ./flowingside-*.fedora.x86_64.rpm
```

### openSUSE Tumbleweed

Download `flowingside-<ver>-1.opensuse.x86_64.rpm` from [Releases](https://github.com/ycftbwc/flowingside/releases/latest) and run:
```bash
sudo zypper install ./flowingside-*.opensuse.x86_64.rpm
```

### FreeBSD (`amd64`)

Download `flowingside-<ver>-freebsd-amd64.pkg` from [Releases](https://github.com/ycftbwc/flowingside/releases/latest) and run:
```sh
pkg add ./flowingside-*-freebsd-amd64.pkg
```

> **Note:** Optional tools: install `ffmpeg` (`ffmpeg-free` on Fedora) for `.m3u8` (HLS) / `.mpd` (DASH) video streams and merging high-quality video+audio, and install `yt-dlp` to automatically download from YouTube, Twitch, Vimeo, SoundCloud, and 1,000+ other media sites. Everything else works out of the box.

<details>
<summary>Alpine Linux, OpenBSD, NetBSD & standalone binaries</summary>

1. Install the runtime libraries for your OS:
   - **Alpine Linux:** `apk add libstdc++ libtorrent-rasterbar libcurl libssh2 sqlite-libs liburing pugixml libssl3 libcrypto3 zlib zstd-libs` *(optional: `ffmpeg`)*
   - **OpenBSD:** `doas pkg_add libtorrent-rasterbar boost curl libssh2 sqlite3 pugixml zstd` *(optional: `ffmpeg`)*
   - **NetBSD:** `pkgin install libtorrent-rasterbar boost-libs curl libssh2 sqlite3 pugixml zstd` *(set `export LD_LIBRARY_PATH="/usr/pkg/lib:${LD_LIBRARY_PATH:-}"` if `/usr/pkg/lib` is not in your loader path)*

2. Download the matching binary (`flowingside-linux-x86_64-alpine-musl`, `flowingside-openbsd-amd64`, `flowingside-netbsd-amd64`, etc.) and `SHA256SUMS.txt` from [Releases](https://github.com/ycftbwc/flowingside/releases/latest):
   ```bash
   ASSET="flowingside-linux-x86_64-alpine-musl"
   BASE="https://github.com/ycftbwc/flowingside/releases/latest/download"
   curl -fsSLO "$BASE/$ASSET"
   curl -fsSLO "$BASE/SHA256SUMS.txt"
   sha256sum --ignore-missing -c SHA256SUMS.txt   # On OpenBSD: compare `sha256 "$ASSET"`; NetBSD: `cksum -a sha256 "$ASSET"`
   chmod +x "$ASSET"
   sudo install -m 0755 "$ASSET" /usr/local/bin/flowingside
   ```

</details>

---

## Quick Start

### Download links, torrents, magnets, SFTP, or video streams

```bash
# Save a single file directly into your current folder
flowingside add https://example.com/archive.tar.gz

# Save a file to a specific folder with a custom name
flowingside add https://example.com/file.bin --location ~/Downloads --filename movie.mp4

# Download a magnet link or .torrent file
flowingside add "magnet:?xt=urn:btih:..."
flowingside add ~/ubuntu.torrent

# Download over SFTP or save an HLS/DASH video stream as .mp4
flowingside add sftp://user@host/path/backup.tar.zst
flowingside add https://example.com/video/playlist.m3u8 --filename clip.mp4

# Download videos, playlists, or searches automatically via yt-dlp (if installed)
flowingside add https://www.youtube.com/watch?v=... --filename talk.mp4
flowingside add "ytsearch3:linux kernel talk" --files "0"

# Search, browse, and download from Soulseek (uses best/fastest sources with automatic failover)
flowingside info "slsk:artist song flac"
flowingside add "slsk:artist song flac"
flowingside add "slskalbum:artist album flac" --files '!*.nfo,!*.jpg'
flowingside info "slsk://username"
flowingside add "slsk://username/Music/Album/01.flac"
```

- **Single file** (`https://.../archive.tar.gz`, single-file torrent, single Soulseek track, `.m3u8`/`.mpd`, SFTP, single video, or a playlist narrowed to 1 item with `--files`): saves straight to `<folder>/<filename>`.
- **Multi-file torrent / Soulseek album / multi-item playlist**: creates `<folder>/<name>/` and keeps its files together inside.

### Preview what's inside before downloading

```bash
flowingside info ~/pack.torrent
```

Example output:
```text
  name: Ubuntu-Pack
  total_size: 4512345678
  files (4):
    [0]    2.1 GiB  Ubuntu-Pack/desktop.iso
    [1]    1.9 GiB  Ubuntu-Pack/server.iso
    [2]   14.2 MiB  Ubuntu-Pack/Sample/preview.mkv
    [3]   4.00 KiB  Ubuntu-Pack/README.nfo
```

### Pick or skip specific files (`--files`)

Use `--files` to choose **only** what you want, or prefix with **`!`** (or **`^`**) to download everything **except** the files you don't want:

```bash
# Pick by file number, range, or wildcard
flowingside add ~/pack.torrent --files "0"
flowingside add ~/pack.torrent --files "0,2-3"
flowingside add ~/pack.torrent --files "*.iso"

# Skip unwanted files (everything else is downloaded!)
flowingside add ~/pack.torrent --files '!*.nfo,!Sample/*'
flowingside add ~/pack.torrent --files '!1,!3'

# Combine both: all .mkv files EXCEPT samples
flowingside add ~/pack.torrent --files '*.mkv,!*sample*'

# Tip: in bash/zsh, `^` works as a handy alias for `!` inside double quotes
flowingside add ~/pack.torrent --files "^*.nfo,^Sample/*"

# Already started downloading? Change your selection anytime:
flowingside edit 1 --files '!*.nfo,!Sample/*'
```

### Manage your downloads

```bash
# See all active, scheduled, and completed downloads
flowingside tasks

# Pause, resume, or remove tasks
flowingside pause 1
flowingside resume all
flowingside remove 1 --delete-files

# Schedule a download for later, or shut down your computer when finished
flowingside add https://example.com/big.iso --schedule 2h
flowingside add https://example.com/big.iso --shutdown finish
```

Durations accept `30m`, `2h`, `1d12h`, `1w`, raw seconds (`3600`), or `finish` (`0`) for `--shutdown` once everything completes.

---

## Optional Settings

`flowingside` works out of the box with no configuration file. If you want auto-shutdown commands, a remote HTTP control API, watch folders for `.torrent` files, or RSS auto-downloads, create `~/.config/flowingside/config.toml`:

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
# download_dir = "/home/user/Downloads"

[auto_download]
enabled = false
poll_interval_seconds = 300

# [[auto_download.watch_dir]]
# input = "/home/user/Torrents"
# output = "/home/user/Downloads"

# [[auto_download.rss_feed]]
# url = "https://example.org/feed.xml"
# output = "/home/user/Downloads"
# filter = "1080p"

# [soulseek]
# username = "your_slsk_username"
# password = "your_slsk_password"
# server = "server.slsknet.org:2242"   # default public Soulseek server (or point to a Soulfind server)
# listen_port = 0                      # 0 picks an open port automatically
```

### Soulseek multi-source downloads

Soulseek doesn't use BitTorrent tracker lists — it uses the central directory server (`server.slsknet.org:2242`) plus a peer-to-peer distributed search network. First login automatically registers a new username if it isn't taken (use a real, persistent account in `[soulseek]`, or set `FLOWINGSIDE_SLSK_USER` / `FLOWINGSIDE_SLSK_PASS`). `flowingside` automatically groups matching files across responding peers, ranks peers by free upload slots, queue length, upload speed, and locally cached transfer history, races direct + indirect (`PierceFireWall`) connections, downloads album tracks in parallel across peers, and fails over automatically with byte-offset resume if a peer denies, drops, or stalls.

### Control from Android & remote apps

When `[remote]` is enabled, `flowingside` serves three compatible endpoints on the same port:

- **Tremotesf / Transdrone / Transdroid (Transmission RPC):**
  - URL: `http://<host>:9191/transmission/rpc`
  - Auth: HTTP Basic (`username` + `password`, or any username + `token`)
  - Supports HTTP/1.1 persistent connections (`keep-alive`), Transmission 4.x `table` format, and JSON-RPC 2.0
- **Aria2App / AriaNg (aria2 JSON-RPC 2.0):**
  - URL: `http://<host>:9191/jsonrpc`
  - RPC secret: `token` (falls back to `password` if `token` is empty); CORS preflight, batch calls, and keep-alive supported
- **Native REST API:** `http://<host>:9191/api/v1/...` (`Authorization: Bearer <token>` or Basic auth)

---

## Command Reference

| Command | Description |
| --- | --- |
| `flowingside add <source> [--location <dir>] [--filename <name>] [--files <selection>] [--schedule <duration>] [--shutdown <duration>]` | Add a download and start the background daemon. |
| `flowingside info <source>` | Inspect one or more sources and, for torrents or playlists, list their files. |
| `flowingside tasks` | List active, scheduled, paused, and completed tasks. |
| `flowingside status` | Show daemon status and aggregate download information. |
| `flowingside pause <task-id\|all>` | Pause one task or every task. |
| `flowingside resume <task-id\|all>` | Resume one task or every task. |
| `flowingside edit <task-id> [--location <dir>] [--filename <name>] [--files <selection>] [--schedule <duration>] [--shutdown <duration>]` | Change task settings. |
| `flowingside remove <task-id> [--delete-files]` | Remove a task, optionally deleting downloaded files. |
| `flowingside start` | Start the daemon; it exits automatically when no work remains. |
| `flowingside stop` | Pause tasks and stop the daemon. |
| `flowingside -v`, `flowingside --version` | Print the installed version. |

Durations accept `30m`, `2h`, `1d12h`, `1w`, or raw seconds. Use `finish` or `0` with `--shutdown` to shut down when all work completes.

## Troubleshooting

- **The daemon does not start:** Run `flowingside status` and check for an existing lock or stale daemon socket in the program's data directory.
- **A download is slow or stalled:** Run `flowingside tasks` to inspect its state, then `flowingside pause <id>` followed by `flowingside resume <id>` to retry it.
- **SFTP credentials are unavailable:** Use an SSH agent or a key accessible to the running user. Supply no credentials in an `sftp://` URL unless it is safe to expose them in shell history.
- **HLS/DASH or yt-dlp downloads are missing:** Install `ffmpeg` and, for supported media-site URLs, `yt-dlp`.
- **Remote API cannot be reached:** Ensure `[remote].enabled = true`, the configured bind address is reachable, and the host firewall permits the selected port.
- **Packages fail to install:** Verify that your download is complete and that it matches the checksum in `SHA256SUMS.txt` for release archives.

<details>
<summary>Building from source (for developers)</summary>

System dependencies: C++23 compiler (`g++` or `clang++`), `pkg-config`/`pkgconf`, `libtorrent-rasterbar` (2.x), `boost`, `libcurl`, `libssh2`, `sqlite3`, `pugixml`, `openssl`, `zlib`, `zstd`, `ffmpeg` (optional runtime), `yt-dlp` (optional runtime), and `liburing` (optional on Linux).

```bash
python3 build.py --release       # Optimized portable binary (-O3 -DNDEBUG --gc-sections)
python3 build.py --native        # CPU-tuned binary (-O3 -march=native -DNDEBUG --gc-sections)
python3 build.py --release --lto # Optional LTO build (-flto=2 on GCC / -flto=thin on Clang)
python3 build.py --test          # Build & run C++ unit tests
python3 build.py --bench         # Build & run C++ micro-benchmarks
python3 tests/test_e2e.py        # Run end-to-end tests
```

</details>

## Contributing

Contributions are welcome. Please read [CONTRIBUTING.md](CONTRIBUTING.md) before opening a pull request.
