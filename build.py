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


def probe_link_flag(cxx: str, flag: str) -> bool:
    code = "int main() { return 0; }\n"
    res = subprocess.run(
        [cxx, "-x", "c++", "-", flag, "-o", os.devnull],
        input=code,
        capture_output=True,
        text=True,
    )
    return res.returncode == 0


def probe_compile_flag(cxx: str, flag: str) -> bool:
    code = "int f() { return 0; }\n"
    res = subprocess.run(
        [cxx, "-x", "c++", "-c", "-", flag, "-o", os.devnull],
        input=code,
        capture_output=True,
        text=True,
    )
    return res.returncode == 0


def detect_cxx_is_clang(cxx: str) -> bool:
    res = subprocess.run([cxx, "--version"], capture_output=True, text=True)
    return "clang" in (res.stdout + res.stderr).lower()


def detect_opt_flags(cxx: str, native: bool, release: bool, lto: bool, profile: bool,
                     pgo_dir: str | None = None, pgo_use: bool = False) -> tuple[list[str], list[str]]:
    if native or profile or pgo_dir:
        opt = ["-O3", "-march=native", "-DNDEBUG"]
    elif release:
        opt = ["-O3", "-DNDEBUG"]
    else:
        opt = ["-O2"]
    link_extra: list[str] = []
    if profile:
        opt.extend(["-g", "-fno-omit-frame-pointer"])
    elif native or release or pgo_dir:
        if probe_compile_flag(cxx, "-fomit-frame-pointer"):
            opt.append("-fomit-frame-pointer")
    if (native or pgo_dir) and not profile and probe_compile_flag(cxx, "-fno-plt"):
        opt.append("-fno-plt")
    if native or release or profile or pgo_dir:
        if probe_compile_flag(cxx, "-ffunction-sections") and probe_compile_flag(cxx, "-fdata-sections"):
            opt.extend(["-ffunction-sections", "-fdata-sections"])
        for lf in ("-Wl,--gc-sections", "-Wl,-O1", "-Wl,--as-needed"):
            if probe_link_flag(cxx, lf):
                link_extra.append(lf)
        if lto:
            lto_flag = "-flto=thin" if detect_cxx_is_clang(cxx) else "-flto=2"
            if probe_compile_flag(cxx, lto_flag) and probe_link_flag(cxx, lto_flag):
                opt.append(lto_flag)
                link_extra.append(lto_flag)
    if pgo_dir:
        is_clang = detect_cxx_is_clang(cxx)
        if not pgo_use:
            if is_clang:
                opt.append(f"-fprofile-instr-generate={pgo_dir}/default.profraw")
                link_extra.append(f"-fprofile-instr-generate={pgo_dir}/default.profraw")
            else:
                opt.append(f"-fprofile-generate={pgo_dir}")
                link_extra.append(f"-fprofile-generate={pgo_dir}")
        else:
            if is_clang:
                opt.append(f"-fprofile-instr-use={pgo_dir}/merged.profdata")
            else:
                opt.extend([f"-fprofile-use={pgo_dir}", "-fprofile-correction", "-Wno-missing-profile"])
    return opt, link_extra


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


def flags_changed(stamp_text: str) -> bool:
    """Objects built with other flags must not be reused, or --native/--release silently mix."""
    stamp = OBJ_DIR / "flags.stamp"
    if stamp.exists() and stamp.read_text() == stamp_text:
        return False
    # Drop the stamp first so an interrupted rebuild cannot leave mixed objects behind a valid stamp
    stamp.unlink(missing_ok=True)
    for f in list(OBJ_DIR.glob("*.o")) + list(OBJ_DIR.glob("*.d")):
        f.unlink()
    stamp.write_text(stamp_text)
    return True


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


def build_all(cxx: str, common_cflags: list[str], lt_cflags: list[str], ldflags_base: list[str],
              opt_flags: list[str], link_extra: list[str], jobs: int,
              run_test: bool, run_bench: bool, force_rebuild: bool = False) -> Path:
    OBJ_DIR.mkdir(parents=True, exist_ok=True)
    ldflags = dedup_preserve(ldflags_base + link_extra)
    if flags_changed("\n".join([cxx, *opt_flags, "--", *common_cflags, "--", *lt_cflags, "--", *ldflags])):
        force_rebuild = True

    srcs = sorted(SRC_DIR.glob("*.cpp"))
    if not srcs:
        raise RuntimeError("No source files found in src/")

    torrent_src = None
    normal_srcs = []
    for s in srcs:
        if s.name == "torrent_engine.cpp":
            torrent_src = s
        else:
            normal_srcs.append(s)

    objs: list[Path] = []
    tasks = []
    for s in normal_srcs:
        obj = OBJ_DIR / f"{s.stem}.o"
        dep = OBJ_DIR / f"{s.stem}.d"
        objs.append(obj)
        if force_rebuild or needs_rebuild(s, obj, dep):
            tasks.append((s, obj, dep))

    if tasks:
        print(f"Compiling {len(tasks)} translation unit(s) with {cxx} (workers={jobs})...", flush=True)
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as ex:
            futs = [ex.submit(compile_unit, cxx, s, o, d, opt_flags, common_cflags) for s, o, d in tasks]
            for fut in concurrent.futures.as_completed(futs):
                fut.result()

    if torrent_src is not None:
        t_obj = OBJ_DIR / "torrent_engine.o"
        t_dep = OBJ_DIR / "torrent_engine.d"
        objs.append(t_obj)
        if force_rebuild or needs_rebuild(torrent_src, t_obj, t_dep):
            print("Compiling torrent_engine.cpp solo (libtorrent/Boost isolation)...", flush=True)
            compile_unit(cxx, torrent_src, t_obj, t_dep, opt_flags, common_cflags + lt_cflags)

    bin_path = BUILD_DIR / "flowingside"
    need_link = force_rebuild or not bin_path.exists() or any(o.stat().st_mtime > bin_path.stat().st_mtime for o in objs)
    if need_link:
        print("Linking build/flowingside...", flush=True)
        cmd = [cxx, "-std=c++23", "-pthread"] + link_extra + [str(o) for o in objs] + ["-o", str(bin_path)] + [f for f in ldflags if f not in link_extra]
        subprocess.run(cmd, check=True)

    if run_test:
        test_src = TEST_DIR / "test_unit.cpp"
        test_obj = OBJ_DIR / "test_unit.o"
        test_dep = OBJ_DIR / "test_unit.d"
        if force_rebuild or needs_rebuild(test_src, test_obj, test_dep):
            compile_unit(cxx, test_src, test_obj, test_dep, opt_flags + ["-UNDEBUG"], common_cflags)
        lib_objs = [o for o in objs if o.name != "main.o"] + [test_obj]
        test_bin = BUILD_DIR / "test_unit"
        need_tlink = force_rebuild or not test_bin.exists() or any(o.stat().st_mtime > test_bin.stat().st_mtime for o in lib_objs)
        if need_tlink:
            print("Linking build/test_unit...", flush=True)
            cmd = [cxx, "-std=c++23", "-pthread"] + link_extra + [str(o) for o in lib_objs] + ["-o", str(test_bin)] + [f for f in ldflags if f not in link_extra]
            subprocess.run(cmd, check=True)
        print("Running build/test_unit...", flush=True)
        subprocess.run([str(test_bin)], check=True)

    if run_bench:
        bench_src = TEST_DIR / "bench.cpp"
        bench_obj = OBJ_DIR / "bench.o"
        bench_dep = OBJ_DIR / "bench.d"
        if force_rebuild or needs_rebuild(bench_src, bench_obj, bench_dep):
            compile_unit(cxx, bench_src, bench_obj, bench_dep, opt_flags, common_cflags)
        lib_objs = [o for o in objs if o.name != "main.o"] + [bench_obj]
        bench_bin = BUILD_DIR / "bench"
        need_blink = force_rebuild or not bench_bin.exists() or any(o.stat().st_mtime > bench_bin.stat().st_mtime for o in lib_objs)
        if need_blink:
            print("Linking build/bench...", flush=True)
            cmd = [cxx, "-std=c++23", "-pthread"] + link_extra + [str(o) for o in lib_objs] + ["-o", str(bench_bin)] + [f for f in ldflags if f not in link_extra]
            subprocess.run(cmd, check=True)
        print("Running build/bench...", flush=True)
        subprocess.run([str(bench_bin)], check=True)

    return bin_path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--release", action="store_true", help="Build portable optimized binary (-O3 -DNDEBUG)")
    ap.add_argument("--native", action="store_true", help="Build CPU-native optimized binary (-O3 -march=native -DNDEBUG)")
    ap.add_argument("--lto", action="store_true", help="Enable LTO (-flto=2 on GCC / -flto=thin on Clang)")
    ap.add_argument("--profile", action="store_true", help="Build native optimized binary with -g -fno-omit-frame-pointer for CPU profiling")
    ap.add_argument("--pgo", action="store_true", help="Enable 2-stage Profile-Guided Optimization using bench + test_unit")
    ap.add_argument("--test", action="store_true", help="Build and run C++ unit tests")
    ap.add_argument("--bench", action="store_true", help="Build and run C++ micro-benchmark suite")
    ap.add_argument("--clean", action="store_true", help="Clean build directory first")
    ap.add_argument("-j", "--jobs", type=int, default=3, help="Parallel compile jobs (excluding torrent_engine)")
    args = ap.parse_args()

    if args.clean and BUILD_DIR.exists():
        shutil.rmtree(BUILD_DIR)

    OBJ_DIR.mkdir(parents=True, exist_ok=True)
    cxx, common_cflags, lt_cflags, ldflags = detect_toolchain_flags()
    t_start = time.monotonic()

    if args.pgo:
        pgo_dir = BUILD_DIR / "pgo"
        if pgo_dir.exists():
            shutil.rmtree(pgo_dir)
        pgo_dir.mkdir(parents=True, exist_ok=True)
        print("=== PGO Stage 1/2: Instrumented build & training ===", flush=True)
        opt1, link1 = detect_opt_flags(cxx, True, args.release, args.lto, False, str(pgo_dir), False)
        build_all(cxx, common_cflags, lt_cflags, ldflags, opt1, link1, args.jobs, True, True, force_rebuild=True)
        if detect_cxx_is_clang(cxx):
            subprocess.run(["llvm-profdata", "merge", "-output", str(pgo_dir / "merged.profdata"),
                            str(pgo_dir / "default.profraw")], check=True)
        print("=== PGO Stage 2/2: Profile-guided optimized build ===", flush=True)
        opt2, link2 = detect_opt_flags(cxx, True, args.release, args.lto, False, str(pgo_dir), True)
        bin_path = build_all(cxx, common_cflags, lt_cflags, ldflags, opt2, link2, args.jobs, args.test, args.bench, force_rebuild=True)
        shutil.rmtree(pgo_dir, ignore_errors=True)
    else:
        opt_flags, link_extra = detect_opt_flags(cxx, args.native, args.release, args.lto, args.profile)
        bin_path = build_all(cxx, common_cflags, lt_cflags, ldflags, opt_flags, link_extra, args.jobs, args.test, args.bench)

    print(f"Done in {time.monotonic() - t_start:.2f}s -> {bin_path}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print(f"ERROR: {e}", file=sys.stderr)
        sys.exit(1)
