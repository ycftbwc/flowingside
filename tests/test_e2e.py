#!/usr/bin/env python3
"""Comprehensive end-to-end test suite for flowingside."""
import base64
import concurrent.futures
import hashlib
import http.server
import json
import os
import shutil
import signal
import socket
import sqlite3
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "build" / "flowingside"
TEST_ROOT = ROOT / "build" / "e2e_sandbox"


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_cli(args: list[str], env: dict[str, str], cwd: Path, check: bool = True, timeout: int = 20) -> subprocess.CompletedProcess:
    res = subprocess.run(
        [str(BIN)] + args,
        env=env,
        cwd=str(cwd),
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if check and res.returncode != 0:
        raise AssertionError(f"CLI failed: {args}\nstdout={res.stdout}\nstderr={res.stderr}")
    return res


def wait_for(fn, timeout: float = 20.0, interval: float = 0.2, desc: str = "condition"):
    t0 = time.monotonic()
    last_err = None
    while time.monotonic() - t0 < timeout:
        try:
            v = fn()
            if v:
                return v
        except Exception as e:
            last_err = e
        time.sleep(interval)
    raise AssertionError(f"Timed out waiting for {desc} (last_err={last_err})")


def make_env(home_dir: Path) -> dict[str, str]:
    env = os.environ.copy()
    env["FLOWINGSIDE_HOME"] = str(home_dir)
    env["FLOWINGSIDE_DISABLE_TRACKER_SYNC"] = "1"
    env["FLOWINGSIDE_ALLOW_LOCAL_TRACKERS"] = "1"
    env["FLOWINGSIDE_DRY_RUN_SHUTDOWN"] = "1"
    return env


class RangeHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 64

    def handle_error(self, request, client_address):
        pass


def make_range_handler(files_map: dict[str, bytes], throttle_delay: float = 0.0, range_hits: list[str] | None = None):
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _send_file(self, head_only: bool):
            path = self.path.split("?", 1)[0]
            if path not in files_map:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            data = files_map[path]
            total = len(data)
            ctype = "application/octet-stream"
            if path.endswith(".m3u8"):
                ctype = "application/vnd.apple.mpegurl"
            elif path.endswith(".mpd"):
                ctype = "application/dash+xml"
            elif path.endswith(".xml"):
                ctype = "application/rss+xml"

            rng = self.headers.get("Range")
            if rng and rng.startswith("bytes="):
                if range_hits is not None:
                    range_hits.append(rng)
                spec = rng[6:].split(",")[0]
                parts = spec.split("-")
                start = int(parts[0]) if parts[0] else 0
                end = int(parts[1]) if len(parts) > 1 and parts[1] else total - 1
                end = min(end, total - 1)
                if start > end or start >= total:
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{total}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                chunk = data[start : end + 1]
                self.send_response(206)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
                self.send_header("Content-Length", str(len(chunk)))
                self.send_header("ETag", f'"{hashlib.md5(data).hexdigest()}"')
                self.end_headers()
                if not head_only:
                    if throttle_delay > 0:
                        step = 32768
                        for i in range(0, len(chunk), step):
                            self.wfile.write(chunk[i : i + step])
                            self.wfile.flush()
                            time.sleep(throttle_delay)
                    else:
                        self.wfile.write(chunk)
                return

            self.send_response(200)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(total))
            self.send_header("ETag", f'"{hashlib.md5(data).hexdigest()}"')
            self.end_headers()
            if not head_only:
                if throttle_delay > 0:
                    step = 32768
                    for i in range(0, len(data), step):
                        self.wfile.write(data[i : i + step])
                        self.wfile.flush()
                        time.sleep(throttle_delay)
                else:
                    self.wfile.write(data)

        def do_HEAD(self):
            self._send_file(head_only=True)

        def do_GET(self):
            self._send_file(head_only=False)

    return Handler


def test_1_start_and_auto_exit(home: Path, work: Path):
    env = make_env(home)
    t0 = time.monotonic()
    res = run_cli(["start"], env, work)
    dt = time.monotonic() - t0
    assert dt < 5.0, f"start blocked terminal for {dt:.2f}s"

    sock = home / "run" / "daemon.sock"
    wait_for(lambda: not sock.exists(), timeout=8.0, desc="daemon auto-exit on idle")
    print("[PASS] E2E 1: detached start & auto-exit when idle")


def test_2_http_segmented_and_dir_rules(home: Path, work: Path):
    env = make_env(home)
    payload = os.urandom(4 * 1024 * 1024 + 12345)  # ~4 MiB
    expected_sha = hashlib.sha256(payload).hexdigest()
    range_hits: list[str] = []

    port = free_port()
    srv = RangeHTTPServer(("127.0.0.1", port), make_range_handler({"/bigfile.bin": payload}, range_hits=range_hits))
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        # 2a: Default location (single file -> CWD/<file>, NO wrapper directory)
        cwd_dir = work / "cwd_dl"
        cwd_dir.mkdir(parents=True, exist_ok=True)
        t0 = time.monotonic()
        run_cli(["add", f"http://127.0.0.1:{port}/bigfile.bin"], env, cwd_dir)
        assert time.monotonic() - t0 < 5.0, "add blocked terminal"

        out1 = cwd_dir / "bigfile.bin"
        try:
            wait_for(lambda: out1.is_file() and hashlib.sha256(out1.read_bytes()).hexdigest() == expected_sha,
                     timeout=15.0, desc="HTTP segmented default-dir download")
        except AssertionError:
            tr = run_cli(["tasks", "--json"], env, work, check=False)
            print("E2E2 DEBUG range_hits:", range_hits, flush=True)
            print("E2E2 DEBUG tasks:", tr.stdout, tr.stderr, flush=True)
            log_p = home / "state" / "daemon.log"
            if log_p.exists():
                print("E2E2 DEBUG daemon.log tail:", log_p.read_text()[-1500:], flush=True)
            raise
        assert len(range_hits) >= 2, f"Expected multi-range segmented requests, got {range_hits}"

        # 2b: Explicit --location and --filename (single file directly inside custom_loc)
        custom_loc = work / "custom_loc"
        custom_loc.mkdir(parents=True, exist_ok=True)
        run_cli(["add", f"http://127.0.0.1:{port}/bigfile.bin", "--location", str(custom_loc), "--filename", "renamed.dat"], env, work)
        out2 = custom_loc / "renamed.dat"
        wait_for(lambda: out2.is_file() and hashlib.sha256(out2.read_bytes()).hexdigest() == expected_sha,
                 timeout=15.0, desc="HTTP segmented custom location & filename")
        assert not (custom_loc / "bigfile.bin").exists()

        # Wait for daemon auto-exit
        wait_for(lambda: not (home / "run" / "daemon.sock").exists(), timeout=8.0, desc="auto-exit after HTTP downloads")
        print(f"[PASS] E2E 2: HTTP segmented download ({len(range_hits)} range reqs) & single-file direct-dir/filename rules")
    finally:
        srv.shutdown()
        srv.server_close()


def test_3_pause_resume_and_info_cache(home: Path, work: Path):
    env = make_env(home)
    payload = os.urandom(2 * 1024 * 1024 + 777)
    expected_sha = hashlib.sha256(payload).hexdigest()
    port = free_port()
    srv = RangeHTTPServer(("127.0.0.1", port), make_range_handler({"/slow.bin": payload}, throttle_delay=0.12))
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        url = f"http://127.0.0.1:{port}/slow.bin"
        # First info -> live, second info -> cached
        r1 = json.loads(run_cli(["info", url, "--json"], env, work).stdout)
        assert len(r1) == 1 and r1[0]["cache_hit"] is False and r1[0]["content_length"] == len(payload)
        r2 = json.loads(run_cli(["info", url, "--json"], env, work).stdout)
        assert r2[0]["cache_hit"] is True

        dl_dir = work / "pause_dl"
        dl_dir.mkdir(parents=True, exist_ok=True)
        add_res = json.loads(run_cli(["add", url, "--location", str(dl_dir), "--json"], env, work).stdout)
        tid = add_res["created_ids"][0]
        time.sleep(0.4)

        run_cli(["pause", str(tid)], env, work)
        tasks_j = json.loads(run_cli(["tasks", "--json"], env, work).stdout)
        tmap = {x["id"]: x for x in tasks_j["tasks"]}
        assert tmap[tid]["status"] == "paused", f"Expected paused, got {tmap[tid]}"

        run_cli(["resume", str(tid)], env, work)
        out_f = dl_dir / "slow.bin"
        wait_for(lambda: (
            json.loads(run_cli(["tasks", "--json"], env, work).stdout)["tasks"]
        ) and any(x["id"] == tid and x["status"] == "completed" for x in json.loads(run_cli(["tasks", "--json"], env, work).stdout)["tasks"]),
                 timeout=20.0, desc="resumed download completion")
        assert out_f.is_file() and hashlib.sha256(out_f.read_bytes()).hexdigest() == expected_sha
        wait_for(lambda: not (home / "run" / "daemon.sock").exists(), timeout=8.0, desc="auto-exit after resume")
        print("[PASS] E2E 3: pause/resume & info aggressive caching")
    finally:
        srv.shutdown()
        srv.server_close()


def bencode(v) -> bytes:
    if isinstance(v, int):
        return f"i{v}e".encode()
    if isinstance(v, bytes):
        return f"{len(v)}:".encode() + v
    if isinstance(v, str):
        b = v.encode()
        return f"{len(b)}:".encode() + b
    if isinstance(v, list):
        return b"l" + b"".join(bencode(x) for x in v) + b"e"
    if isinstance(v, dict):
        items = sorted((k.encode() if isinstance(k, str) else k, val) for k, val in v.items())
        return b"d" + b"".join(bencode(k) + bencode(val) for k, val in items) + b"e"
    raise TypeError(type(v))


def make_v1_torrent_pure_python(bundle_name: str, files: list[tuple[str, bytes]], out_path: Path, piece_len: int = 16384):
    blob = b"".join(data for _, data in files)
    pieces = b"".join(hashlib.sha1(blob[i : i + piece_len]).digest() for i in range(0, len(blob), piece_len))
    info = {
        "name": bundle_name,
        "piece length": piece_len,
        "pieces": pieces,
    }
    if len(files) == 1:
        info["length"] = len(files[0][1])
    else:
        info["files"] = [{"length": len(data), "path": rel.split("/")} for rel, data in files]
    out_path.write_bytes(bencode({"info": info}))


def pick_video_encoder() -> list[str]:
    out = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True, text=True).stdout
    if " libx264 " in out:
        return ["-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"]
    if " libopenh264 " in out:
        return ["-c:v", "libopenh264", "-pix_fmt", "yuv420p"]
    if " mpeg2video " in out:
        return ["-c:v", "mpeg2video", "-pix_fmt", "yuv420p"]
    return ["-c:v", "mpeg4"]


def test_4_hls_aes128_and_dash(home: Path, work: Path):
    if shutil.which("ffmpeg") is None or shutil.which("ffprobe") is None:
        print("[SKIP] E2E 4: ffmpeg/ffprobe not installed on this minimal environment")
        return
    env = make_env(home)
    media_src = work / "stream_src"
    media_src.mkdir(parents=True, exist_ok=True)
    src_mp4 = media_src / "src.mp4"

    # Generate tiny valid H.264/MPEG2 + AAC clip using available ffmpeg encoder
    v_args = pick_video_encoder()
    subprocess.run([
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
        "-f", "lavfi", "-i", "testsrc=duration=3:size=160x120:rate=15",
        "-f", "lavfi", "-i", "sine=frequency=440:duration=3",
        *v_args, "-c:a", "aac", "-shortest", str(src_mp4),
    ], check=True)

    # HLS AES-128-CBC segments
    hls_dir = media_src / "hls"
    hls_dir.mkdir(exist_ok=True)
    key_bytes = os.urandom(16)
    key_file = hls_dir / "enc.key"
    key_file.write_bytes(key_bytes)
    key_info = media_src / "keyinfo.txt"

    port = free_port()
    key_info.write_text(f"http://127.0.0.1:{port}/hls/enc.key\n{key_file}\n")
    subprocess.run([
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(src_mp4), "-c", "copy",
        "-hls_time", "1", "-hls_playlist_type", "vod",
        "-hls_key_info_file", str(key_info),
        "-hls_segment_filename", str(hls_dir / "seg%d.ts"),
        str(hls_dir / "playlist.m3u8"),
    ], check=True)

    # DASH MPD
    dash_dir = media_src / "dash"
    dash_dir.mkdir(exist_ok=True)
    subprocess.run([
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(src_mp4), "-c", "copy",
        "-f", "dash", "-seg_duration", "1",
        str(dash_dir / "manifest.mpd"),
    ], check=True)

    files_map: dict[str, bytes] = {}
    for p in hls_dir.iterdir():
        files_map[f"/hls/{p.name}"] = p.read_bytes()
    for p in dash_dir.iterdir():
        files_map[f"/dash/{p.name}"] = p.read_bytes()

    srv = RangeHTTPServer(("127.0.0.1", port), make_range_handler(files_map))
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        out_dir = work / "stream_dl"
        out_dir.mkdir(parents=True, exist_ok=True)
        run_cli(["add", f"http://127.0.0.1:{port}/hls/playlist.m3u8", "--location", str(out_dir), "--filename", "hls_out.mp4"], env, work)
        run_cli(["add", f"http://127.0.0.1:{port}/dash/manifest.mpd", "--location", str(out_dir), "--filename", "dash_out.mp4"], env, work)

        hls_out = out_dir / "hls_out.mp4"
        dash_out = out_dir / "dash_out.mp4"

        wait_for(lambda: hls_out.is_file() and dash_out.is_file() and not (home / "run" / "daemon.sock").exists(),
                 timeout=25.0, desc="HLS + DASH remuxed downloads and auto-exit")
        assert not (out_dir / "playlist.m3u8").exists() and not (out_dir / "manifest.mpd").exists()
        assert not any(p.name.startswith(".flowingside_tmp_") for p in out_dir.iterdir())

        for mp4 in (hls_out, dash_out):
            probe = subprocess.run(
                ["ffprobe", "-v", "error", "-show_entries", "stream=codec_type", "-of", "json", str(mp4)],
                capture_output=True, text=True, check=True,
            )
            streams = json.loads(probe.stdout)["streams"]
            types = {s["codec_type"] for s in streams}
            assert "video" in types and "audio" in types, f"Invalid streams in {mp4}: {streams}"

        print("[PASS] E2E 4: HLS AES-128 & DASH MPD parallel download + ffmpeg remux")
    finally:
        srv.shutdown()
        srv.server_close()


def test_5_bittorrent_v1_v2_hybrid_and_selective(home: Path, work: Path):
    try:
        import libtorrent as lt
    except ImportError:
        lt = None

    env = make_env(home)
    seed_root = work / "bt_seed"
    torrent_dir = work / "bt_torrents"
    dl_dir = work / "bt_dl"
    seed_root.mkdir(parents=True, exist_ok=True)
    torrent_dir.mkdir(parents=True, exist_ok=True)
    dl_dir.mkdir(parents=True, exist_ok=True)

    # Create a multi-file payload
    pack_dir = seed_root / "PackBundle"
    pack_dir.mkdir(exist_ok=True)
    f0 = pack_dir / "keep.bin"
    f1 = pack_dir / "skip.bin"
    d0 = os.urandom(128 * 1024)
    d1 = os.urandom(128 * 1024)
    f0.write_bytes(d0)
    f1.write_bytes(d1)
    sha0 = hashlib.sha256(d0).hexdigest()

    if lt is None:
        t_v1 = torrent_dir / "test_v1.torrent"
        make_v1_torrent_pure_python("PackBundle", [("keep.bin", d0), ("skip.bin", d1)], t_v1)
        info = json.loads(run_cli(["info", str(t_v1), "--json"], env, work).stdout)[0]
        assert info["version"] == "v1" and len(info["files"]) == 2
        print("[PASS] E2E 5: BitTorrent v1 torrent info/parsing (python-libtorrent not installed; skipped loopback seeder)")
        return

    def make_torrent(fname: str, flags) -> Path:
        fs = lt.file_storage()
        lt.add_files(fs, str(pack_dir))
        ct = lt.create_torrent(fs, piece_size=16384, flags=flags)
        lt.set_piece_hashes(ct, str(seed_root))
        tpath = torrent_dir / fname
        tpath.write_bytes(lt.bencode(ct.generate()))
        return tpath

    t_v1 = make_torrent("test_v1.torrent", lt.create_torrent.v1_only)
    t_v2 = make_torrent("test_v2.torrent", lt.create_torrent.v2_only)
    t_hyb = make_torrent("test_hybrid.torrent", 0)

    # Probe v1, v2, hybrid via `flowingside info`
    for tp, expected_ver in [(t_v1, "v1"), (t_v2, "v2"), (t_hyb, "hybrid")]:
        info = json.loads(run_cli(["info", str(tp), "--json"], env, work).stdout)[0]
        assert info["version"] == expected_ver, f"Expected {expected_ver}, got {info}"
        assert len(info["files"]) == 2

    # Start loopback Python libtorrent seeder for the hybrid torrent
    seeder_port = free_port()
    sp = lt.session_params()
    sp.settings["listen_interfaces"] = f"127.0.0.1:{seeder_port}"
    sp.settings["enable_dht"] = False
    sp.settings["enable_lsd"] = False
    sp.settings["enable_upnp"] = False
    sp.settings["enable_natpmp"] = False
    sp.settings["ssrf_mitigation"] = False
    sp.settings["allow_multiple_connections_per_ip"] = True
    seeder = lt.session(sp)

    ti = lt.torrent_info(str(t_hyb))
    atp = lt.add_torrent_params()
    atp.ti = ti
    atp.save_path = str(seed_root)
    atp.flags |= lt.torrent_flags.seed_mode
    h_seed = seeder.add_torrent(atp)
    wait_for(lambda: h_seed.status().is_seeding, timeout=10.0, desc="seeder ready")

    ih_v1 = str(ti.info_hashes().v1) if ti.info_hashes().has_v1() else ""
    ih_v2 = str(ti.info_hashes().v2) if ti.info_hashes().has_v2() else ""
    import sqlite3
    conn = sqlite3.connect(str(home / "cache" / "cache.db"))
    for ih in (ih_v1, ih_v2):
        if ih:
            conn.execute(
                "INSERT OR REPLACE INTO discovered_peers(info_hash, ip, port, source, last_seen) VALUES(?, '127.0.0.1', ?, 'test', ?)",
                (ih, seeder_port, int(time.time())),
            )
    conn.commit()
    conn.close()

    add_res = json.loads(run_cli([
        "add", str(t_hyb), "--location", str(dl_dir), "--files", "!skip.bin", "--json"
    ], env, work).stdout)
    tid = add_res["created_ids"][0]

    # Also nudge seeder -> daemon connection on loopback for BSD/strict kernels
    try:
        st = json.loads(run_cli(["status"], env, work).stdout)
        fs_port = st.get("torrent_engine", {}).get("listen_port", 0)
        if fs_port:
            h_seed.connect_peer(("127.0.0.1", int(fs_port)))
    except Exception:
        pass

    dl_keep = dl_dir / "PackBundle" / "keep.bin"
    dl_skip = dl_dir / "PackBundle" / "skip.bin"
    try:
        wait_for(lambda: dl_keep.exists() and hashlib.sha256(dl_keep.read_bytes()).hexdigest() == sha0,
                 timeout=25.0, desc="BitTorrent hybrid selective exclusion download")
    except AssertionError:
        log_p = home / "state" / "daemon.log"
        log_txt = log_p.read_text()[-1500:] if log_p.exists() else "<no log>"
        t_out = run_cli(["tasks", "--json"], env, work, check=False).stdout
        s_st = h_seed.status()
        raise AssertionError(
            f"BT download timed out (tid={tid}). tasks={t_out} seeder=(state={s_st.state}, peers={s_st.num_peers}, err={s_st.errc}) daemon.log:\n{log_txt}"
        )

    assert not dl_skip.exists() or dl_skip.stat().st_size == 0, "Excluded skip.bin should not be downloaded"

    # Also verify single-file torrent saves directly as <dl_dir>/solo.bin (NO wrapper folder)
    solo_data = os.urandom(64 * 1024)
    solo_sha = hashlib.sha256(solo_data).hexdigest()
    solo_src = seed_root / "solo.bin"
    solo_src.write_bytes(solo_data)
    fs_solo = lt.file_storage()
    lt.add_files(fs_solo, str(solo_src))
    ct_solo = lt.create_torrent(fs_solo, piece_size=16384)
    lt.set_piece_hashes(ct_solo, str(seed_root))
    t_solo = torrent_dir / "solo.torrent"
    t_solo.write_bytes(lt.bencode(ct_solo.generate()))

    ti_s = lt.torrent_info(str(t_solo))
    atp_s = lt.add_torrent_params()
    atp_s.ti = ti_s
    atp_s.save_path = str(seed_root)
    atp_s.flags |= lt.torrent_flags.seed_mode
    hs_solo = seeder.add_torrent(atp_s)
    wait_for(lambda: hs_solo.status().is_seeding, timeout=10.0, desc="solo seeder ready")

    ih_s1 = str(ti_s.info_hashes().v1) if ti_s.info_hashes().has_v1() else ""
    ih_s2 = str(ti_s.info_hashes().v2) if ti_s.info_hashes().has_v2() else ""
    conn = sqlite3.connect(str(home / "cache" / "cache.db"))
    for ih in (ih_s1, ih_s2):
        if ih:
            conn.execute(
                "INSERT OR REPLACE INTO discovered_peers(info_hash, ip, port, source, last_seen) VALUES(?, '127.0.0.1', ?, 'test', ?)",
                (ih, seeder_port, int(time.time())),
            )
    conn.commit()
    conn.close()

    run_cli(["add", str(t_solo), "--location", str(dl_dir), "--json"], env, work)
    try:
        st = json.loads(run_cli(["status"], env, work).stdout)
        fs_port = st.get("torrent_engine", {}).get("listen_port", 0)
        if fs_port:
            hs_solo.connect_peer(("127.0.0.1", int(fs_port)))
    except Exception:
        pass

    dl_solo = dl_dir / "solo.bin"
    wait_for(lambda: dl_solo.is_file() and hashlib.sha256(dl_solo.read_bytes()).hexdigest() == solo_sha,
             timeout=25.0, desc="single-file torrent direct file download")
    assert not dl_solo.is_dir() and not (dl_dir / "solo.bin" / "solo.bin").exists()

    wait_for(lambda: not (home / "run" / "daemon.sock").exists(), timeout=12.0, desc="auto-exit after torrent finish")
    del seeder
    print("[PASS] E2E 5: BitTorrent v1/v2/hybrid info + exclusion selection + single-file direct save")


def test_6_tasks_edit_schedule_shutdown_remote_autodl(home: Path, work: Path):
    env = make_env(home)
    cfg_dir = home / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)

    watch_in = work / "watch_in"
    watch_out = work / "watch_out"
    rss_out = work / "rss_out"
    watch_in.mkdir(parents=True, exist_ok=True)
    watch_out.mkdir(parents=True, exist_ok=True)
    rss_out.mkdir(parents=True, exist_ok=True)

    payload = b"AUTO_DOWNLOAD_PAYLOAD_" * 512
    expected_sha = hashlib.sha256(payload).hexdigest()
    http_port = free_port()
    rss_xml = f"""<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0">
  <channel>
    <title>Test Feed</title>
    <item>
      <title>Cool Release 1080p</title>
      <guid>item-1</guid>
      <enclosure url="http://127.0.0.1:{http_port}/auto.bin" type="application/octet-stream"/>
    </item>
    <item>
      <title>Ignored 480p</title>
      <guid>item-2</guid>
      <enclosure url="http://127.0.0.1:{http_port}/ignored.bin" type="application/octet-stream"/>
    </item>
  </channel>
</rss>""".encode()

    srv = RangeHTTPServer(
        ("127.0.0.1", http_port),
        make_range_handler({"/feed.xml": rss_xml, "/auto.bin": payload, "/ignored.bin": b"nope"}),
    )
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    api_port = free_port()
    (cfg_dir / "config.toml").write_text(f"""
[shutdown]
command = "echo dry-run-shutdown"

[remote]
enabled = true
bind = "127.0.0.1"
port = {api_port}
username = "u"
password = "p"
token = "secret-token-xyz"

[auto_download]
enabled = true
poll_interval_seconds = 60

[[auto_download.watch_dir]]
input = "{watch_in}"
output = "{watch_out}"

[[auto_download.rss_feed]]
url = "http://127.0.0.1:{http_port}/feed.xml"
output = "{rss_out}"
filter = "1080p"
""")

    try:
        # Drop a .torrent in watch_in using pure Python bencoder
        make_v1_torrent_pure_python("auto_watch", [("hello.txt", b"hi")], watch_in / "auto_watch.torrent")

        run_cli(["start"], env, work)

        # Verify RSS downloaded 1080p item directly into rss_out/auto.bin and ignored 480p item
        rss_file = rss_out / "auto.bin"
        wait_for(lambda: rss_file.is_file() and hashlib.sha256(rss_file.read_bytes()).hexdigest() == expected_sha,
                 timeout=15.0, desc="RSS auto-download")
        assert not (rss_out / "ignored.bin").exists()

        # Verify watch_dir queued torrent task
        tasks_now = json.loads(run_cli(["tasks", "--json"], env, work).stdout)["tasks"]
        assert any("auto_watch" in x["name"] for x in tasks_now), f"watch_dir task missing: {tasks_now}"

        # Remote API auth checks: 401 without auth, 200 with Bearer & Basic
        req_unauth = urllib.request.Request(f"http://127.0.0.1:{api_port}/api/v1/status")
        try:
            urllib.request.urlopen(req_unauth, timeout=5)
            raise AssertionError("Expected 401 Unauthorized")
        except urllib.error.HTTPError as e:
            assert e.code == 401

        req_bearer = urllib.request.Request(
            f"http://127.0.0.1:{api_port}/api/v1/tasks",
            headers={"Authorization": "Bearer secret-token-xyz"},
        )
        with urllib.request.urlopen(req_bearer, timeout=5) as resp:
            assert resp.status == 200
            data = json.loads(resp.read().decode())
            assert data["ok"] is True

        b64 = base64.b64encode(b"u:p").decode()
        req_basic = urllib.request.Request(
            f"http://127.0.0.1:{api_port}/api/v1/status",
            headers={"Authorization": f"Basic {b64}"},
        )
        with urllib.request.urlopen(req_basic, timeout=5) as resp:
            assert resp.status == 200
            st = json.loads(resp.read().decode())
            assert st["remote_api"]["enabled"] is True

        # Add scheduled tasks + shutdown task, verify sorting, edit, remove, stop
        r_sched = json.loads(run_cli([
            "add", f"http://127.0.0.1:{http_port}/auto.bin", "--schedule", "1h", "--shutdown", "2h", "--json"
        ], env, work).stdout)
        dl_id, sd_id = r_sched["created_ids"][0], r_sched["created_ids"][1]

        run_cli(["edit", str(dl_id), "--schedule", "30m"], env, work)
        tasks_sorted = json.loads(run_cli(["tasks", "--json"], env, work).stdout)["tasks"]
        idx_dl = next(i for i, x in enumerate(tasks_sorted) if x["id"] == dl_id)
        idx_sd = next(i for i, x in enumerate(tasks_sorted) if x["id"] == sd_id)
        assert idx_dl < idx_sd, f"Expected 30m scheduled task before 2h shutdown task: {tasks_sorted}"

        run_cli(["remove", str(dl_id), str(sd_id)], env, work)
        run_cli(["stop"], env, work)
        wait_for(
            lambda: not (home / "run" / "daemon.sock").exists() and not (home / "run" / "daemon.pid").exists(),
            timeout=10.0,
            desc="stop terminates daemon",
        )
        print("[PASS] E2E 6: remote API auth, watch_dir, RSS auto-download, schedule/shutdown/edit/remove/stop")
    finally:
        srv.shutdown()
        srv.server_close()


def write_mock_ytdlp(script_path: Path, state_dir: Path) -> Path:
    state_dir.mkdir(parents=True, exist_ok=True)
    code = f'''#!{sys.executable}
import json
import os
import sys
import time
from pathlib import Path

STATE = Path({repr(str(state_dir))})
args = sys.argv[1:]

dump_json = "--dump-single-json" in args
home_dir = Path(".")
temp_dir = Path(".")
out_tmpl = "%(title)s.%(ext)s"
items_spec = None
source = ""

i = 0
while i < len(args):
    a = args[i]
    if a == "--":
        if i + 1 < len(args):
            source = args[i + 1]
        break
    elif a == "-P" and i + 1 < len(args):
        val = args[i + 1]
        if val.startswith("home:"):
            home_dir = Path(val[5:])
        elif val.startswith("temp:"):
            temp_dir = Path(val[5:])
        else:
            home_dir = Path(val)
        i += 1
    elif a == "-o" and i + 1 < len(args):
        out_tmpl = args[i + 1]
        i += 1
    elif a == "-I" and i + 1 < len(args):
        items_spec = args[i + 1]
        i += 1
    i += 1

def emit(s):
    sys.stdout.write(s + "\\n")
    sys.stdout.flush()

def resolve_name(tmpl, title, ext):
    if tmpl == "%(title)s.%(ext)s":
        return f"{{title}}.{{ext}}"
    return tmpl.replace("%(ext)s", ext).replace("%%", "%")

if "plain.html" in source:
    sys.stderr.write(f"ERROR: Unsupported URL: {{source}}\\n")
    sys.exit(1)

if dump_json:
    if "embed.html" in source:
        emit(json.dumps({{
            "_type": "video",
            "id": "embed1",
            "title": "Mock Embed Video",
            "ext": "mp4",
            "extractor_key": "HTML5MediaEmbed",
            "duration": 12.5,
            "formats": [
                {{"format_id": "18", "ext": "mp4", "vcodec": "avc1", "acodec": "mp4a", "width": 640, "height": 360, "tbr": 500}},
            ],
        }}))
        sys.exit(0)
    if "blocked403" in source:
        emit(json.dumps({{
            "_type": "video",
            "id": "blk403",
            "title": "Unblocked Clip",
            "ext": "mp4",
            "extractor_key": "MockUnblock",
            "formats": [
                {{"format_id": "best1", "ext": "mp4", "vcodec": "avc1", "acodec": "mp4a", "width": 1280, "height": 720, "tbr": 1500}},
            ],
        }}))
        sys.exit(0)
    if source == "ytsearch2:demo":
        emit(json.dumps({{
            "_type": "playlist",
            "id": "demo",
            "title": "Demo Search",
            "extractor_key": "YoutubeSearch",
            "playlist_count": 2,
            "entries": [
                {{"id": "d1", "title": "First Clip", "ext": "mp4", "duration": 5}},
                {{"id": "d2", "title": "Second Clip", "ext": "mp4", "duration": 8}},
            ],
        }}))
        sys.exit(0)
    if "slow_video" in source:
        emit(json.dumps({{
            "_type": "video",
            "id": "slow1",
            "title": "Slow Clip",
            "ext": "mp4",
            "extractor_key": "MockSlow",
            "formats": [
                {{"format_id": "1", "ext": "mp4", "vcodec": "avc1", "acodec": "mp4a", "width": 640, "height": 360, "tbr": 400}},
            ],
        }}))
        sys.exit(0)
    sys.stderr.write(f"ERROR: Unknown mock source: {{source}}\\n")
    sys.exit(1)

home_dir.mkdir(parents=True, exist_ok=True)
temp_dir.mkdir(parents=True, exist_ok=True)

if "embed.html" in source:
    data = b"MOCK_EMBED_MP4_PAYLOAD" * 64
    emit(f"FS_PROG|downloading|{{len(data)//2}}|{{len(data)}}|NA|1024.0|1|Mock Embed Video")
    out_p = home_dir / resolve_name(out_tmpl, "Mock Embed Video", "mp4")
    out_p.write_bytes(data)
    emit(f"FS_PROG|finished|{{len(data)}}|{{len(data)}}|NA|2048.0|NA|Mock Embed Video")
    emit(f"FS_FINAL:{{out_p}}")
    sys.exit(0)

if "blocked403" in source:
    data = b"MOCK_403_BYPASS_PAYLOAD" * 32
    out_p = home_dir / resolve_name(out_tmpl, "Unblocked Clip", "mp4")
    out_p.write_bytes(data)
    emit(f"FS_PROG|finished|{{len(data)}}|{{len(data)}}|NA|2048.0|NA|Unblocked Clip")
    emit(f"FS_FINAL:{{out_p}}")
    sys.exit(0)

if source == "ytsearch2:demo":
    entries = [("First Clip", b"FIRST_CLIP_BYTES"), ("Second Clip", b"SECOND_CLIP_BYTES")]
    chosen = [1, 2]
    if items_spec:
        chosen = [int(x.strip()) for x in items_spec.split(",") if x.strip().isdigit()]
    for idx in chosen:
        title, data = entries[idx - 1]
        out_p = home_dir / resolve_name(out_tmpl, title, "mp4")
        out_p.write_bytes(data)
        emit(f"FS_PROG|finished|{{len(data)}}|{{len(data)}}|NA|2048.0|NA|{{title}}")
        emit(f"FS_FINAL:{{out_p}}")
    sys.exit(0)

if "slow_video" in source:
    part_p = temp_dir / "slow.part"
    if not part_p.exists():
        part_p.write_bytes(b"PART1_")
        for step in range(40):
            emit(f"FS_PROG|downloading|{{(step + 1) * 100}}|4000|NA|1000.0|3|Slow Clip")
            time.sleep(0.1)
    else:
        prior = part_p.read_bytes()
        out_p = home_dir / resolve_name(out_tmpl, "Slow Clip", "mp4")
        data = prior + b"PART2_DONE"
        out_p.write_bytes(data)
        part_p.unlink(missing_ok=True)
        emit(f"FS_PROG|finished|{{len(data)}}|{{len(data)}}|NA|2000.0|NA|Slow Clip")
        emit(f"FS_FINAL:{{out_p}}")
        sys.exit(0)
    sys.exit(1)

sys.stderr.write(f"ERROR: Unsupported download source: {{source}}\\n")
sys.exit(1)
'''
    script_path.write_text(code)
    script_path.chmod(0o755)
    return script_path


def test_7_ytdlp_fallback_and_integration(home: Path, work: Path):
    # --- Part A: deterministic mock yt-dlp (runs on all CI OSes) ---
    mock_bin = write_mock_ytdlp(work / "mock_ytdlp.py", work / "mock_state")
    env = make_env(home)
    env["FLOWINGSIDE_YTDLP_BIN"] = str(mock_bin)

    html_embed = b"<html><head><title>Embed</title></head><body><video src='/x.mp4'></video></body></html>"
    html_plain = b"<html><body><h1>Plain Page</h1></body></html>"
    direct_bin = b"DIRECT_OK_PAYLOAD" * 64
    direct_sha = hashlib.sha256(direct_bin).hexdigest()

    port = free_port()

    class MixedHandler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _handle(self, head_only: bool):
            if self.path == "/blocked403":
                body = b"Forbidden"
                self.send_response(403)
                self.send_header("Content-Type", "text/plain")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                if not head_only:
                    self.wfile.write(body)
                return
            if self.path == "/embed.html":
                body, ct = html_embed, "text/html; charset=utf-8"
            elif self.path == "/plain.html":
                body, ct = html_plain, "text/html; charset=utf-8"
            elif self.path == "/slow_video":
                body, ct = html_embed, "text/html; charset=utf-8"
            elif self.path == "/direct.bin":
                body, ct = direct_bin, "application/octet-stream"
            else:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Type", ct)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            if not head_only:
                self.wfile.write(body)

        def do_HEAD(self):
            self._handle(True)

        def do_GET(self):
            self._handle(False)

    srv = RangeHTTPServer(("127.0.0.1", port), MixedHandler)
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        # 1. status reports yt-dlp available
        st = json.loads(run_cli(["status"], env, work).stdout)
        assert st["ytdlp"]["available"] is True and st["ytdlp"]["binary"] == str(mock_bin), f"bad status: {st}"

        # 2. HTML embed info caches cleanly
        embed_url = f"http://127.0.0.1:{port}/embed.html"
        i1 = json.loads(run_cli(["info", embed_url, "--json"], env, work).stdout)[0]
        assert i1["kind"] == "ytdlp" and i1["title"] == "Mock Embed Video" and i1["cache_hit"] is False, i1
        i2 = json.loads(run_cli(["info", embed_url, "--json"], env, work).stdout)[0]
        assert i2["kind"] == "ytdlp" and i2["cache_hit"] is True, i2

        # 3. Plain HTML declined by yt-dlp falls back cleanly to DirectEngine
        plain_url = f"http://127.0.0.1:{port}/plain.html"
        plain_info = json.loads(run_cli(["info", plain_url, "--json"], env, work).stdout)[0]
        assert plain_info["kind"] == "direct", plain_info
        dl_dir = work / "yt_dl"
        dl_dir.mkdir(parents=True, exist_ok=True)
        run_cli(["add", plain_url, "--location", str(dl_dir)], env, work)
        wait_for(lambda: (dl_dir / "plain.html").is_file() and (dl_dir / "plain.html").read_bytes() == html_plain,
                 timeout=15.0, desc="plain HTML direct download")

        # 4. HTTP 403 auto-delegates to yt-dlp, saves directly with --filename, remove --delete-files deletes it
        blk_url = f"http://127.0.0.1:{port}/blocked403"
        r_blk = json.loads(run_cli([
            "add", blk_url, "--location", str(dl_dir), "--filename", "unblocked.mp4", "--json"
        ], env, work).stdout)
        blk_id = r_blk["created_ids"][0]
        blk_out = dl_dir / "unblocked.mp4"
        wait_for(lambda: blk_out.is_file() and blk_out.read_bytes() == b"MOCK_403_BYPASS_PAYLOAD" * 32,
                 timeout=15.0, desc="HTTP 403 yt-dlp fallback download")
        wait_for(lambda: not any(p.name.startswith(".flowingside_ytdlp_") for p in dl_dir.iterdir()),
                 timeout=5.0, desc="yt-dlp temp dir cleanup")
        run_cli(["remove", str(blk_id), "--delete-files"], env, work)
        assert not blk_out.exists(), "remove --delete-files should remove yt-dlp saved file"

        # 5. Playlist/search: --files "!0" -> single item direct save (NO wrapper dir); default -> wrapper dir with 2 items
        run_cli(["add", "ytsearch2:demo", "--location", str(dl_dir), "--files", "!0"], env, work)
        single_pl_out = dl_dir / "Second Clip.mp4"
        wait_for(lambda: single_pl_out.is_file() and single_pl_out.read_bytes() == b"SECOND_CLIP_BYTES",
                 timeout=15.0, desc="single-item playlist direct save")
        assert not (dl_dir / "Demo Search").exists(), "single selected playlist item must not create wrapper dir"

        pl_all_dir = work / "yt_pl_all"
        pl_all_dir.mkdir(parents=True, exist_ok=True)
        run_cli(["add", "ytsearch2:demo", "--location", str(pl_all_dir)], env, work)
        wait_for(lambda: (pl_all_dir / "Demo Search" / "First Clip.mp4").is_file() and
                         (pl_all_dir / "Demo Search" / "Second Clip.mp4").is_file(),
                 timeout=15.0, desc="multi-item playlist wrapper directory save")

        # 6. Pause & resume preserves temp dir and completes cleanly
        slow_dir = work / "yt_slow"
        slow_dir.mkdir(parents=True, exist_ok=True)
        slow_url = f"http://127.0.0.1:{port}/slow_video"
        r_slow = json.loads(run_cli([
            "add", slow_url, "--location", str(slow_dir), "--filename", "slow.mp4", "--json"
        ], env, work).stdout)
        slow_id = r_slow["created_ids"][0]
        slow_tmp = slow_dir / f".flowingside_ytdlp_{slow_id}"
        wait_for(lambda: (slow_tmp / "slow.part").is_file(), timeout=10.0, desc="mock yt-dlp .part created")
        run_cli(["pause", str(slow_id)], env, work)
        tasks_p = json.loads(run_cli(["tasks", "--json"], env, work).stdout)["tasks"]
        assert any(x["id"] == slow_id and x["status"] == "paused" for x in tasks_p), tasks_p
        assert (slow_tmp / "slow.part").is_file(), "pause must preserve yt-dlp temp .part file"

        run_cli(["resume", str(slow_id)], env, work)
        slow_out = slow_dir / "slow.mp4"
        wait_for(lambda: slow_out.is_file() and slow_out.read_bytes() == b"PART1_PART2_DONE",
                 timeout=15.0, desc="resumed yt-dlp completion")
        assert not slow_tmp.exists(), "completed yt-dlp download should clean temp dir"

        wait_for(lambda: not (home / "run" / "daemon.sock").exists(), timeout=10.0, desc="auto-exit after mock yt-dlp")

        # 7. Missing yt-dlp gives clear error for media URL while direct downloads still work
        missing_home = work / "missing_yt_home"
        missing_home.mkdir(parents=True, exist_ok=True)
        missing_env = make_env(missing_home)
        missing_env["FLOWINGSIDE_YTDLP_BIN"] = "/nonexistent/yt-dlp"
        miss_info = json.loads(run_cli(["info", "https://www.youtube.com/watch?v=test", "--json"], missing_env, work).stdout)[0]
        assert "error" in miss_info and "yt-dlp" in miss_info["error"].lower(), miss_info
        miss_dl = work / "miss_dl"
        miss_dl.mkdir(parents=True, exist_ok=True)
        run_cli(["add", f"http://127.0.0.1:{port}/direct.bin", "--location", str(miss_dl)], missing_env, work)
        wait_for(lambda: (miss_dl / "direct.bin").is_file() and hashlib.sha256((miss_dl / "direct.bin").read_bytes()).hexdigest() == direct_sha,
                 timeout=15.0, desc="direct download still works without yt-dlp")
        wait_for(lambda: not (missing_home / "run" / "daemon.sock").exists(), timeout=10.0, desc="auto-exit after missing yt-dlp test")
        print("[PASS] E2E 7A: mock yt-dlp routing, fallback, caching, playlists, pause/resume, delete-files, missing binary")
    finally:
        srv.shutdown()
        srv.server_close()

    # --- Part B: real yt-dlp + ffmpeg integration (when available) ---
    if shutil.which("yt-dlp") is None or shutil.which("ffmpeg") is None or shutil.which("ffprobe") is None:
        print("[SKIP] E2E 7B: real yt-dlp/ffmpeg/ffprobe not installed")
        return

    real_home = work / "real_yt_home"
    real_home.mkdir(parents=True, exist_ok=True)
    real_env = make_env(real_home)
    real_src = work / "real_yt_src"
    real_src.mkdir(parents=True, exist_ok=True)
    clip_mp4 = real_src / "clip.mp4"
    v_args = pick_video_encoder()
    subprocess.run([
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
        "-f", "lavfi", "-i", "testsrc=duration=1:size=160x120:rate=10",
        *v_args, str(clip_mp4),
    ], check=True)
    clip_bytes = clip_mp4.read_bytes()
    real_files = {
        "/embed.html": (b"<html><head><title>Real Embed</title></head><body><video src=\"/clip.mp4\"></video></body></html>", "text/html"),
        "/multi.html": (b"<html><head><title>Real Pack</title></head><body><video src=\"/clip1.mp4\"></video><video src=\"/clip2.mp4\"></video></body></html>", "text/html"),
        "/clip.mp4": (clip_bytes, "video/mp4"),
        "/clip1.mp4": (clip_bytes, "video/mp4"),
        "/clip2.mp4": (clip_bytes, "video/mp4"),
    }

    class RealMediaHandler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _send(self, head_only: bool):
            item = real_files.get(self.path)
            if not item:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            b, ct = item
            self.send_response(200)
            self.send_header("Content-Type", ct)
            self.send_header("Content-Length", str(len(b)))
            self.end_headers()
            if not head_only:
                self.wfile.write(b)

        def do_HEAD(self):
            self._send(True)

        def do_GET(self):
            self._send(False)

    rport = free_port()
    rsrv = RangeHTTPServer(("127.0.0.1", rport), RealMediaHandler)
    rt = threading.Thread(target=rsrv.serve_forever, daemon=True)
    rt.start()
    try:
        r_embed = f"http://127.0.0.1:{rport}/embed.html"
        r_multi = f"http://127.0.0.1:{rport}/multi.html"

        ri1 = json.loads(run_cli(["info", r_embed, "--json"], real_env, work, timeout=60).stdout)[0]
        assert ri1["kind"] == "ytdlp" and ri1["cache_hit"] is False, ri1
        ri2 = json.loads(run_cli(["info", r_embed, "--json"], real_env, work, timeout=30).stdout)[0]
        assert ri2["kind"] == "ytdlp" and ri2["cache_hit"] is True, ri2

        r_out = work / "real_yt_out"
        r_out.mkdir(parents=True, exist_ok=True)
        run_cli(["add", r_embed, "--location", str(r_out), "--filename", "real_single.mp4"], real_env, work)
        single_mp4 = r_out / "real_single.mp4"
        wait_for(lambda: single_mp4.is_file() and single_mp4.stat().st_size > 1000, timeout=45.0, desc="real yt-dlp single video")
        probe = subprocess.run(
            ["ffprobe", "-v", "error", "-show_entries", "stream=codec_type", "-of", "json", str(single_mp4)],
            capture_output=True, text=True, check=True,
        )
        assert any(s["codec_type"] == "video" for s in json.loads(probe.stdout)["streams"])

        r_pl_one = work / "real_yt_pl_one"
        r_pl_one.mkdir(parents=True, exist_ok=True)
        run_cli(["add", r_multi, "--location", str(r_pl_one), "--files", "1"], real_env, work)
        wait_for(lambda: any(p.is_file() and p.suffix == ".mp4" for p in r_pl_one.iterdir()),
                 timeout=45.0, desc="real yt-dlp single-item playlist direct save")
        assert not (r_pl_one / "Real Pack").exists(), "single-item real playlist must not create wrapper dir"

        r_pl_all = work / "real_yt_pl_all"
        r_pl_all.mkdir(parents=True, exist_ok=True)
        run_cli(["add", r_multi, "--location", str(r_pl_all)], real_env, work)
        wait_for(lambda: (r_pl_all / "Real Pack").is_dir() and len(list((r_pl_all / "Real Pack").glob("*.mp4"))) == 2,
                 timeout=45.0, desc="real yt-dlp 2-item playlist wrapper dir")

        wait_for(lambda: not (real_home / "run" / "daemon.sock").exists(), timeout=15.0, desc="auto-exit after real yt-dlp")
        print("[PASS] E2E 7B: real yt-dlp + ffprobe single-video, cache, single-item & multi-item playlists")
    finally:
        rsrv.shutdown()
        rsrv.server_close()


def test_8_transmission_and_aria2_rpc(home: Path, work: Path):
    env = make_env(home)
    cfg_dir = home / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    remote_dl = work / "remote_dl"
    remote_dl.mkdir(parents=True, exist_ok=True)

    tr_payload = b"TRANSMISSION_RPC_FILE_" * 128
    tr_sha = hashlib.sha256(tr_payload).hexdigest()
    a2_payload = b"ARIA2_JSONRPC_FILE_" * 128
    a2_sha = hashlib.sha256(a2_payload).hexdigest()

    http_port = free_port()
    srv = RangeHTTPServer(
        ("127.0.0.1", http_port),
        make_range_handler({"/tr_file.bin": tr_payload, "/a2_file.bin": a2_payload}),
    )
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    api_port = free_port()
    (cfg_dir / "config.toml").write_text(f"""
[remote]
enabled = true
bind = "127.0.0.1"
port = {api_port}
username = "admin"
password = "pw"
token = "tok-secret-123"
download_dir = "{remote_dl}"
""")

    base_url = f"http://127.0.0.1:{api_port}"
    basic_user = "Basic " + base64.b64encode(b"admin:pw").decode()
    basic_tok = "Basic " + base64.b64encode(b"anyuser:tok-secret-123").decode()

    def tr_raw(payload: dict, auth: str | None = basic_user, sid: str | None = None):
        hdrs = {"Content-Type": "application/json"}
        if auth:
            hdrs["Authorization"] = auth
        if sid:
            hdrs["X-Transmission-Session-Id"] = sid
        req = urllib.request.Request(f"{base_url}/transmission/rpc", data=json.dumps(payload).encode(), headers=hdrs, method="POST")
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                return r.status, dict(r.headers), json.loads(r.read().decode())
        except urllib.error.HTTPError as e:
            body_bytes = e.read()
            parsed = None
            try:
                parsed = json.loads(body_bytes.decode())
            except Exception:
                parsed = body_bytes.decode("utf-8", "replace")
            return e.code, dict(e.headers), parsed

    def a2_raw(payload, method: str = "POST"):
        req = urllib.request.Request(
            f"{base_url}/jsonrpc",
            data=json.dumps(payload).encode() if method == "POST" else None,
            headers={"Content-Type": "application/json"},
            method=method,
        )
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                return r.status, dict(r.headers), json.loads(r.read().decode()) if r.status != 204 else None
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers), json.loads(e.read().decode())

    try:
        run_cli(["start"], env, work)

        # ---- Transmission RPC tests ----
        code, _, _ = tr_raw({"method": "session-get"}, auth=None, sid=None)
        assert code == 401, f"Expected 401 without auth, got {code}"

        code, hdrs, _ = tr_raw({"method": "session-get"}, auth=basic_user, sid=None)
        assert code == 409, f"Expected 409 without session ID, got {code}"
        sid = hdrs.get("X-Transmission-Session-Id") or hdrs.get("x-transmission-session-id")
        assert sid and len(sid) >= 16, f"Missing X-Transmission-Session-Id: {hdrs}"

        def check_int(obj, key):
            assert key in obj and type(obj[key]) is int, f"Field {key} must be int, got {obj.get(key)!r}"

        def check_bool(obj, key):
            assert key in obj and type(obj[key]) is bool, f"Field {key} must be bool, got {obj.get(key)!r}"

        def check_str(obj, key):
            assert key in obj and isinstance(obj[key], str), f"Field {key} must be str, got {obj.get(key)!r}"

        def check_num(obj, key):
            assert key in obj and isinstance(obj[key], (int, float)) and not isinstance(obj[key], bool), f"Field {key} must be number, got {obj.get(key)!r}"

        def check_table_response(resp, fields):
            arr = resp["arguments"]["torrents"]
            assert isinstance(arr, list) and len(arr) >= 1 and isinstance(arr[0], list), f"Table must have header row: {arr}"
            header = arr[0]
            assert header == fields, f"Header mismatch: {header} != {fields}"
            rows = []
            for row in arr[1:]:
                assert isinstance(row, list) and len(row) == len(header), f"Row mismatch: {row}"
                rows.append(dict(zip(header, row)))
            return rows

        # Basic auth using token as password also works
        code, _, sg = tr_raw({"method": "session-get", "tag": 7}, auth=basic_tok, sid=sid)
        assert code == 200 and sg["result"] == "success" and sg["tag"] == 7, sg
        sga = sg["arguments"]
        assert sga["rpc-version"] >= 16 and sga["download-dir"] == str(remote_dl)
        assert "units" in sga
        # Verify ALL Tremotesf ServerSettings fields & types (Downloading, Network, Queue, Seeding, Speed)
        check_int(sga, "rpc-version"); check_int(sga, "rpc-version-minimum"); check_str(sga, "version")
        check_str(sga, "download-dir"); check_bool(sga, "start-added-torrents"); check_bool(sga, "rename-partial-files")
        check_bool(sga, "incomplete-dir-enabled"); check_str(sga, "incomplete-dir")
        check_int(sga, "peer-port"); check_bool(sga, "peer-port-random-on-start"); check_bool(sga, "port-forwarding-enabled")
        assert sga["encryption"] in ("tolerated", "preferred", "required")
        check_bool(sga, "utp-enabled"); check_bool(sga, "pex-enabled"); check_bool(sga, "dht-enabled"); check_bool(sga, "lpd-enabled")
        check_int(sga, "peer-limit-per-torrent"); check_int(sga, "peer-limit-global")
        check_bool(sga, "download-queue-enabled"); check_int(sga, "download-queue-size")
        check_bool(sga, "seed-queue-enabled"); check_int(sga, "seed-queue-size")
        check_bool(sga, "queue-stalled-enabled"); check_int(sga, "queue-stalled-minutes")
        check_bool(sga, "seedRatioLimited"); check_num(sga, "seedRatioLimit")
        check_bool(sga, "idle-seeding-limit-enabled"); check_int(sga, "idle-seeding-limit")
        check_bool(sga, "speed-limit-down-enabled"); check_int(sga, "speed-limit-down")
        check_bool(sga, "speed-limit-up-enabled"); check_int(sga, "speed-limit-up")
        check_bool(sga, "alt-speed-enabled"); check_int(sga, "alt-speed-down"); check_int(sga, "alt-speed-up")
        check_bool(sga, "alt-speed-time-enabled"); check_int(sga, "alt-speed-time-begin"); check_int(sga, "alt-speed-time-end")
        assert sga["alt-speed-time-day"] in (1, 2, 4, 8, 16, 32, 64, 62, 65, 127), f"Invalid alt-speed-time-day: {sga['alt-speed-time-day']}"

        # Tremotesf ServerCapabilities check: free-space on "/"
        code, _, fs_root = tr_raw({"method": "free-space", "arguments": {"path": "/"}}, sid=sid)
        assert code == 200 and fs_root["result"] == "success"
        check_int(fs_root["arguments"], "size-bytes")

        # Empty torrent-get in table mode (must return header row only!)
        tr_list_fields = [
            "id", "hashString", "magnetLink", "name", "status", "error", "errorString",
            "downloadDir", "percentDone", "recheckProgress", "eta", "uploadRatio",
            "totalSize", "haveValid", "leftUntilDone", "sizeWhenDone", "uploadedEver",
            "rateDownload", "rateUpload", "peersSendingToUs", "peersGettingFromUs",
            "webseedsSendingToUs", "addedDate", "activityDate", "trackers", "labels",
        ]
        code, _, tg_empty = tr_raw({"method": "torrent-get", "arguments": {"fields": tr_list_fields, "format": "table"}}, sid=sid)
        assert code == 200 and check_table_response(tg_empty, tr_list_fields) == []

        code, _, ss = tr_raw({"method": "session-stats"}, sid=sid)
        assert code == 200 and ss["result"] == "success"
        ssa = ss["arguments"]
        check_int(ssa, "downloadSpeed"); check_int(ssa, "uploadSpeed")
        for sk in ("current-stats", "cumulative-stats"):
            check_int(ssa[sk], "downloadedBytes"); check_int(ssa[sk], "uploadedBytes")
            check_int(ssa[sk], "sessionCount"); check_int(ssa[sk], "secondsActive")

        code, _, fs = tr_raw({"method": "free-space", "arguments": {"path": str(remote_dl)}}, sid=sid)
        assert code == 200 and fs["result"] == "success" and fs["arguments"]["size-bytes"] > 0, fs

        code, _, pt = tr_raw({"method": "port-test"}, sid=sid)
        assert code == 200 and pt["result"] == "success" and "port-is-open" in pt["arguments"], pt

        # Create multi-file .torrent and add via metainfo base64, paused with files-unwanted: [1]
        t_path = work / "tr_pack.torrent"
        make_v1_torrent_pure_python("TrPack", [("a.bin", b"A" * 16384), ("b.bin", b"B" * 16384)], t_path)
        t_b64 = base64.b64encode(t_path.read_bytes()).decode()

        code, _, ta = tr_raw({
            "method": "torrent-add",
            "tag": 42,
            "arguments": {
                "metainfo": t_b64,
                "download-dir": str(remote_dl),
                "paused": True,
                "files-unwanted": [1],
            },
        }, sid=sid)
        assert code == 200 and ta["result"] == "success" and ta["tag"] == 42, ta
        tr_tid = ta["arguments"]["torrent-added"]["id"]
        tr_hash = ta["arguments"]["torrent-added"]["hashString"]
        assert len(tr_hash) == 40, tr_hash

        # Populated Tremotesf TorrentsList in table format
        code, _, tg_tbl = tr_raw({"method": "torrent-get", "arguments": {"fields": tr_list_fields, "format": "table"}}, sid=sid)
        assert code == 200
        tbl_rows = check_table_response(tg_tbl, tr_list_fields)
        assert len(tbl_rows) == 1
        trow = tbl_rows[0]
        check_int(trow, "id"); check_str(trow, "hashString"); check_str(trow, "name")
        check_int(trow, "status"); check_int(trow, "error"); check_str(trow, "errorString")
        check_str(trow, "downloadDir"); check_num(trow, "percentDone"); check_num(trow, "recheckProgress")
        check_int(trow, "eta"); check_num(trow, "uploadRatio")
        check_int(trow, "totalSize"); check_int(trow, "haveValid"); check_int(trow, "leftUntilDone")
        check_int(trow, "sizeWhenDone"); check_int(trow, "uploadedEver")
        check_int(trow, "rateDownload"); check_int(trow, "rateUpload")
        check_int(trow, "peersSendingToUs"); check_int(trow, "peersGettingFromUs"); check_int(trow, "webseedsSendingToUs")
        check_int(trow, "addedDate"); check_int(trow, "activityDate")
        assert isinstance(trow["trackers"], list) and isinstance(trow["labels"], list)

        # Tremotesf Details, Limits, Trackers, Files, Peers, WebSeeders
        code, _, td_det = tr_raw({
            "method": "torrent-get",
            "arguments": {
                "ids": [tr_hash],
                "fields": [
                    "id", "hashString", "magnetLink", "name", "status", "downloadDir", "eta",
                    "uploadRatio", "totalSize", "haveValid", "uploadedEver", "rateDownload",
                    "rateUpload", "peersSendingToUs", "peersGettingFromUs", "webseedsSendingToUs",
                    "addedDate", "labels", "downloadedEver", "activityDate", "dateCreated",
                    "comment", "creator", "desiredAvailable", "peer-limit", "trackerStats",
                    "trackerList", "peers", "webseeds", "files", "fileStats", "wanted",
                ],
            },
        }, sid=sid)
        assert code == 200 and len(td_det["arguments"]["torrents"]) == 1, td_det
        tor = td_det["arguments"]["torrents"][0]
        assert tor["status"] == 0 and len(tor["files"]) == 2 and tor["wanted"] == [1, 0], tor
        check_int(tor, "dateCreated"); check_str(tor, "comment"); check_str(tor, "creator")
        check_int(tor, "desiredAvailable"); check_int(tor, "peer-limit"); check_str(tor, "trackerList")
        assert isinstance(tor["peers"], list) and isinstance(tor["webseeds"], list)
        for trs in tor["trackerStats"]:
            check_int(trs, "id"); check_str(trs, "announce"); check_int(trs, "announceState")
            assert trs["announceState"] in (0, 1, 2, 3)
            check_bool(trs, "lastAnnounceSucceeded"); check_int(trs, "lastAnnounceTime")
            check_str(trs, "lastAnnounceResult"); check_int(trs, "lastAnnouncePeerCount")
            check_int(trs, "seederCount"); check_int(trs, "leecherCount")
            check_int(trs, "nextAnnounceTime"); check_int(trs, "tier")

        # Update file selection & trackerAdd, start, stop, remove
        code, _, ts = tr_raw({
            "method": "torrent-set",
            "arguments": {
                "ids": [tr_tid],
                "files-wanted": [1],
                "trackerAdd": ["udp://127.0.0.1:6969/announce"],
            },
        }, sid=sid)
        assert code == 200 and ts["result"] == "success", ts

        code, _, tr_after = tr_raw({"method": "torrent-get", "arguments": {"ids": [tr_hash], "fields": ["trackerStats", "trackerList"]}}, sid=sid)
        assert code == 200
        for trs in tr_after["arguments"]["torrents"][0]["trackerStats"]:
            check_int(trs, "announceState"); check_int(trs, "lastAnnounceTime"); check_int(trs, "nextAnnounceTime")

        # Transmission 4.1 JSON-RPC 2.0 request works too
        code, _, j2 = tr_raw({"jsonrpc": "2.0", "id": 123, "method": "session_get", "params": {"fields": ["rpc-version"]}}, sid=sid)
        assert code == 200 and j2.get("jsonrpc") == "2.0" and j2["id"] == 123 and j2["result"]["rpc-version"] == 17, j2

        code, _, _ = tr_raw({"method": "torrent-start", "arguments": {"ids": [tr_tid]}}, sid=sid)
        assert code == 200
        code, _, _ = tr_raw({"method": "torrent-stop", "arguments": {"ids": [tr_tid]}}, sid=sid)
        assert code == 200
        code, _, _ = tr_raw({"method": "torrent-remove", "arguments": {"ids": [tr_tid], "delete-local-data": True}}, sid=sid)
        assert code == 200

        # Add direct HTTP URL via Transmission RPC torrent-add
        code, _, td = tr_raw({
            "method": "torrent-add",
            "arguments": {"filename": f"http://127.0.0.1:{http_port}/tr_file.bin"},
        }, sid=sid)
        assert code == 200 and td["result"] == "success", td
        tr_http_id = td["arguments"]["torrent-added"]["id"]
        tr_out = remote_dl / "tr_file.bin"
        wait_for(lambda: tr_out.is_file() and hashlib.sha256(tr_out.read_bytes()).hexdigest() == tr_sha,
                 timeout=15.0, desc="Transmission RPC direct URL download")
        code, _, tg2 = tr_raw({"method": "torrent-get", "arguments": {"ids": [tr_http_id]}}, sid=sid)
        assert code == 200 and tg2["arguments"]["torrents"][0]["status"] == 6, tg2
        assert tg2["arguments"]["torrents"][0]["percentDone"] == 1.0, tg2

        # ---- aria2 JSON-RPC tests ----
        code, hdrs, _ = a2_raw(None, method="OPTIONS")
        assert code == 204 and (hdrs.get("Access-Control-Allow-Origin") == "*" or hdrs.get("access-control-allow-origin") == "*"), hdrs

        code, _, bad = a2_raw({"jsonrpc": "2.0", "id": "u1", "method": "aria2.getVersion", "params": ["token:wrong"]})
        assert code == 400 and bad["error"]["message"] == "Unauthorized", bad

        tok = "token:tok-secret-123"
        code, _, ver = a2_raw({"jsonrpc": "2.0", "id": "v1", "method": "aria2.getVersion", "params": [tok]})
        assert code == 200 and ver["id"] == "v1" and "version" in ver["result"], ver

        code, _, gstat = a2_raw({"jsonrpc": "2.0", "id": 2, "method": "aria2.getGlobalStat", "params": [tok]})
        assert code == 200 and gstat["id"] == 2 and isinstance(gstat["result"]["downloadSpeed"], str), gstat
        assert isinstance(gstat["result"]["numActive"], str) and isinstance(gstat["result"]["numStopped"], str), gstat

        code, _, gopt = a2_raw({"jsonrpc": "2.0", "id": 3, "method": "aria2.getGlobalOption", "params": [tok]})
        assert code == 200 and gopt["result"]["dir"] == str(remote_dl), gopt

        code, _, lm = a2_raw({"jsonrpc": "2.0", "id": 4, "method": "system.listMethods", "params": []})
        assert code == 200 and "aria2.addUri" in lm["result"] and "aria2.addTorrent" in lm["result"] and "aria2.getServers" in lm["result"], lm

        # aria2.addUri downloading real file with dir + out
        a2_dir = work / "a2_dl"
        a2_dir.mkdir(parents=True, exist_ok=True)
        code, _, add_u = a2_raw({
            "jsonrpc": "2.0",
            "id": "add1",
            "method": "aria2.addUri",
            "params": [tok, [f"http://127.0.0.1:{http_port}/a2_file.bin"], {"dir": str(a2_dir), "out": "aria_got.bin"}],
        })
        assert code == 200 and len(add_u["result"]) == 16, add_u
        a2_gid = add_u["result"]
        a2_out = a2_dir / "aria_got.bin"
        wait_for(lambda: a2_out.is_file() and hashlib.sha256(a2_out.read_bytes()).hexdigest() == a2_sha,
                 timeout=15.0, desc="aria2.addUri download")

        code, _, tst = a2_raw({"jsonrpc": "2.0", "id": 5, "method": "aria2.tellStatus", "params": [tok, a2_gid]})
        assert code == 200 and tst["result"]["status"] == "complete", tst
        assert isinstance(tst["result"]["totalLength"], str) and tst["result"]["files"][0]["index"] == "1", tst
        assert tst["result"]["files"][0]["path"].endswith("aria_got.bin"), tst

        code, _, gf = a2_raw({"jsonrpc": "2.0", "id": 6, "method": "aria2.getFiles", "params": [tok, a2_gid]})
        assert code == 200 and gf["result"][0]["index"] == "1", gf

        # aria2.addTorrent paused + select-file, tellWaiting, remove -> tellStopped, removeDownloadResult
        code, _, add_t = a2_raw({
            "jsonrpc": "2.0",
            "id": "addt",
            "method": "aria2.addTorrent",
            "params": [tok, t_b64, [], {"dir": str(a2_dir), "select-file": "1", "pause": "true"}],
        })
        assert code == 200 and len(add_t["result"]) == 16, add_t
        t_gid = add_t["result"]

        code, _, tw = a2_raw({"jsonrpc": "2.0", "id": 7, "method": "aria2.tellWaiting", "params": [tok, 0, 100]})
        assert code == 200 and any(x["gid"] == t_gid and x["status"] == "paused" and len(x.get("infoHash", "")) == 40 for x in tw["result"]), tw

        code, _, gsrv = a2_raw({"jsonrpc": "2.0", "id": 71, "method": "aria2.getServers", "params": [tok, a2_gid]})
        assert code == 200 and isinstance(gsrv["result"], list) and len(gsrv["result"]) == 1, gsrv

        code, _, cpos = a2_raw({"jsonrpc": "2.0", "id": 72, "method": "aria2.changePosition", "params": [tok, t_gid, 0, "POS_SET"]})
        assert code == 200 and cpos["result"] == 0, cpos

        code, _, rem = a2_raw({"jsonrpc": "2.0", "id": 8, "method": "aria2.remove", "params": [tok, t_gid]})
        assert code == 200 and rem["result"] == t_gid, rem

        code, _, tstop = a2_raw({"jsonrpc": "2.0", "id": 9, "method": "aria2.tellStopped", "params": [tok, -1, 10]})
        assert code == 200 and any(x["gid"] == t_gid and x["status"] == "removed" for x in tstop["result"]), tstop

        code, _, rdr = a2_raw({"jsonrpc": "2.0", "id": 10, "method": "aria2.removeDownloadResult", "params": [tok, t_gid]})
        assert code == 200 and rdr["result"] == "OK", rdr

        # system.multicall + JSON-RPC batch array
        code, _, mc = a2_raw({
            "jsonrpc": "2.0",
            "id": "mc1",
            "method": "system.multicall",
            "params": [[
                {"methodName": "aria2.getVersion", "params": [tok]},
                {"methodName": "aria2.getGlobalStat", "params": [tok]},
            ]],
        })
        assert code == 200 and len(mc["result"]) == 2 and isinstance(mc["result"][0], list), mc

        code, _, batch = a2_raw([
            {"jsonrpc": "2.0", "id": "b1", "method": "aria2.getVersion", "params": [tok]},
            {"jsonrpc": "2.0", "id": 99, "method": "aria2.purgeDownloadResult", "params": [tok]},
        ])
        assert code == 200 and len(batch) == 2 and batch[0]["id"] == "b1" and batch[1]["id"] == 99 and batch[1]["result"] == "OK", batch

        run_cli(["stop"], env, work)
        wait_for(
            lambda: not (home / "run" / "daemon.sock").exists() and not (home / "run" / "daemon.pid").exists(),
            timeout=10.0,
            desc="stop terminates daemon after RPC tests",
        )
        print("[PASS] E2E 8: Transmission RPC & aria2 JSON-RPC 2.0 full compatibility")
    finally:
        srv.shutdown()
        srv.server_close()


def _slsk_str(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack("<I", len(b)) + b


def _slsk_ip(dotted: str) -> bytes:
    a, b, c, d = [int(x) for x in dotted.split(".")]
    return bytes([d, c, b, a])


def _slsk_srv_msg(code: int, payload: bytes) -> bytes:
    return struct.pack("<II", 4 + len(payload), code) + payload


def _slsk_init_msg(code: int, payload: bytes) -> bytes:
    return struct.pack("<IB", 1 + len(payload), code) + payload


def _slsk_peer_msg(code: int, payload: bytes) -> bytes:
    return struct.pack("<II", 4 + len(payload), code) + payload


def _slsk_pack_file_entry(path: str, size: int, attrs: list[tuple[int, int]] | None = None) -> bytes:
    attrs = attrs or []
    out = b"\x01" + _slsk_str(path) + struct.pack("<Q", size) + _slsk_str("") + struct.pack("<I", len(attrs))
    for k, v in attrs:
        out += struct.pack("<II", k, v)
    return out


def _slsk_read_str(buf: bytes, off: int) -> tuple[str, int]:
    (n,) = struct.unpack_from("<I", buf, off)
    off += 4
    return buf[off:off + n].decode("utf-8", "replace"), off + n


def _slsk_recv_exact(sock: socket.socket, n: int) -> bytes:
    data = bytearray()
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            raise ConnectionError("EOF")
        data.extend(chunk)
    return bytes(data)


def test_9_soulseek_multisource_and_failover(home: Path, work: Path):
    env = make_env(home)
    cfg_dir = home / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)

    track_data = (b"SOULSEEK_SYNTHWAVE_FLAC_DATA_" * 4096)  # ~118 KiB
    track_sha = hashlib.sha256(track_data).hexdigest()
    track_half = len(track_data) // 2

    album_t1 = b"ALBUM_TRACK_01_BYTES_" * 512
    album_t2 = b"ALBUM_TRACK_02_BYTES_" * 512
    album_nfo = b"IGNORE THIS NFO"
    slow_data = b"SLSK_RESUME_TEST_" * 8192

    srv_port = free_port()
    stop_ev = threading.Event()
    server_state = {"clients": {}, "lock": threading.Lock()}

    class MockSlskPeer:
        def __init__(self, name: str, speed: int, mode: str, files: dict[str, bytes], indirect_f: bool = False):
            self.name = name
            self.speed = speed
            self.mode = mode  # "denied", "flaky", "fast", "slow"
            self.files = files
            self.indirect_f = indirect_f
            self.flaky_dropped = False
            self.slow_paused_once = False
            self.recorded_offsets: list[int] = []
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.sock.bind(("127.0.0.1", 0))
            self.port = self.sock.getsockname()[1]
            self.sock.listen(16)
            self.sock.settimeout(0.2)
            self.srv_sock: socket.socket | None = None
            self.thread = threading.Thread(target=self._run, daemon=True)
            self.pending_transfers: dict[int, str] = {}
            self.tok_seq = 5000
            self.tlock = threading.Lock()
            self.active_p_socks: dict[str, socket.socket] = {}

        def start(self):
            self.thread.start()

        def stop(self):
            try:
                self.sock.close()
            except Exception:
                pass
            if self.srv_sock:
                try:
                    self.srv_sock.close()
                except Exception:
                    pass

        def _send_f_stream(self, fsock: socket.socket, ftok: int, filepath: str):
            try:
                fsock.sendall(struct.pack("<I", ftok))
                (offset,) = struct.unpack("<Q", _slsk_recv_exact(fsock, 8))
                self.recorded_offsets.append(offset)
                payload = self.files[filepath]
                rem = payload[offset:]
                if self.mode == "flaky" and not self.flaky_dropped:
                    self.flaky_dropped = True
                    send_len = max(1, track_half - offset)
                    fsock.sendall(rem[:send_len])
                    time.sleep(0.05)
                    return False
                if self.mode == "slow" and not self.slow_paused_once and filepath.endswith("slow.flac"):
                    self.slow_paused_once = True
                    # Send ~25% slowly so pause hits mid-transfer
                    q = max(1, len(payload) // 4)
                    fsock.sendall(rem[:q])
                    for _ in range(40):
                        if stop_ev.is_set():
                            return False
                        time.sleep(0.1)
                    fsock.sendall(rem[q:])
                    return True
                fsock.sendall(rem)
                # Wait briefly for downloader to close F connection first
                fsock.settimeout(1.0)
                try:
                    fsock.recv(16)
                except Exception:
                    pass
                return True
            except Exception:
                return False
            finally:
                try:
                    fsock.close()
                except Exception:
                    pass

        def _handle_p(self, psock: socket.socket, peer_user: str):
            with self.tlock:
                self.active_p_socks[peer_user] = psock
            try:
                while not stop_ev.is_set():
                    hdr = _slsk_recv_exact(psock, 4)
                    (mlen,) = struct.unpack("<I", hdr)
                    body = _slsk_recv_exact(psock, mlen)
                    (code,) = struct.unpack_from("<I", body, 0)
                    pl = body[4:]
                    if code == 4:  # SharedFileListRequest
                        folders: dict[str, list[tuple[str, int]]] = {}
                        for fp, data in self.files.items():
                            d, b = fp.rsplit("\\", 1)
                            folders.setdefault(d, []).append((b, len(data)))
                        raw = struct.pack("<I", len(folders))
                        for d, flist in folders.items():
                            raw += _slsk_str(d) + struct.pack("<I", len(flist))
                            for bn, sz in flist:
                                raw += _slsk_pack_file_entry(bn, sz, [(4, 44100), (5, 16)])
                        raw += struct.pack("<II", 0, 0)
                        psock.sendall(_slsk_peer_msg(5, zlib.compress(raw)))
                    elif code == 43:  # QueueUpload
                        fp, _ = _slsk_read_str(pl, 0)
                        if fp not in self.files:
                            psock.sendall(_slsk_peer_msg(50, _slsk_str(fp) + _slsk_str("File not shared.")))
                            continue
                        if self.mode == "denied":
                            psock.sendall(_slsk_peer_msg(50, _slsk_str(fp) + _slsk_str("Too many files")))
                            continue
                        with self.tlock:
                            self.tok_seq += 1
                            ftok = self.tok_seq
                            self.pending_transfers[ftok] = fp
                        fsize = len(self.files[fp])
                        tr_pl = struct.pack("<II", 1, ftok) + _slsk_str(fp) + struct.pack("<Q", fsize)
                        psock.sendall(_slsk_peer_msg(40, tr_pl))
                    elif code == 51:  # PlaceInQueueRequest
                        fp, _ = _slsk_read_str(pl, 0)
                        psock.sendall(_slsk_peer_msg(44, _slsk_str(fp) + struct.pack("<I", 0)))
                    elif code == 41:  # TransferResponse
                        ftok, allowed = struct.unpack_from("<IB", pl, 0)
                        if not allowed:
                            continue
                        with self.tlock:
                            fp = self.pending_transfers.pop(ftok, None)
                        if not fp:
                            continue
                        if self.indirect_f:
                            # Send ConnectToPeer(18, "F") via server!
                            with self.tlock:
                                self.tok_seq += 1
                                ctok = self.tok_seq
                                self.pending_transfers[ctok] = f"__INDIRECT__:{ftok}:{fp}"
                            assert self.srv_sock is not None
                            cmsg = struct.pack("<I", ctok) + _slsk_str(peer_user) + _slsk_str("F")
                            self.srv_sock.sendall(_slsk_srv_msg(18, cmsg))
                        else:
                            # Direct F connection to downloader's wait port
                            with server_state["lock"]:
                                target = server_state["clients"].get(peer_user)
                            if not target:
                                psock.sendall(_slsk_peer_msg(46, _slsk_str(fp)))
                                continue
                            _, dport = target
                            def _dial_f(p=dport, t=ftok, f=fp, ps=psock):
                                fsock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                                fsock.connect(("127.0.0.1", p))
                                fsock.sendall(_slsk_init_msg(1, _slsk_str(self.name) + _slsk_str("F") + struct.pack("<I", 0)))
                                ok = self._send_f_stream(fsock, t, f)
                                if not ok:
                                    try:
                                        ps.sendall(_slsk_peer_msg(46, _slsk_str(f)))
                                    except Exception:
                                        pass
                            threading.Thread(target=_dial_f, daemon=True).start()
            except Exception:
                pass

        def _handle_conn(self, csock: socket.socket):
            try:
                csock.settimeout(5.0)
                (mlen,) = struct.unpack("<I", _slsk_recv_exact(csock, 4))
                body = _slsk_recv_exact(csock, mlen)
                icode = body[0]
                if icode == 1:  # PeerInit
                    uname, off = _slsk_read_str(body, 1)
                    ctype, off = _slsk_read_str(body, off)
                    if ctype == "P":
                        self._handle_p(csock, uname)
                        return
                elif icode == 0:  # PierceFireWall (indirect F from downloader!)
                    (ctok,) = struct.unpack_from("<I", body, 1)
                    with self.tlock:
                        tag = self.pending_transfers.pop(ctok, "")
                    if tag.startswith("__INDIRECT__:"):
                        _, ftok_s, fp = tag.split(":", 2)
                        self._send_f_stream(csock, int(ftok_s), fp)
                        return
            except Exception:
                pass
            try:
                csock.close()
            except Exception:
                pass

        def _handle_search_from_server(self, searcher: str, tok: int, query: str):
            terms = [w.lower() for w in query.split() if w.strip()]
            matches = [fp for fp in self.files if all(t in fp.lower() for t in terms)]
            if not matches:
                return
            with server_state["lock"]:
                target = server_state["clients"].get(searcher)
            if not target:
                return
            _, dport = target
            raw = _slsk_str(self.name) + struct.pack("<II", tok, len(matches))
            for fp in matches:
                raw += _slsk_pack_file_entry(fp, len(self.files[fp]), [(4, 44100), (5, 16)])
            raw += struct.pack("<BIIII", 1, self.speed, 0, 0, 0)
            psock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                psock.connect(("127.0.0.1", dport))
                psock.sendall(_slsk_init_msg(1, _slsk_str(self.name) + _slsk_str("P") + struct.pack("<I", 0)))
                psock.sendall(_slsk_peer_msg(9, zlib.compress(raw)))
                time.sleep(0.2)
            except Exception:
                pass
            finally:
                try:
                    psock.close()
                except Exception:
                    pass

        def _server_client_loop(self):
            try:
                s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                s.connect(("127.0.0.1", srv_port))
                self.srv_sock = s
                md5 = hashlib.md5((self.name + "pw").encode()).hexdigest()
                lp = _slsk_str(self.name) + _slsk_str("pw") + struct.pack("<I", 177) + _slsk_str(md5) + struct.pack("<I", 130)
                s.sendall(_slsk_srv_msg(1, lp))
                s.sendall(_slsk_srv_msg(2, struct.pack("<III", self.port, 0, 0)))
                while not stop_ev.is_set():
                    (mlen,) = struct.unpack("<I", _slsk_recv_exact(s, 4))
                    body = _slsk_recv_exact(s, mlen)
                    (code,) = struct.unpack_from("<I", body, 0)
                    pl = body[4:]
                    if code == 26:  # FileSearch broadcast
                        searcher, off = _slsk_read_str(pl, 0)
                        (tok,) = struct.unpack_from("<I", pl, off)
                        query, _ = _slsk_read_str(pl, off + 4)
                        threading.Thread(target=self._handle_search_from_server, args=(searcher, tok, query), daemon=True).start()
            except Exception:
                pass

        def _run(self):
            threading.Thread(target=self._server_client_loop, daemon=True).start()
            while not stop_ev.is_set():
                try:
                    csock, _ = self.sock.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                threading.Thread(target=self._handle_conn, args=(csock,), daemon=True).start()

    # Start mock central Soulseek server
    srv_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv_sock.bind(("127.0.0.1", srv_port))
    srv_sock.listen(32)
    srv_sock.settimeout(0.2)

    srv_conns: dict[str, socket.socket] = {}

    def server_client(cs: socket.socket):
        uname = ""
        try:
            while not stop_ev.is_set():
                (mlen,) = struct.unpack("<I", _slsk_recv_exact(cs, 4))
                body = _slsk_recv_exact(cs, mlen)
                (code,) = struct.unpack_from("<I", body, 0)
                pl = body[4:]
                if code == 1:  # Login
                    uname, off = _slsk_read_str(pl, 0)
                    pw, off = _slsk_read_str(pl, off)
                    (maj,) = struct.unpack_from("<I", pl, off)
                    chk, off = _slsk_read_str(pl, off + 4)
                    expected_md5 = hashlib.md5((uname + pw).encode()).hexdigest()
                    assert chk == expected_md5 and maj == 177, f"Bad login hash/ver from {uname}"
                    with server_state["lock"]:
                        srv_conns[uname] = cs
                    pw_md5 = hashlib.md5(pw.encode()).hexdigest()
                    rep = b"\x01" + _slsk_str("Welcome") + _slsk_ip("127.0.0.1") + _slsk_str(pw_md5) + b"\x00"
                    cs.sendall(_slsk_srv_msg(1, rep))
                elif code == 2:  # SetWaitPort
                    (wport,) = struct.unpack_from("<I", pl, 0)
                    with server_state["lock"]:
                        server_state["clients"][uname] = (cs, wport)
                elif code == 3:  # GetPeerAddress
                    target, _ = _slsk_read_str(pl, 0)
                    with server_state["lock"]:
                        info = server_state["clients"].get(target)
                    if info:
                        _, tport = info
                        rep = _slsk_str(target) + _slsk_ip("127.0.0.1") + struct.pack("<IIH", tport, 0, 0)
                        cs.sendall(_slsk_srv_msg(3, rep))
                elif code == 18:  # ConnectToPeer
                    tok, off = struct.unpack_from("<I", pl, 0)[0], 4
                    target, off = _slsk_read_str(pl, off)
                    ctype, _ = _slsk_read_str(pl, off)
                    with server_state["lock"]:
                        t_info = server_state["clients"].get(target)
                        s_info = server_state["clients"].get(uname)
                    if t_info and s_info:
                        t_cs, _ = t_info
                        _, s_port = s_info
                        fwd = _slsk_str(uname) + _slsk_str(ctype) + _slsk_ip("127.0.0.1") + struct.pack("<IIBI", s_port, tok, 0, 0) + struct.pack("<I", 0)
                        t_cs.sendall(_slsk_srv_msg(18, fwd))
                elif code == 26:  # FileSearch -> broadcast to all other clients
                    (tok,) = struct.unpack_from("<I", pl, 0)
                    query, _ = _slsk_read_str(pl, 4)
                    bmsg = _slsk_srv_msg(26, _slsk_str(uname) + struct.pack("<I", tok) + _slsk_str(query))
                    with server_state["lock"]:
                        targets = [c for u, (c, _) in server_state["clients"].items() if u != uname]
                    for tc in targets:
                        try:
                            tc.sendall(bmsg)
                        except Exception:
                            pass
        except Exception:
            pass
        finally:
            try:
                cs.close()
            except Exception:
                pass

    def server_accept():
        while not stop_ev.is_set():
            try:
                cs, _ = srv_sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=server_client, args=(cs,), daemon=True).start()

    threading.Thread(target=server_accept, daemon=True).start()

    peer_denied = MockSlskPeer("peer_denied", 9_000_000, "denied", {
        r"@@a\Synthwave\neon.flac": track_data,
    })
    peer_flaky = MockSlskPeer("peer_flaky", 5_000_000, "flaky", {
        r"@@b\Synthwave\neon.flac": track_data,
    })
    peer_fast = MockSlskPeer("peer_fast", 2_000_000, "fast", {
        r"@@c\Synthwave\neon.flac": track_data,
        r"@@c\RetroAlbum\01_intro.flac": album_t1,
        r"@@c\RetroAlbum\02_outro.flac": album_t2,
        r"@@c\RetroAlbum\info.nfo": album_nfo,
        r"@@c\Slow\slow.flac": slow_data,
    }, indirect_f=False)
    peer_indirect = MockSlskPeer("peer_indirect", 1_000_000, "fast", {
        r"@@d\Indirect\nat_file.flac": track_data,
    }, indirect_f=True)

    for p in (peer_denied, peer_flaky, peer_fast, peer_indirect):
        p.start()

    try:
        # Wait until all 4 mock peers registered with the mock server
        try:
            wait_for(lambda: len(server_state["clients"]) == 4, timeout=20.0, desc="mock Soulseek peers logged in")
        except AssertionError:
            raise AssertionError(f"Timed out waiting for mock Soulseek peers logged in; clients={list(server_state['clients'].keys())}")

        (cfg_dir / "config.toml").write_text(f"""
[soulseek]
username = "tester"
password = "secret"
server = "127.0.0.1:{srv_port}"
listen_port = 0
""")
        env["FLOWINGSIDE_SLSK_SEARCH_MS"] = "3500"
        env["FLOWINGSIDE_SLSK_SEARCH_QUIET_MS"] = "1000"

        # 1. info "slsk:neon" live + cache hit + grouped 3 sources
        i1 = json.loads(run_cli(["info", "slsk:neon", "--json"], env, work).stdout)[0]
        assert i1["kind"] == "soulseek" and i1["cache_hit"] is False, i1
        assert len(i1["files"]) == 1 and i1["files"][0]["sources"] == 3, i1
        assert i1["files"][0]["candidates"][0]["username"] == "peer_denied", i1

        i2 = json.loads(run_cli(["info", "slsk:neon", "--json"], env, work).stdout)[0]
        assert i2["kind"] == "soulseek" and i2["cache_hit"] is True, i2

        # 2. Single-file multi-source failover: peer_denied -> peer_flaky (drops at 50%) -> peer_fast (resumes at offset=50%!)
        dl_dir = work / "slsk_dl"
        dl_dir.mkdir(parents=True, exist_ok=True)
        r_add = json.loads(run_cli(["add", "slsk:neon", "--location", str(dl_dir), "--json"], env, work).stdout)
        neon_id = r_add["created_ids"][0]
        neon_out = dl_dir / "neon.flac"
        wait_for(lambda: neon_out.is_file() and hashlib.sha256(neon_out.read_bytes()).hexdigest() == track_sha,
                 timeout=20.0, desc="Soulseek multi-source failover & resume completion")
        assert peer_flaky.flaky_dropped is True, "expected peer_flaky to drop mid-stream"
        assert track_half in peer_fast.recorded_offsets, f"expected peer_fast resume at {track_half}, got {peer_fast.recorded_offsets}"
        assert not any(p.name.startswith(".flowingside_slsk_") for p in dl_dir.iterdir()), "no leftover .part file"

        # remove --delete-files deletes single file cleanly
        run_cli(["remove", str(neon_id), "--delete-files"], env, work)
        assert not neon_out.exists(), "remove --delete-files must remove Soulseek single file"

        # 3. Album search into wrapper dir with --files '!*.nfo'
        alb_dir = work / "slsk_album"
        alb_dir.mkdir(parents=True, exist_ok=True)
        run_cli(["add", "slskalbum:RetroAlbum", "--location", str(alb_dir), "--files", "!*.nfo"], env, work)
        wait_for(lambda: (alb_dir / "RetroAlbum" / "01_intro.flac").is_file() and
                         (alb_dir / "RetroAlbum" / "02_outro.flac").is_file(),
                 timeout=20.0, desc="Soulseek album download with !*.nfo")
        assert not (alb_dir / "RetroAlbum" / "info.nfo").exists(), "info.nfo should have been excluded"
        assert (alb_dir / "RetroAlbum" / "01_intro.flac").read_bytes() == album_t1
        assert (alb_dir / "RetroAlbum" / "02_outro.flac").read_bytes() == album_t2

        # 4. User share browse (Peer Code 4 / 5)
        bi = json.loads(run_cli(["info", "slsk://peer_fast", "--json"], env, work).stdout)[0]
        assert bi["kind"] == "soulseek" and len(bi["files"]) >= 5, bi

        # 5. Indirect ConnectToPeer/PierceFireWall F-transfer path
        ind_dir = work / "slsk_ind"
        ind_dir.mkdir(parents=True, exist_ok=True)
        run_cli(["add", "slsk://peer_indirect/@@d/Indirect/nat_file.flac", "--location", str(ind_dir)], env, work)
        ind_out = ind_dir / "nat_file.flac"
        wait_for(lambda: ind_out.is_file() and hashlib.sha256(ind_out.read_bytes()).hexdigest() == track_sha,
                 timeout=20.0, desc="Soulseek indirect PierceFireWall F transfer")

        # 6. Wait for full auto-exit (both socket and pid lock removed after WAL checkpoint)
        wait_for(lambda: not (home / "run" / "daemon.sock").exists() and not (home / "run" / "daemon.pid").exists(),
                 timeout=10.0, desc="auto-exit after Soulseek tests")
        print("[PASS] E2E 9: Soulseek multi-source grouping, failover, byte-offset resume, album --files, browse, indirect F")
    finally:
        stop_ev.set()
        for p in (peer_denied, peer_flaky, peer_fast, peer_indirect):
            p.stop()
        srv_sock.close()


def make_hostile_handler(data: bytes, mode: str, st: dict):
    """HTTP server that misbehaves the way real mirrors and CDNs do."""
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _reply(self, code: int, headers: dict[str, str], body: bytes):
            self.send_response(code)
            for k, v in headers.items():
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(body)

        def do_HEAD(self):
            self._reply(200, {"Accept-Ranges": "bytes", "Content-Length": str(len(data))}, b"")

        def do_GET(self):
            with st["lock"]:
                st["gets"] += 1
                st["cur"] += 1
                n, cur = st["gets"], st["cur"]
            try:
                self._serve(n, cur)
            finally:
                with st["lock"]:
                    st["cur"] -= 1

        def _serve(self, n: int, cur: int):
            lo, hi = 0, len(data) - 1
            rng = self.headers.get("Range")
            if rng:
                a, b = rng.removeprefix("bytes=").split("-")
                lo, hi = int(a), int(b) if b else hi
            if mode == "limit_rst" and cur > 2:
                self.close_connection = True
                return
            limit = {"limit_1": 1, "limit_2": 2}.get(mode)
            if (limit and cur > limit) or (mode == "err_503" and n in (2, 5, 7)):
                page = b"<html>slow down</html>" * 90
                self._reply(429 if limit else 503, {"Content-Length": str(len(page))}, page)
                return
            if mode == "ignore_range" or (mode == "ignore_some" and n % 4 == 0):
                self._reply(200, {"Content-Length": str(len(data))}, data)
                return
            body = data[lo : hi + 1]
            hdrs = {"Content-Range": f"bytes {lo}-{hi}/{len(data)}"}
            if mode == "short_close" and n % 3 == 0:
                self._reply(206, hdrs | {"Connection": "close"}, body[: len(body) // 3])
                self.close_connection = True
                return
            hdrs["Content-Length"] = str(len(body))
            delay = 0.12 if mode == "sigkill" else 0.004 if mode.startswith("limit") else 0
            if not delay:
                self._reply(206, hdrs, body)
                return
            self._reply(206, hdrs, b"")
            for i in range(0, len(body), 8192):
                self.wfile.write(body[i : i + 8192])
                self.wfile.flush()
                time.sleep(delay)

    return Handler


def test_10_hostile_servers_and_crash_integrity(home: Path, work: Path):
    """Whatever a server or a crash does, a completed download is byte-exact."""
    data = os.urandom(8 * 1024 * 1024 + 777)
    modes = ("clean", "err_503", "ignore_range", "ignore_some", "short_close",
             "limit_1", "limit_2", "limit_rst", "sigkill")

    def run(mode: str):
        m_home, m_work = home / mode, work / mode
        m_home.mkdir()
        m_work.mkdir()
        env = make_env(m_home)
        st = {"lock": threading.Lock(), "gets": 0, "cur": 0}
        srv = RangeHTTPServer(("127.0.0.1", 0), make_hostile_handler(data, mode, st))
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        db = m_home / "cache" / "cache.db"

        def query(sql: str):
            con = sqlite3.connect(f"file:{db}?mode=ro", uri=True, timeout=5)
            try:
                return con.execute(sql).fetchall()
            finally:
                con.close()

        try:
            run_cli(["add", f"http://127.0.0.1:{srv.server_address[1]}/f.bin", "--location", str(m_work)], env, m_work)
            if mode == "sigkill":
                wait_for(lambda: query("SELECT 1 FROM segment_progress WHERE pos_byte > start_byte"),
                         desc="first checkpoint")
                time.sleep(0.5)  # more data arrives after the checkpoint and is lost with the process
                os.kill(int((m_home / "run" / "daemon.pid").read_text().split()[0]), signal.SIGKILL)
                before = st["gets"]
                time.sleep(0.2)
                run_cli(["start"], env, m_work)
                wait_for(lambda: st["gets"] > before, desc="automatic resume")
            row = wait_for(lambda: next((r for r in query("SELECT status, error_msg FROM tasks")
                                         if r[0] in ("completed", "failed")), None), timeout=60, desc=f"{mode} finish")
            assert row[0] == "completed", f"{mode}: {row}"
            got = (m_work / "f.bin").read_bytes()
            assert got == data, f"{mode}: completed download is corrupt ({len(got)} bytes)"
            run_cli(["stop"], env, m_work, check=False)
        finally:
            srv.shutdown()
            srv.server_close()

    with concurrent.futures.ThreadPoolExecutor(len(modes)) as ex:
        for f in [ex.submit(run, m) for m in modes]:
            f.result()
    print(f"[PASS] E2E 10: byte-exact under {len(modes)} hostile-server / crash scenarios")


def main():
    if not BIN.exists():
        print(f"Missing binary: {BIN}", file=sys.stderr)
        return 1
    suites = [
        ("suite1", test_1_start_and_auto_exit),
        ("suite2", test_2_http_segmented_and_dir_rules),
        ("suite3", test_3_pause_resume_and_info_cache),
        ("suite4", test_4_hls_aes128_and_dash),
        ("suite5", test_5_bittorrent_v1_v2_hybrid_and_selective),
        ("suite6", test_6_tasks_edit_schedule_shutdown_remote_autodl),
        ("suite7", test_7_ytdlp_fallback_and_integration),
        ("suite8", test_8_transmission_and_aria2_rpc),
        ("suite9", test_9_soulseek_multisource_and_failover),
        ("suite10", test_10_hostile_servers_and_crash_integrity),
    ]
    # `test_e2e.py 1 4 9` runs only those suites; separate processes may run different suites in parallel
    wanted = {f"suite{a.removeprefix('suite')}" for a in sys.argv[1:]}
    unknown = wanted - {name for name, _ in suites}
    if unknown:
        print(f"Unknown suite(s): {', '.join(sorted(unknown))}", file=sys.stderr)
        return 1
    if wanted:
        suites = [s for s in suites if s[0] in wanted]
    elif TEST_ROOT.exists():
        shutil.rmtree(TEST_ROOT)
    for name, _ in suites:
        for kind in ("home", "work"):
            shutil.rmtree(TEST_ROOT / f"{name}_{kind}", ignore_errors=True)

    for name, fn in suites:
        home = TEST_ROOT / f"{name}_home"
        work = TEST_ROOT / f"{name}_work"
        home.mkdir(parents=True, exist_ok=True)
        work.mkdir(parents=True, exist_ok=True)
        fn(home, work)

    for name, _ in suites:
        for kind in ("home", "work"):
            shutil.rmtree(TEST_ROOT / f"{name}_{kind}", ignore_errors=True)
    if not wanted:
        shutil.rmtree(TEST_ROOT, ignore_errors=True)
    print("\nALL E2E TESTS PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
