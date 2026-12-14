#!/usr/bin/env python3
"""Incremental parallel build script for flowingside (N5000 RAM-aware)."""
import argparse
import concurrent.futures
import os
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SRC_DIR = ROOT / "src"
TEST_DIR = ROOT / "tests"
BUILD_DIR = ROOT / "build"
OBJ_DIR = BUILD_DIR / "obj"

BASE_CXXFLAGS = [
    "-std=c++23",
    "-Wall",
    "-Wextra",
    "-Wno-unused-parameter",
    "-fexceptions",
    "-pthread",
]

LIBTORRENT_FLAGS = [
    "-DTORRENT_LINKING_SHARED",
    "-DBOOST_ASIO_NO_DEPRECATED",
    "-DBOOST_SYSTEM_USE_UTF8",
    "-DTORRENT_ABI_VERSION=2",
    "-DTORRENT_USE_OPENSSL",
    "-DTORRENT_USE_LIBCRYPTO",
    "-DTORRENT_SSL_PEERS",
    "-DOPENSSL_NO_SSL2",
    "-DOPENSSL_NO_SSL3",
    "-DOPENSSL_NO_TLS1",
    "-DOPENSSL_NO_TLS1_1",
    "-DOPENSSL_NO_DTLS1",
]

LDFLAGS = [
    "-ltorrent-rasterbar",
    "-lcurl",
    "-lssh2",
    "-lsqlite3",
    "-luring",
    "-lpugixml",
    "-lssl",
    "-lcrypto",
    "-lz",
    "-lzstd",
    "-lpthread",
]


def needs_rebuild(src: Path, obj: Path, dep: Path) -> bool:
    if not obj.exists():
        return True
    obj_mtime = obj.stat().st_mtime
    if src.stat().st_mtime > obj_mtime:
        return True
    if not dep.exists():
        return True
    try:
        txt = dep.read_text()
        txt = txt.replace("\\\n", " ")
        if ":" in txt:
            deps_part = txt.split(":", 1)[1]
            for token in deps_part.split():
                p = Path(token)
                if not p.exists() or p.stat().st_mtime > obj_mtime:
                    return True
    except OSError:
        return True
    return False


def detect_libtorrent_flags() -> list[str]:
    for pc in ("pkg-config", "pkgconf"):
        if shutil.which(pc):
            res = subprocess.run([pc, "--cflags", "libtorrent-rasterbar"], capture_output=True, text=True)
            if res.returncode == 0 and res.stdout.strip():
                return shlex.split(res.stdout)
    return list(LIBTORRENT_FLAGS)


def compile_unit(src: Path, obj: Path, dep: Path, opt_flags: list[str], extra_flags: list[str]) -> float:
    t0 = time.monotonic()
    cmd = (
        ["g++"]
        + BASE_CXXFLAGS
        + opt_flags
        + extra_flags
        + ["-I", str(SRC_DIR), "-MMD", "-MF", str(dep), "-c", str(src), "-o", str(obj)]
    )
    res = subprocess.run(cmd, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Compile failed for {src.name}")
    dt = time.monotonic() - t0
    print(f"  [cc] {src.name} ({dt:.2f}s)", flush=True)
    return dt


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--release", action="store_true", help="Build portable optimized binary (-O3)")
    ap.add_argument("--native", action="store_true", help="Build CPU-native optimized binary (-O3 -march=native)")
    ap.add_argument("--test", action="store_true", help="Build and run C++ unit tests")
    ap.add_argument("--clean", action="store_true", help="Clean build directory first")
    ap.add_argument("-j", "--jobs", type=int, default=3, help="Parallel compile jobs (excluding torrent_engine)")
    args = ap.parse_args()

    if args.clean and BUILD_DIR.exists():
        shutil.rmtree(BUILD_DIR)

    OBJ_DIR.mkdir(parents=True, exist_ok=True)
    if args.native:
        opt_flags = ["-O3", "-march=native"]
    elif args.release:
        opt_flags = ["-O3"]
    else:
        opt_flags = ["-O2"]

    srcs = sorted(SRC_DIR.glob("*.cpp"))
    if not srcs:
        print("No source files found in src/", file=sys.stderr)
        return 1

    torrent_src = None
    normal_srcs = []
    for s in srcs:
        if s.name == "torrent_engine.cpp":
            torrent_src = s
        else:
            normal_srcs.append(s)

    t_start = time.monotonic()
    objs: list[Path] = []
    tasks = []
    for s in normal_srcs:
        obj = OBJ_DIR / f"{s.stem}.o"
        dep = OBJ_DIR / f"{s.stem}.d"
        objs.append(obj)
        if needs_rebuild(s, obj, dep):
            tasks.append((s, obj, dep))

    if tasks:
        print(f"Compiling {len(tasks)} translation unit(s) (workers={args.jobs})...", flush=True)
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
            futs = [ex.submit(compile_unit, s, o, d, opt_flags, []) for s, o, d in tasks]
            for fut in concurrent.futures.as_completed(futs):
                fut.result()

    if torrent_src is not None:
        t_obj = OBJ_DIR / "torrent_engine.o"
        t_dep = OBJ_DIR / "torrent_engine.d"
        objs.append(t_obj)
        if needs_rebuild(torrent_src, t_obj, t_dep):
            print("Compiling torrent_engine.cpp solo (libtorrent/Boost isolation)...", flush=True)
            compile_unit(torrent_src, t_obj, t_dep, opt_flags, detect_libtorrent_flags())

    bin_path = BUILD_DIR / "flowingside"
    need_link = not bin_path.exists() or any(o.stat().st_mtime > bin_path.stat().st_mtime for o in objs)
    if need_link:
        print("Linking build/flowingside...", flush=True)
        cmd = ["g++", "-std=c++23", "-pthread"] + [str(o) for o in objs] + ["-o", str(bin_path)] + LDFLAGS
        subprocess.run(cmd, check=True)

    if args.test:
        test_src = TEST_DIR / "test_unit.cpp"
        test_obj = OBJ_DIR / "test_unit.o"
        test_dep = OBJ_DIR / "test_unit.d"
        if needs_rebuild(test_src, test_obj, test_dep):
            compile_unit(test_src, test_obj, test_dep, opt_flags, [])
        lib_objs = [o for o in objs if o.name != "main.o"] + [test_obj]
        test_bin = BUILD_DIR / "test_unit"
        need_tlink = not test_bin.exists() or any(o.stat().st_mtime > test_bin.stat().st_mtime for o in lib_objs)
        if need_tlink:
            print("Linking build/test_unit...", flush=True)
            cmd = ["g++", "-std=c++23", "-pthread"] + [str(o) for o in lib_objs] + ["-o", str(test_bin)] + LDFLAGS
            subprocess.run(cmd, check=True)
        print("Running build/test_unit...", flush=True)
        subprocess.run([str(test_bin)], check=True)

    print(f"Done in {time.monotonic() - t_start:.2f}s -> {bin_path}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print(f"ERROR: {e}", file=sys.stderr)
        sys.exit(1)
