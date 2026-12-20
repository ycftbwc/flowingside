#!/usr/bin/env python3
"""Comprehensive end-to-end test suite for flowingside."""
import base64
import hashlib
import http.server
import json
import os
import shutil
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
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
        wait_for(lambda: out1.is_file() and hashlib.sha256(out1.read_bytes()).hexdigest() == expected_sha,
                 timeout=15.0, desc="HTTP segmented default-dir download")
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
    srv = RangeHTTPServer(("127.0.0.1", port), make_range_handler({"/slow.bin": payload}, throttle_delay=0.04))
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
        assert not any(p.name.startswith(".flowingside_ytdlp_") for p in dl_dir.iterdir())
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

        # Basic auth using token as password also works
        code, _, sg = tr_raw({"method": "session-get", "tag": 7}, auth=basic_tok, sid=sid)
        assert code == 200 and sg["result"] == "success" and sg["tag"] == 7, sg
        assert sg["arguments"]["rpc-version"] >= 14 and sg["arguments"]["download-dir"] == str(remote_dl)
        assert "units" in sg["arguments"]

        code, _, ss = tr_raw({"method": "session-stats"}, sid=sid)
        assert code == 200 and ss["result"] == "success" and "torrentCount" in ss["arguments"], ss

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

        code, _, tg = tr_raw({
            "method": "torrent-get",
            "arguments": {
                "ids": [tr_tid],
                "fields": ["id", "name", "hashString", "status", "files", "fileStats", "wanted"],
            },
        }, sid=sid)
        assert code == 200 and len(tg["arguments"]["torrents"]) == 1, tg
        tor = tg["arguments"]["torrents"][0]
        assert tor["status"] == 0 and len(tor["files"]) == 2 and tor["wanted"] == [1, 0], tor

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

        code, _, lm = a2_raw({"jsonrpc": "2.0", "id": 4, "method": "system.listMethods", "params": [tok]})
        assert code == 200 and "aria2.addUri" in lm["result"] and "aria2.addTorrent" in lm["result"], lm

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
        assert code == 200 and any(x["gid"] == t_gid and x["status"] == "paused" for x in tw["result"]), tw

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


def main():
    if not BIN.exists():
        print(f"Missing binary: {BIN}", file=sys.stderr)
        return 1
    if TEST_ROOT.exists():
        shutil.rmtree(TEST_ROOT)
    TEST_ROOT.mkdir(parents=True, exist_ok=True)

    suites = [
        ("suite1", test_1_start_and_auto_exit),
        ("suite2", test_2_http_segmented_and_dir_rules),
        ("suite3", test_3_pause_resume_and_info_cache),
        ("suite4", test_4_hls_aes128_and_dash),
        ("suite5", test_5_bittorrent_v1_v2_hybrid_and_selective),
        ("suite6", test_6_tasks_edit_schedule_shutdown_remote_autodl),
        ("suite7", test_7_ytdlp_fallback_and_integration),
        ("suite8", test_8_transmission_and_aria2_rpc),
    ]
    for name, fn in suites:
        home = TEST_ROOT / f"{name}_home"
        work = TEST_ROOT / f"{name}_work"
        home.mkdir(parents=True, exist_ok=True)
        work.mkdir(parents=True, exist_ok=True)
        fn(home, work)

    print("\nALL E2E TESTS PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
