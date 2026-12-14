#!/usr/bin/env python3
"""Incremental parallel build script for flowingside (Linux + BSD portable)."""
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

FALLBACK_LIBTORRENT_FLAGS = [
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

FALLBACK_LDFLAGS = [
    "-ltorrent-rasterbar",
    "-lcurl",
    "-lssh2",
    "-lsqlite3",
    "-lpugixml",
    "-lssl",
    "-lcrypto",
    "-lz",
    "-lzstd",
    "-lpthread",
]


def dedup_preserve(items: list[str]) -> list[str]:
    seen: set[str] = set()
    out: list[str] = []
    for x in items:
        if x not in seen:
            seen.add(x)
            out.append(x)
    return out


def find_pkg_config() -> str | None:
    for pc in ("pkg-config", "pkgconf"):
        if shutil.which(pc):
            return pc
    return None


def pkg_query(pc: str | None, pkgs: list[str], mode: str) -> list[str]:
    if not pc:
        return []
    out: list[str] = []
    for p in pkgs:
        res = subprocess.run([pc, mode, p], capture_output=True, text=True)
        if res.returncode == 0 and res.stdout.strip():
            out.extend(shlex.split(res.stdout))
    return dedup_preserve(out)


def detect_cxx() -> str:
    env_cxx = os.environ.get("CXX", "").strip()
    if env_cxx:
        return env_cxx
    for cand in ("g++", "clang++", "c++"):
        if shutil.which(cand):
            return cand
    return "g++"


def detect_toolchain_flags() -> tuple[str, list[str], list[str], list[str]]:
    cxx = detect_cxx()
    pc = find_pkg_config()

    common_pkgs = ["libcurl", "libssh2", "sqlite3", "pugixml", "openssl", "zlib", "libzstd"]
    common_cflags = pkg_query(pc, common_pkgs, "--cflags")
    common_libs = pkg_query(pc, common_pkgs, "--libs")

    lt_cflags = pkg_query(pc, ["libtorrent-rasterbar"], "--cflags")
    lt_libs = pkg_query(pc, ["libtorrent-rasterbar"], "--libs")
    if not lt_cflags:
        lt_cflags = list(FALLBACK_LIBTORRENT_FLAGS)
    if not lt_libs:
        lt_libs = ["-ltorrent-rasterbar"]

    # Optional io_uring on Linux
    has_uring = False
    uring_cflags: list[str] = []
    uring_libs: list[str] = []
    if sys.platform.startswith("linux"):
        if pc:
            uc = pkg_query(pc, ["liburing"], "--cflags")
            ul = pkg_query(pc, ["liburing"], "--libs")
            if ul:
                has_uring = True
                uring_cflags = uc
                uring_libs = ul
        if not has_uring and Path("/usr/include/liburing.h").exists():
            has_uring = True
            uring_libs = ["-luring"]

    if has_uring:
        common_cflags.append("-DFLOWINGSIDE_HAVE_URING")
        common_cflags.extend(uring_cflags)

    ldflags = dedup_preserve(lt_libs + (common_libs if common_libs else FALLBACK_LDFLAGS[1:]) + uring_libs + ["-lpthread"])
    if not common_libs:
        ldflags = dedup_preserve(FALLBACK_LDFLAGS + uring_libs)

    return cxx, dedup_preserve(common_cflags), dedup_preserve(lt_cflags), ldflags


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


def compile_unit(cxx: str, src: Path, obj: Path, dep: Path, opt_flags: list[str], extra_flags: list[str]) -> float:
    t0 = time.monotonic()
    cmd = (
        [cxx]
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

    cxx, common_cflags, lt_cflags, ldflags = detect_toolchain_flags()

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
        print(f"Compiling {len(tasks)} translation unit(s) with {cxx} (workers={args.jobs})...", flush=True)
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
            futs = [ex.submit(compile_unit, cxx, s, o, d, opt_flags, common_cflags) for s, o, d in tasks]
            for fut in concurrent.futures.as_completed(futs):
                fut.result()

    if torrent_src is not None:
        t_obj = OBJ_DIR / "torrent_engine.o"
        t_dep = OBJ_DIR / "torrent_engine.d"
        objs.append(t_obj)
        if needs_rebuild(torrent_src, t_obj, t_dep):
            print("Compiling torrent_engine.cpp solo (libtorrent/Boost isolation)...", flush=True)
            compile_unit(cxx, torrent_src, t_obj, t_dep, opt_flags, common_cflags + lt_cflags)

    bin_path = BUILD_DIR / "flowingside"
    need_link = not bin_path.exists() or any(o.stat().st_mtime > bin_path.stat().st_mtime for o in objs)
    if need_link:
        print("Linking build/flowingside...", flush=True)
        cmd = [cxx, "-std=c++23", "-pthread"] + [str(o) for o in objs] + ["-o", str(bin_path)] + ldflags
        subprocess.run(cmd, check=True)

    if args.test:
        test_src = TEST_DIR / "test_unit.cpp"
        test_obj = OBJ_DIR / "test_unit.o"
        test_dep = OBJ_DIR / "test_unit.d"
        if needs_rebuild(test_src, test_obj, test_dep):
            compile_unit(cxx, test_src, test_obj, test_dep, opt_flags, common_cflags)
        lib_objs = [o for o in objs if o.name != "main.o"] + [test_obj]
        test_bin = BUILD_DIR / "test_unit"
        need_tlink = not test_bin.exists() or any(o.stat().st_mtime > test_bin.stat().st_mtime for o in lib_objs)
        if need_tlink:
            print("Linking build/test_unit...", flush=True)
            cmd = [cxx, "-std=c++23", "-pthread"] + [str(o) for o in lib_objs] + ["-o", str(test_bin)] + ldflags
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
