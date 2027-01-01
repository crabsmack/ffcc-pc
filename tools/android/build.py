"""Build the port for Android with the NDK: libffcc.so (arm64-v8a) and ffcc, the program that loads it.

    python -I tools/android/build.py [--worker NAME] [--abi arm64-v8a|x86_64] [--jobs N] [--no-windows]
           [--stages aurora,mgba,netlibs,port,link] [--app] [--fetch] [--online] [--fused] [--json OUT]

--app: the APK too (tools/android/app/, Gradle offline, the debug key), and only the APK when --stages is "app".
--fetch: first downloads the pinned packages that aren't in <artifacts> yet (without it a missing one stops the build).
--online: Gradle may download its Android plugin (the first time on a machine).
--fused: a wrong build on purpose, as worker <NAME>-fused: multiply-adds fused everywhere, which the digests must catch.
It runs on Windows, with nothing from WSL. Modelled on tools/linux/build.py + inwsl.py, whose functions it uses: the same units
(tools/port/units.toml + port/), the same long -> int mirror (LP64), tools/port/build.py's sets and flags.

What differs from the Linux build:
  toolchain  the installed NDK's sysroot and linker (ANDROID_HOME; NDK below), API level API. The game's and the port's units
             take the pinned clang the PC builds use (config/pins.toml llvm_version), not the NDK's: clang 23 leaves out
             stores into an object being destroyed and the NDK's 19 keeps them, and online play compares the freed memory
             too (measured 2026-12-30, mp2_minigame_pre tick 4228: CMesh::CDisplayList's m_data).
  addresses  Android runs only position independent code, but the game keeps addresses of its own statics in 32-bit
             slots, and online play compares memory that holds them. So the game is a shared library that the small
             program tools/android/native/loader.cpp has the system's linker load at exactly tools/port/build.py's
             BASE (android_dlopen_ext, ANDROID_DLEXT_RESERVED_ADDRESS).
  floats     arm64 always has fused multiply-add, and clang contracts a*b+c by default. The units the PC builds
             compile without -mfma round twice there, so here every one gets -ffp-contract=off; the game's own
             (GAME_FP, MSL_FP) keep contraction on, as the DOL has it.
  Dawn, nod  Aurora's Dawn for Android is prebuilt (PACKAGES below); nod is built here from source (config/pins.toml
             [android.nod]). Without their packages in <artifacts>/android/dl/ Aurora compiles against the Linux
             package's headers and the link takes a stand-in from tools/android/native/ (a WebGPU that draws nothing, a
             reader of plain ISO images): enough to run the game's rules without a picture, but no app.

Output: <artifacts>/android/port/<worker>-<abi>/ {bin/libffcc.so, bin/ffcc, bin/ffcc.ranges, bin/libffcc.map, app/ffcc-dev.apk,
result.json, build/obj/*.log}.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import time
import tomllib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "linux"))
sys.path.insert(0, str(HERE.parent / "p8"))
sys.path.insert(0, str(HERE.parent / "port"))
sys.path.insert(0, str(HERE.parent))   # tools/
import inwsl  # noqa: E402  (tools/linux/inwsl.py: the Linux build's functions)
import pipeline_seed  # noqa: E402  (tools/port/pipeline_seed.py)
import presence  # noqa: E402
import repo  # noqa: E402
import secp256k1  # noqa: E402  (tools/p8/secp256k1.py)

ROOT = repo.ROOT
VERSION = 1
NDK = "28.2.13676358"
API = 29            # Android 10: the first with ELF thread-local storage in bionic
TRIPLE = {"arm64-v8a": "aarch64-linux-android", "x86_64": "x86_64-linux-android"}
# in <artifacts>/android/dl/ (--fetch), checked before it is used
PACKAGES = {"arm64-v8a": {"dawn": {
    "file": "dawn-android-aarch64.tar.gz", "size": 11924096,
    "sha256": "76427f76b30071bdaea0a9a2c25a78650c33bebedf7e1a0e873084b0a61616c1",   # GitHub's release API, 2026-12-30
    "url": "https://github.com/encounter/dawn/releases/download/v20260807.225922/dawn-android-aarch64.tar.gz"}}}
NATIVE = HERE / "native"
# NDK r28's libc++ (19) has std::jthread and std::stop_token, which Aurora uses, only behind this switch
CXX = ["-fexperimental-library"]
UNIT_EXTRA = {"port/main.cpp": ["-Dmain=ffcc_main"]}   # port/compat/linux/android_entry.cpp calls it


def say(m: str) -> None:
    print(f"[android] {m}", flush=True)


def P(p) -> str:
    return Path(p).as_posix()


def arg(argv: list[str], name: str, default: str | None = None) -> str | None:
    return argv[argv.index(name) + 1] if name in argv else default


def rq(a) -> str:
    return '"' + str(a).replace("\\", "\\\\").replace('"', '\\"') + '"'


def junction(link: Path, target: Path) -> None:
    if os.path.isjunction(link):
        if os.path.realpath(link) == os.path.realpath(target):
            return
        os.rmdir(link)   # the junction, never what it points to
    link.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)], check=True, capture_output=True)


class Ctx:
    def __init__(self, abi: str, worker: str, jobs: int, fused: bool = False):
        self.abi, self.worker, self.jobs, self.fused = abi, worker, jobs, fused
        self.triple = TRIPLE[abi]
        home = os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT")
        self.ndk = Path(home or "") / "ndk" / NDK
        if not home or not (self.ndk / "build/cmake/android.toolchain.cmake").exists():
            raise SystemExit(f"Android NDK {NDK} not found under ANDROID_HOME ({home}): sdkmanager \"ndk;{NDK}\"")
        self.llvm = self.ndk / "toolchains/llvm/prebuilt/windows-x86_64"
        self.bin = self.llvm / "bin"
        self.pc_llvm = repo.artifacts() / "toolchain" / f"llvm-{repo.pins()['toolchain']['llvm_version']}" / "bin"
        if not (self.pc_llvm / "clang++.exe").exists():
            raise SystemExit(f"the pinned clang isn't at {self.pc_llvm}: tools/toolchain.py")
        venv = repo.artifacts() / "toolchain" / "venv" / "Scripts"
        self.cmake, self.ninja = venv / "cmake.exe", venv / "ninja.exe"
        self.pins = repo.pins()
        self.root = repo.artifacts() / "android"
        self.win = repo.artifacts() / "port" / f"{worker}-release"
        self.out = self.root / "port" / f"{worker}{'-fused' if fused else ''}-{abi}"

    def cmake_args(self) -> list[str]:
        return ["-G", "Ninja", f"-DCMAKE_MAKE_PROGRAM={P(self.ninja)}",
                f"-DCMAKE_TOOLCHAIN_FILE={P(self.ndk / 'build/cmake/android.toolchain.cmake')}",
                f"-DANDROID_ABI={self.abi}", f"-DANDROID_PLATFORM=android-{API}", "-DANDROID_STL=c++_static",
                "-DCMAKE_POSITION_INDEPENDENT_CODE=ON"]

    def key(self, *x) -> str:
        return hashlib.sha256(json.dumps([VERSION, NDK, API, self.abi, *x], sort_keys=True, default=str).encode()).hexdigest()[:16]

    def package(self, name: str) -> Path | None:
        p = PACKAGES.get(self.abi, {}).get(name)
        f = self.root / "dl" / p["file"] if p else None
        if not f or not f.exists():
            return None
        if inwsl.sha256(f) != p["sha256"]:
            raise SystemExit(f"{f}: not the pinned SHA-256")
        return f


def fetch(c: Ctx) -> None:
    """The packages the build reads from <artifacts>/android/dl and linux/dl, those that aren't there yet."""
    import env   # tools/linux/env.py: a pinned download
    lp, np = c.pins["linux"]["packages"], c.pins["android"]["nod"]
    for where, p in [*(("android", p) for p in PACKAGES[c.abi].values()), ("android", np["source"]), ("android", np["crates"]),
                     *(("linux", lp[k]) for k in ("dawn_prebuilt", "nod_prebuilt", "sdl3_source"))]:
        env.fetch(p["url"], p["sha256"], repo.artifacts() / where / "dl" / p["file"])


def run(cmd: list, log: Path) -> int:
    r = inwsl.sh(cmd, log)
    return r.returncode


# --- Aurora ---------------------------------------------------------------------------------------
def headers_of(c: Ctx, d: Path) -> tuple[Path, Path]:
    """The Linux packages' headers (webgpu.h, dawn/native, nod.h): the same release as Android's, no library used."""
    lp = c.pins["linux"]["packages"]
    out = []
    for k in ("dawn_prebuilt", "nod_prebuilt"):
        f = repo.artifacts() / "linux" / "dl" / lp[k]["file"]
        if not f.exists() or inwsl.sha256(f) != lp[k]["sha256"]:
            raise SystemExit(f"{f}: missing or not the pin (tools/linux/build.py fetches it)")
        dst = d / "headers" / k
        with tarfile.open(f) as t:
            t.extractall(dst, members=[m for m in t.getmembers() if "/include/" in f"/{m.name}/"], filter="data")
        out.append(next(p for p in dst.rglob("include") if p.is_dir()))
    return out[0], out[1]


def aurora(c: Ctx, au_win: dict) -> dict:
    files = sorted(p.name for p in (ROOT / "tools" / "aurora" / "cmake").iterdir())
    key = c.key("aurora", CXX, au_win["key"], c.pins["aurora"]["cmake_options"], c.package("dawn") is not None, files)
    return inwsl.keyed(c.root / "aurora" / key, lambda d: aurora_build(c, d, key, au_win["key"]))


def aurora_build(c: Ctx, d: Path, key: str, win_key: str) -> dict:   # cachelock: keyed() holds the key's lock
    t0 = time.time()
    wk = repo.artifacts() / "aurora" / "keys" / win_key
    shutil.copytree(wk / "tree", d / "tree", symlinks=True)
    # every source archive the Windows configure fetched and checked, copied: nothing is downloaded, and the shared
    # cache is never written to
    deps = []
    for s in sorted((wk / "build" / "_deps").glob("*-src")):
        name = s.name[:-4]
        if name.endswith("_prebuilt"):
            continue
        shutil.copytree(s, d / "deps" / name, symlinks=True)
        deps.append(f"-DFETCHCONTENT_SOURCE_DIR_{name.upper()}={P(d / 'deps' / name)}")
    sp = c.pins["linux"]["packages"]["sdl3_source"]
    tgz = repo.artifacts() / "linux" / "dl" / sp["file"]
    if not tgz.exists() or inwsl.sha256(tgz) != sp["sha256"]:
        return {"ok": False, "error": f"{tgz}: missing or not the pin"}
    with tarfile.open(tgz) as t:
        t.extractall(d / "x", filter="data")
    next(iter((d / "x").iterdir())).rename(d / "deps" / "SDL")
    for patch in ("apply-sdl3-android-nintendo-auto-mapping", "apply-sdl3-android-security-exception"):   # Aurora's own
        if run([c.cmake, f"-DSDL_SOURCE_DIR={P(d / 'deps' / 'SDL')}", "-P", d / "tree/cmake/patches" / f"{patch}.cmake"],
               d / f"{patch}.log"):
            return {"ok": False, "error": f"{patch}: failed ({d / (patch + '.log')})"}
    dawn_inc, nod_inc = headers_of(c, d)
    dawn = c.package("dawn")
    st = d / "standin"
    st.mkdir()
    (st / "nodConfig.cmake").write_text(
        f'add_library(nod::nod INTERFACE IMPORTED GLOBAL)\nset_target_properties(nod::nod PROPERTIES '
        f'INTERFACE_INCLUDE_DIRECTORIES "{P(nod_inc)}")\n')
    dawn_args = ["-DAURORA_DAWN_PROVIDER=package", f"-DAURORA_DAWN_PACKAGE_URL=file://{P(dawn)}"] if dawn else [
        "-DAURORA_DAWN_PROVIDER=system", f"-DDawn_DIR={P(st)}"]
    if not dawn:
        (st / "DawnConfig.cmake").write_text(
            f'add_library(dawn::webgpu_dawn INTERFACE IMPORTED GLOBAL)\nset_target_properties(dawn::webgpu_dawn PROPERTIES '
            f'INTERFACE_INCLUDE_DIRECTORIES "{P(dawn_inc)}")\n')
    b = d / "build"
    cmd = [c.cmake, "-S", ROOT / "tools/aurora/cmake", "-B", b, *c.cmake_args(), f"-DAURORA_SOURCE_DIR={P(d / 'tree')}",
           f"-DCMAKE_BUILD_TYPE={c.pins['aurora']['build_type']}", *c.pins["aurora"]["cmake_options"],
           "-DAURORA_SDL3_PROVIDER=vendor", f"-DFETCHCONTENT_SOURCE_DIR_SDL={P(d / 'deps' / 'SDL')}", *deps,
           "-DFETCHCONTENT_FULLY_DISCONNECTED=OFF", *dawn_args, "-DAURORA_NOD_PROVIDER=system", f"-Dnod_DIR={P(st)}",
           # Aurora's float code is compiled without fused multiply-add on the PC
           "-DCMAKE_C_FLAGS=-ffp-contract=off", f"-DCMAKE_CXX_FLAGS=-ffp-contract=off {' '.join(CXX)}",
           # the probe program only names the libraries: stand-ins may leave it with undefined symbols
           "-DCMAKE_EXE_LINKER_FLAGS=-Wl,--unresolved-symbols=ignore-all"]
    if run(cmd, d / "configure.log"):
        return {"ok": False, "error": f"configure failed ({d / 'configure.log'})"}
    rc = run([c.ninja, "-C", b, f"-j{c.jobs}", "-k", "0", "aurora_linkinfo"], d / "build.log")
    nj = (b / "build.ninja").read_text(encoding="utf-8")
    objs = [ln.split()[1].rstrip(":") for ln in nj.splitlines() if ln.startswith("build ") and ": C" in ln and ".o:" in ln]
    logt = (d / "build.log").read_text(encoding="utf-8", errors="replace")
    failed = re.findall(r"^FAILED: (?:\[code=\d+\] )?(\S+)", logt, re.M)
    at = dict(re.findall(r"^  (\w+) = (.*)$", re.search(
        r"build CMakeFiles/aurora_linkinfo\.dir/linkinfo\.cpp\.o:.*?\n((?:  .*\n)+)", nj).group(1), re.M))
    la = dict(re.findall(r"^  (\w+) = (.*)$", re.search(r"build aurora_linkinfo:.*?\n((?:  .*\n)+)", nj).group(1), re.M))
    libs = [a if a.startswith("-") or Path(a).is_absolute() else P(b / a) for a in shlex.split(la["LINK_LIBRARIES"])]
    # shlex eats nothing here: CMake writes forward slashes; an include flag may be two words (-isystem X)
    return {"ok": rc == 0, "error": None if rc == 0 else f"build failed: {failed[:8]} ({d / 'build.log'})", "key": key,
            "win_key": win_key, "dir": str(d), "dawn": "package" if dawn else "stand-in",
            "defines": shlex.split(at.get("DEFINES", "")), "includes": shlex.split(at.get("INCLUDES", "")), "libs": libs,
            "objects_built": sum((b / o).exists() for o in objs), "failed": failed, "sdl_java": P(
                d / "deps/SDL/android-project/app/src/main/java"), "seconds": round(time.time() - t0)}


# --- nod ------------------------------------------------------------------------------------------
NOD_FEATURES = "threading,compress-bzip2-static,compress-lzma-static,compress-zlib-static,compress-zstd-static"   # as in nod's releases


def nod(c: Ctx) -> dict:
    """libnod.a, built offline from nod's source and its release's archive of crates; {"ok": False, "stand_in": True}
    when they or Rust aren't here."""
    p = c.pins["android"]["nod"]
    dl = [c.root / "dl" / p[k]["file"] for k in ("source", "crates")]
    cargo = shutil.which("cargo")
    rustc = subprocess.run(["rustc", "--version"], capture_output=True, text=True).stdout.split()[1:2] if cargo else []
    if rustc != [p["rustc"]] or not all(f.exists() for f in dl):
        return {"ok": False, "stand_in": True, "error": f"needs rustc {p['rustc']} with aarch64-linux-android, and in {dl[0].parent}: "
                                                        + ", ".join(p[k]["url"] for k in ("source", "crates"))}
    for f, k in zip(dl, ("source", "crates")):
        if inwsl.sha256(f) != p[k]["sha256"]:
            raise SystemExit(f"{f}: not the pinned SHA-256")
    key = c.key("nod", p, NOD_FEATURES, 2)
    return inwsl.keyed(c.root / "nod" / key, lambda d: nod_build(c, d, dl, cargo))


def nod_build(c: Ctx, d: Path, dl: list[Path], cargo: str) -> dict:   # cachelock: keyed() holds the key's lock
    t0 = time.time()
    tar = Path(os.environ["SystemRoot"]) / "System32" / "tar.exe"   # Windows' own reads .zst; Python 3.13 doesn't
    subprocess.run([tar, "-xf", dl[0], "-C", d], check=True)
    src = next(p for p in d.iterdir() if p.is_dir())
    subprocess.run([tar, "-xf", dl[1], "-C", src], check=True)   # vendor/, and .cargo/config.toml, which points to it
    # The archive is made for Linux: crates only Windows needs are empty. One of them is asked for a random number here, by
    # jobserver, a helper of the build that doesn't go into the library.
    g = src / "vendor" / "getrandom"
    code = b"pub fn u32() -> std::io::Result<u32> { Ok(std::process::id()) }\n"
    (g / "src/lib.rs").write_bytes(code)
    sums = json.loads((g / ".cargo-checksum.json").read_text(encoding="utf-8"))
    sums["files"]["src/lib.rs"] = hashlib.sha256(code).hexdigest()
    (g / ".cargo-checksum.json").write_text(json.dumps(sums), encoding="utf-8")
    env = {**os.environ, "CARGO_TARGET_DIR": str(d / "target"), "RUSTFLAGS": f"--remap-path-prefix={src}=nod",
           "CC_aarch64_linux_android": P(c.bin / "clang.exe"), "AR_aarch64_linux_android": P(c.bin / "llvm-ar.exe"),
           "RANLIB_aarch64_linux_android": P(c.bin / "llvm-ranlib.exe"),
           "CFLAGS_aarch64_linux_android": f"--target={c.triple}{API} -fPIC -ffile-prefix-map={P(src)}=nod"}
    what = ["--offline", "--locked", "-p", "nod-ffi", "--target", c.triple, "--no-default-features", "--features", NOD_FEATURES]
    r = subprocess.run([cargo, "rustc", *what, "--lib", "--release", "--crate-type", "staticlib", "-j", str(c.jobs)], cwd=src, env=env,
                       capture_output=True, text=True, errors="replace")
    (d / "build.log").write_text(r.stdout + r.stderr, encoding="utf-8")
    lib = d / "libnod.a"
    if r.returncode:
        return {"ok": False, "error": f"cargo failed ({d / 'build.log'})"}
    shutil.copy2(d / "target" / c.triple / "release" / "libnod.a", lib)
    tree = subprocess.run([cargo, "tree", *what, "-e", "normal", "--prefix", "none", "--format", "{p} | {l}"], cwd=src, env=env,
                          capture_output=True, text=True, check=True).stdout
    text = "The Rust crates in nod, and the C libraries in some of them, each with its licence.\n"
    for ln in sorted({x.removesuffix(" (*)") for x in tree.splitlines() if "(proc-macro)" not in x and not x.startswith("nod")}):
        name, licence = ln.split(" | ")
        v = src / "vendor" / name.split()[0]
        own = sorted(v.glob("LICENSE-MIT")) or sorted(v.glob("LICENSE.Mit")) or sorted(v.glob("LICENSE"))
        own += [x for n in ("COPYRIGHT", "LICENSE-WHATWG", "LICENSE-THIRD-PARTY", "zstd/LICENSE", "xz/COPYING", "xz/COPYING.0BSD", "bzip2-1.0.8/LICENSE",
                            "src/zlib/LICENSE") if (x := v / n).exists()]
        if not own:
            return {"ok": False, "error": f"{name}: no licence file"}
        text += f"\n\n======== {name}: {licence}\n" + "".join(f"\n{x.read_text(encoding='utf-8', errors='replace').strip()}\n" for x in own)
    (d / "crates.txt").write_text(text, encoding="utf-8")
    root = Path(subprocess.run(["rustc", "--print", "sysroot"], capture_output=True, text=True, check=True).stdout.strip())
    shutil.copy2(root / "share/doc/rust/COPYRIGHT-library.html", d / "COPYRIGHT-library.html")   # Rust's own library, in libnod.a too
    shutil.rmtree(d / "target", ignore_errors=True)
    return {"ok": True, "lib": P(lib), "include": P(src / "nod-ffi" / "include"), "dir": str(d), "seconds": round(time.time() - t0)}


# --- mGBA, recomp-net, rbengine -------------------------------------------------------------------
def mgba(c: Ctx) -> dict:
    p = c.pins["mgba"]
    opts, ren = inwsl.mgba_options(ROOT)
    ren = {**ren, **inwsl.MGBA_LINUX_RENAMES}
    tgz = repo.artifacts() / "p3" / "mgba" / "dl" / f"mgba-{p['commit']}.tar.gz"
    if not tgz.exists() or inwsl.sha256(tgz) != p["sha256"]:
        return {"ok": False, "error": f"{tgz}: missing or not the pin"}
    key = c.key("mgba", p["commit"], opts, ren)

    def build(d: Path) -> dict:
        with tarfile.open(tgz) as t:
            t.extractall(d / "x", filter="data")
        tree, b = d / "tree", d / "build"
        next(iter((d / "x").iterdir())).rename(tree)
        cmd = [c.cmake, "-S", tree, "-B", b, *c.cmake_args(), "-DCMAKE_BUILD_TYPE=Release",
               "-DCMAKE_C_FLAGS=" + " ".join([*(f"-D{a}={v}" for a, v in ren.items()), "-fvisibility=hidden"]),
               *[f"-D{k}={v}" for k, v in opts.items()]]
        if run(cmd, d / "configure.log"):
            return {"ok": False, "error": f"configure failed ({d / 'configure.log'})"}
        if run([c.ninja, "-C", b, f"-j{c.jobs}", "mgba"], d / "build.log"):
            return {"ok": False, "error": f"build failed ({d / 'build.log'})"}
        nj = (b / "build.ninja").read_text(encoding="utf-8", errors="replace")
        defs = sorted(set(re.findall(r"-D(\w+(?:=\S+)?)", " ".join(
            ln for ln in nj.splitlines() if ln.strip().startswith("DEFINES"))))) + [f"{a}={v}" for a, v in ren.items()]
        return {"ok": True, "lib": P(next(b.glob("libmgba*.a"))), "include_dirs": [P(tree / "include"), P(b / "include")],
                "defines": defs}
    return inwsl.keyed(c.root / "mgba" / key, build)


def netlibs(c: Ctx) -> dict:
    src = (ROOT / "tools/p6/netlibs.py").read_text(encoding="utf-8")
    ns: dict = {}
    exec("LINKED = " + re.search(r"^LINKED = (\{.*?\n\})", src, re.S | re.M).group(1), {}, ns)   # noqa: S102 (this repo's)
    trees = {}
    for name in ns["LINKED"]:
        files = sorted((ROOT / "tools/p6/patches" / name).glob("*.patch"))
        pt = [[f.name, hashlib.sha256(f.read_bytes()).hexdigest()] for f in files]
        pk = hashlib.sha256(json.dumps(pt).encode()).hexdigest()[:12] if pt else ""
        r = repo.artifacts() / "p6/netlibs/src" / (f"{name}-{c.pins[name]['commit']}" + (f"-{pk}" if pk else ""))
        subs = [x for x in r.iterdir() if x.is_dir()] if r.exists() else []
        if len(subs) != 1:
            return {"ok": False, "error": f"{r}: not extracted (the Windows build makes it)"}
        trees[name] = subs[0]
    key = c.key("netlibs", {k: P(v) for k, v in trees.items()}, ns["LINKED"])

    def build(d: Path) -> dict:
        libs, incs = [], []
        for name, (target, _f, opts) in ns["LINKED"].items():
            b = d / name
            cmd = [c.cmake, "-S", trees[name], "-B", b, *c.cmake_args(), "-DCMAKE_BUILD_TYPE=Release",
                   "-DCMAKE_C_FLAGS=-fvisibility=hidden", "-DCMAKE_CXX_FLAGS=-fvisibility=hidden",
                   *[f"-D{k}={v}" for k, v in opts.items()]]
            if run(cmd, d / f"{name}-configure.log") or run([c.ninja, "-C", b, f"-j{c.jobs}", target], d / f"{name}-build.log"):
                return {"ok": False, "error": f"{name}: failed ({d})"}
            libs.append(P(next(b.rglob(f"lib{target}.a"))))
            incs.append(P(trees[name] / "include"))
        return {"ok": True, "libs": libs, "include_dirs": incs}
    return inwsl.keyed(c.root / "netlibs" / key, build)


# --- the port -------------------------------------------------------------------------------------
def port_flags(c: Ctx, S: dict, au: dict, mg: dict, nl: dict, src: Path, secp: Path, wabt_inc: str) -> dict:
    pins = c.pins
    PORT, COMPAT = ROOT / "port", ROOT / "port" / "compat"
    LNX = COMPAT / "linux"
    GAME, OVL, FB = src / "game", src / "ovl", src / "fallback"
    arm = c.abi == "arm64-v8a"
    fpoff = ["-ffp-contract=on" if c.fused else "-ffp-contract=off"]
    base = [f"--target={c.triple}{API}", f"--sysroot={P(c.llvm / 'sysroot')}", "--rsp-quoting=posix", "-fms-extensions", "-fsigned-char", "-Werror=return-type", "-Wno-register",
            "-fno-color-diagnostics", "-fPIC", "-fvisibility=hidden", "-O2", "-g", "-fno-strict-aliasing", "-fwrapv",
            # the PC build keeps frames enough for a call chain; so does this one (the unwinder reads .eh_frame)
            "-funwind-tables"]

    def fp(flags: list[str]) -> list[str]:   # -mfma is x86's switch; arm64 always has the instruction
        return [f for f in flags if not (arm and f == "-mfma")]
    defs = [*au["defines"], *[f"-D{d}" for d in S["DECOMP_DEFINES"]]]
    common = [*base, *defs, "-Wpointer-to-int-cast", "-Wint-to-pointer-cast",
              f"-fmacro-prefix-map={P(OVL)}=game", f"-fmacro-prefix-map={P(src)}/=", f"-fmacro-prefix-map={P(ROOT)}/="]   # __FILE__
    pre = ["-include", P(LNX / "prelude.h")]
    inc = [f"-I{P(COMPAT / 'include')}", *au["includes"], f"-I{P(FB)}", f"-I{P(GAME / 'include')}", f"-I{P(GAME)}",
           f"-I{P(OVL / 'include')}", f"-I{P(OVL)}"]
    resec = ["-include", P(COMPAT / "ffcc_reset_sections.h")]
    tail = ["-include", P(COMPAT / "ffcc_compat.h"), *inc]
    cc = ["-x", "c", "-std=gnu11", "-fgnu89-inline"]
    cpp = ["-x", "c++", "-std=gnu++20", *CXX]
    fl = {"game": [*cpp, *common, *pre, *fp(S["GAME_FP"]), "-ferror-limit=0", *resec, *tail],
          "gameport": [*cpp, *common, *pre, *fp(S["GAME_FP"]), "-ferror-limit=0", *tail],
          "msl": [*cc, *common, *pre, *fp(S["MSL_FP"]), *resec, "-include", P(COMPAT / "ffcc_intrinsics.h"), *inc],
          "sdk": [*cc, *common, *pre, *fpoff, *resec, *tail],
          "sdkfp": [*cc, *common, *pre, *fp(S["GAME_FP"]), *resec, *tail],
          "sdknofma": [*cc, *common, *pre, *(fpoff if c.fused else fp(S["NOFMA_FP"])), *resec, *tail]}
    portf = [*common, *fpoff, "-iquote", P(PORT), "-iquote", P(PORT / "sdk"), "-iquote", P(PORT / "debug"), "-isystem", P(LNX / "win"),
             f"-I{P(COMPAT / 'include')}", *au["includes"], f'-DFFCC_PIN_DISC_SHA1="{pins["disc"]["sha1"]}"',
             f"-DFFCC_PIN_DISC_SIZE={pins['disc']['size']}ULL", f'-DFFCC_PIN_GBA_BIOS_SHA1="{pins["gba_bios"]["sha1"]}"']
    port = [*cpp, *portf]
    i0 = next(a[2:] for a in au["includes"] if a.startswith("-I"))
    gba_h = [f"-idirafter{i0}/dolphin"]
    gx = [*[f"-I{i}" for i in mg["include_dirs"]], *[f"-D{d}" for d in mg["defines"]], *gba_h, "-Wno-deprecated-declarations"]
    rc = [f"-I{P(ROOT / d)}" for d in S["RC_INCLUDES"]]
    plain = ["-x", "c", "-std=gnu11"]
    fl |= {"port": port, "portgba": [*port, *gx, "-DFFCC_GBA_BACKENDS"], "portgbac": [*plain, *portf, *gx],
           "portgbasdk": [*port, *gba_h], "portnet": [*port, *[f"-I{i}" for i in nl["include_dirs"]]],
           "portach": [*port, *rc], "rcheevos": [*plain, *common, *fpoff, *rc, *S["RC_FLAGS"]],
           "secp": [*plain, *common, "-w", f"-I{P(secp / 'include')}", *[f"-D{x}" for x in secp256k1.DEFINES]],
           "portsecp": [*port, f"-I{P(secp / 'include')}", "-DSECP256K1_STATIC"],
           "portnativec": [*plain, *portf, f"-I{P(PORT / 'gba/native')}", f"-I{wabt_inc}",
                           *[f"-D{d}" for d in S["W2C_DEFINES"]], "-w", "-O2"]}
    return fl


def units_of(c: Ctx, S: dict, src: Path, native: dict, secp: Path) -> list[tuple[str, str, Path, str]]:
    """(kind, name, file, flag set), as tools/linux/inwsl.py's port()."""
    us = tomllib.loads((ROOT / "tools/port/units.toml").read_text(encoding="utf-8"))
    excluded = set(c.pins["port"]["excluded"])
    GAME, OVL, PORT = src / "game", src / "ovl", ROOT / "port"

    def at(u: str) -> Path:
        return (OVL / u) if u in excluded else GAME / u
    todo = [("game", u, at(u), "game") for u in us["game"]] + [("msl", u, at(u), "msl") for u in us["msl"]]
    todo += [("sdk", u, at(u), ("sdknofma" if u in S["NOFMA_UNITS"] else "sdkfp") if u.startswith(S["SDK_FP_PREFIX"]) else "sdk")
             for u in us.get("sdk", [])]
    for p in sorted([*PORT.rglob("*.cpp"), *(PORT / "gba").glob("*.c")]):
        rel = p.relative_to(ROOT).as_posix()
        if rel.startswith(("port/tests/", "port/gba/native/tests/", "port/launcher/")) or rel in S["PORT_SKIP"] \
                or rel == "port/skeleton_game.cpp" or rel in inwsl.LINUX_REPLACED:
            continue
        k = ("gameport" if rel in S["GAME_FLAG_PORT"] else ("portgbac" if rel.endswith(".c") else "portgba") if rel in S["GBA_PORT"]
             else "portgbasdk" if rel in S["GBA_SDK"] else "portnet" if rel in S["NET_PORT"] else "portach" if rel in S["ACH_PORT"]
             else "portsecp" if rel in S["SECP_PORT"] else "port")
        todo.append(("port", rel, p, k))
    todo += [("port", rel, ROOT / rel, "rcheevos") for rel in S["RC_UNITS"]]
    todo += [("port", S["SECP_GEN"] + u, secp / u, "secp") for u in secp256k1.UNITS]
    todo += [("port", rel, ROOT / rel, "portnativec") for rel in sorted(S["NATIVE_C"])]
    for pr in native.values():
        todo += [("port", S["NATIVE_GEN"] + Path(pr["gen"][k]).name, Path(pr["gen"][k]), "portnativec") for k in ("c", "glue")]
    return todo


def port(c: Ctx, bj: dict, au: dict, mg: dict, nl: dict) -> dict:
    t0 = time.time()
    S = inwsl.build_sets(ROOT)
    src, bdir = c.out / "src", c.out / "build"
    mst = inwsl.mirror([(ROOT / "game/src", src / "game/src"), (ROOT / "game/include", src / "game/include"),
                        (c.win / "src-overlay", src / "ovl"), (c.win / "fallback", src / "fallback")])
    junction(src / "port", ROOT / "port")   # the excluded files' ../../port/dm/...
    secp = secp256k1.tree()
    nat = bj["gba_native"]
    wabt = repo.artifacts() / "p4/wabt" / nat["wabt"] / f"wabt-{nat['wabt']}" / "include"
    fl = port_flags(c, S, au, mg, nl, src, secp, P(wabt))
    todo = units_of(c, S, src, nat["programs"], secp)
    (bdir / "obj").mkdir(parents=True, exist_ok=True)
    for k, v in fl.items():
        inwsl.write_if_changed(bdir / f"{k}.rsp", ("\n".join(rq(a) for a in v) + "\n").encode())
    weak = " ".join(f"--weaken-symbol={s}" for s in inwsl.C_INLINE_DEFS)
    py = P(sys.executable)
    wrap = P(ROOT / "tools/port/cc.py")
    comp = f"{py} -I {wrap} $log $dep $obj -- $compiler @$rsp $extra -MD -MF $dep -c $in -o $obj"
    tail = ["  deps = gcc", "  depfile = $dep", "  description = CC $in", ""]
    lines = ["ninja_required_version = 1.10", "rule cc", f"  command = {comp}", *tail,
             # the DOL's units: their initializers go to gctor_array (port/runtime/reset.cpp), as inwsl.py's rule ccg
             "rule ccg", f"  command = {py} -I {P(HERE / 'ccg.py')} {P(c.bin / 'llvm-objcopy.exe')} {weak} -- {comp}", *tail,
             "rule ccf", f"  command = {py} -I {P(HERE / 'ccg.py')} - -- {comp}", *tail]

    def esc(p) -> str:
        return P(p).replace(":", "$:").replace(" ", "$ ")
    objs = {}
    for kind, rel, s, k in todo:
        o = bdir / "obj" / rel.replace("/", "__")
        objs[rel] = o
        lines += [f"build {esc(o)}.log: {'ccg' if kind in ('game', 'msl', 'sdk') else 'ccf' if k == 'gameport' else 'cc'} {esc(s)} | {esc(bdir / (k + '.rsp'))}",
                  f"  log = {P(o)}.log", f"  dep = {P(o)}.d", f"  obj = {P(o)}.o", f"  rsp = {P(bdir / (k + '.rsp'))}",
                  f"  compiler = {P(c.pc_llvm / ('clang.exe' if fl[k][1] == 'c' else 'clang++.exe'))}",
                  f"  extra = {' '.join([*inwsl.UNIT_EXTRA.get(rel, []), *UNIT_EXTRA.get(rel, [])])}"]
    inwsl.write_if_changed(bdir / "build.ninja", ("\n".join(lines) + "\n").encode())
    t1 = time.time()
    run([c.ninja, "-C", bdir, f"-j{c.jobs}", "-k", "0"], c.out / "ninja.log")
    res = {"mirror": mst, "compile_seconds": round(time.time() - t1, 1), "stats": {}, "first_error": {}, "layout_failed": 0}
    stats = {k: {"total": 0, "compiled": 0, "failed": []} for k in ("game", "msl", "sdk", "port")}
    err = re.compile(r"^(.*?):(\d+):(\d+): (?:fatal )?error: (.*)$", re.M)
    good = []
    for kind, rel, _s, _k in todo:
        stats[kind]["total"] += 1
        try:
            text = Path(f"{objs[rel]}.log").read_text(encoding="utf-8", errors="replace")
            rc = json.loads(text.partition("\n")[0])["rc"]
        except (OSError, ValueError, KeyError):
            rc, text = None, ""
        if rc == 0 and Path(f"{objs[rel]}.o").exists():
            stats[kind]["compiled"] += 1
            good.append((kind, f"{P(objs[rel])}.o"))
        else:
            stats[kind]["failed"].append(rel)
        for m in err.finditer(text):
            res["layout_failed"] += "GC_LAYOUT" in m.group(4)
            res["first_error"].setdefault(rel, f"{Path(m.group(1)).name}:{m.group(2)}: {m.group(4)}"[:240])
    res["stats"] = stats
    order = {"game": 0, "msl": 1, "sdk": 2, "port": 3}
    res["objects"] = [o for _k, o in sorted(good, key=lambda x: order[x[0]])]
    res["seconds"] = round(time.time() - t0, 1)
    return res


# --- link -----------------------------------------------------------------------------------------
def link(c: Ctx, au: dict, mg: dict, nl: dict, pr: dict, nd: dict) -> dict:
    bindir = c.out / "bin"
    bindir.mkdir(parents=True, exist_ok=True)
    cxx = [P(c.bin / "clang++.exe"), f"--target={c.triple}{API}"]
    extra = []
    inc = [a for a in au["includes"]]
    sources = ([] if nd["ok"] else [NATIVE / "nod_iso.cpp"]) + ([NATIVE / "webgpu_none.cpp"] if au["dawn"] == "stand-in" else [])
    for s in sources:
        if not s.exists():
            continue
        o = c.out / "build" / f"{s.stem}.o"
        r = inwsl.sh([*cxx, *CXX, "-std=gnu++20", "-fPIC", "-O2", "-g", "-fvisibility=hidden", *inc, "-c", P(s), "-o", P(o)], c.out / f"{s.stem}.log")
        if r.returncode:
            return {"ok": False, "error": f"{s.name}: {(r.stdout + r.stderr)[-1500:]}"}
        extra.append(P(o))
    so = bindir / "libffcc.so"
    S = inwsl.build_sets(ROOT)
    args = ["-shared", *pr["objects"], *extra, *au["libs"], *([nd["lib"]] if nd["ok"] else []), mg["lib"], *nl["libs"], "-static-libstdc++", *CXX, "-llog", "-landroid", "-ldl", "-lm",
            "-Wl,-soname,libffcc.so", "-Wl,--no-undefined", "-Wl,-Bsymbolic", "-Wl,--error-limit=0", "-Wl,--build-id=sha1",
            "-Wl,-z,max-page-size=16384",   # Android 15's 16 KB pages
            f"-Wl,-Map={P(bindir / 'libffcc.map')}", "-o", P(so)]
    rsp = c.out / "link.rsp"
    rsp.write_text("\n".join(rq(a) for a in args) + "\n", encoding="utf-8")
    t0 = time.time()
    so.unlink(missing_ok=True)
    r = inwsl.sh([*cxx, "--rsp-quoting=posix", f"@{P(rsp)}"], c.out / "link.log")
    text = r.stdout + r.stderr
    res = {"ok": r.returncode == 0, "seconds": round(time.time() - t0, 1),
           "undefined": sorted(set(re.findall(r"undefined symbol: (.+)", text))),
           "duplicates": sorted(set(re.findall(r"duplicate symbol: (.+)", text))),
           "stand_ins": [Path(x).stem for x in extra]}
    if r.returncode:
        return res
    lr = inwsl.sh([*cxx, "-std=gnu++20", "-fPIE", "-pie", "-O2", "-static-libstdc++", f"-DFFCC_BASE={S['BASE']}ull",
                   P(NATIVE / "loader.cpp"), "-ldl", "-o", P(bindir / "ffcc")], c.out / "loader.log")
    res["loader"] = lr.returncode == 0
    for a in au["libs"]:
        if a.endswith(".so") and P(c.llvm / "sysroot") not in P(Path(a)):   # not the NDK's stubs of the system's own
            shutil.copy2(a, bindir / Path(a).name)
    ro = inwsl.sh([P(c.bin / "llvm-readelf.exe"), "-dlW", P(so)])
    res["needed"] = re.findall(r"\(NEEDED\).*\[(.+)\]", ro.stdout)
    res["textrel"] = "TEXTREL" in ro.stdout
    load = [(int(m.group(1), 16), int(m.group(2), 16)) for m in re.finditer(
        r"^\s+LOAD\s+\S+\s+(0x[0-9a-f]+)\s+\S+\s+\S+\s+(0x[0-9a-f]+)", ro.stdout, re.M)]
    res["image_bytes"] = max(a + n for a, n in load) if load else None
    res["so_bytes"] = so.stat().st_size
    # the statics' table beside the library, named as the Windows build's (as tools/linux/build.py: online play, the rollback tools)
    # without arm64's mapping symbols ($d, $x), which share an address with the variable they would be named instead of
    plain = c.out / "build" / "libffcc-plain.map"
    plain.write_text("".join(ln for ln in (bindir / "libffcc.map").read_text(encoding="utf-8", errors="replace").splitlines(True)
                             if not re.search(r"\s\$[dx](\.\d+)?\s*$", ln)), encoding="utf-8")
    rr = inwsl.sh([sys.executable, "-I", P(ROOT / "tools/p6/mapstate.py"), "--map", P(plain), "--like",
                   json.loads((c.win / "build.json").read_text(encoding="utf-8"))["map"], "--ranges", P(bindir / "ffcc.ranges"), "--top", "0"],
                  c.out / "ranges.log")
    res["ranges"] = rr.returncode == 0
    return res


# --- the app --------------------------------------------------------------------------------------
def app_files(c: Ctx, work: Path) -> dict:
    """What the APK is made of, but for the package's own papers: libs/ (libmain.so, which starts the game) and assets/ (libffcc.so
    without its debug information, the list of shaders; libdisc.so, which reads disc images before that: Image.java)."""
    libs, assets = work / "libs" / c.abi, work / "assets"
    for d in (work / "libs", assets):
        shutil.rmtree(d, ignore_errors=True)
    libs.mkdir(parents=True)
    assets.mkdir(parents=True)
    BASE = inwsl.build_sets(ROOT)["BASE"]
    nd = nod(c)
    if not nd["ok"]:
        return {"ok": False, "error": f"libdisc.so: {nd['error']}"}
    for to, name, what in ((libs, "main", [NATIVE / "app_main.cpp"]),
                           (assets, "disc", [NATIVE / "image.cpp", ROOT / "port/compat/linux/android_disc.cpp", nd["lib"], "-lz"])):   # nod takes Android's own zlib
        r = inwsl.sh([P(c.bin / "clang++.exe"), f"--target={c.triple}{API}", "-std=gnu++20", "-shared", "-fPIC", "-O2", "-static-libstdc++",
                      "-fvisibility=hidden", f"-DFFCC_BASE={BASE}ull", f"-I{P(ROOT / 'port')}", f"-I{nd['include']}", *(x if isinstance(x, str) else P(x) for x in what),
                      "-llog", "-ldl", f"-Wl,-soname,lib{name}.so", "-Wl,--no-undefined", "-Wl,-z,max-page-size=16384", "-s",
                      # libmain.so is never blanked and refilled, so no run of zeros long enough to count as the disc's (tools/p8/pkgscan.py)
                      "-Wl,--apply-dynamic-relocs", "-Wl,--exclude-libs,ALL", "-Wl,--gc-sections", "-ffunction-sections", "-fdata-sections",
                      "-o", P(to / f"lib{name}.so")], work / f"lib{name}.log")
        if r.returncode:
            return {"ok": False, "error": (r.stdout + r.stderr)[-1500:]}
    r = inwsl.sh([P(c.bin / "llvm-strip.exe"), "--strip-unneeded", P(c.out / "bin/libffcc.so"), "-o", P(assets / "libffcc.so")], work / "strip.log")
    if r.returncode:
        return {"ok": False, "error": (r.stdout + r.stderr)[-1500:]}
    seed = pipeline_seed.build(work / "seed")   # the packages' own list of shaders
    shutil.copy2(work / "seed" / pipeline_seed.NAME, assets / pipeline_seed.NAME)
    shutil.copy2(c.out / "bin/ffcc.ranges", assets / "ffcc.ranges")   # the sections online play compares
    return {"ok": True, "libs": work / "libs", "assets": assets, "seed": seed}


def jdk() -> Path:
    d = next((p for p in (Path(os.environ.get("ANDROID_JDK", "")), Path.home() / "scoop/apps/temurin21-jdk/current")
              if (p / "bin/javac.exe").exists()), None)
    if not d:
        raise SystemExit("needs a JDK 17 or later (ANDROID_JDK)")
    return d


def gradle(c: Ctx, sdl_java: str, work: Path, libs: Path, assets: Path, variant: str, version: str, number: int) -> Path:
    """The APK of app/, from ready libs/ and assets/: "debug" (the debug key, <id>.dev) or "release" (unsigned)."""
    exe = shutil.which("gradle")
    if not exe:
        raise SystemExit("needs gradle")
    disc, aurora_java = c.pins["disc"], Path(sdl_java).parents[6] / "tree/platforms/android/java"
    cmd = ["cmd", "/c", exe, *([] if "--online" in sys.argv else ["--offline"]), "--no-daemon", "--no-problems-report", "--console=plain", "--project-cache-dir", str(work / "project-cache"),
           f"-Pwork={P(work)}", f"-PsdlJava={sdl_java}", f"-PauroraJava={P(aurora_java)}", f"-Plibs={P(libs)}", f"-Passets={P(assets)}",
           f"-PversionName={version}", f"-PversionCode={number}",
           f"-PdiscSha1={disc['sha1']}", f"-PdiscSize={disc['size']}", f"assemble{variant.capitalize()}"]
    for old in (work / "gradle").rglob(f"outputs/apk/{variant}/*.apk"):
        old.unlink()   # never an earlier build's; and Gradle writes into it, leaving the replaced files' space in it (79 MB for 42)
    with open(work / "gradle.log", "wb") as log:
        rc = subprocess.run(cmd, cwd=HERE / "app", env={**os.environ, "JAVA_HOME": str(jdk())}, stdout=log, stderr=subprocess.STDOUT,
                            stdin=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS).returncode
    apk = next((work / "gradle").rglob(f"outputs/apk/{variant}/*.apk"), None)
    if rc or not apk:
        raise SystemExit(f"gradle ended with {rc} ({work / 'gradle.log'})")
    return apk


def app(c: Ctx, sdl_java: str) -> dict:
    """The test APK: its libffcc.so is whole (disc bytes and all: never to be given away), so its refill table asks nothing of
    the disc. The package players get: tools/port/package_android.py."""
    t0 = time.time()
    work = c.out / "app"
    f = app_files(c, work)
    if not f["ok"]:
        return f
    table = "ffcc-pc refill 1\n"
    for p in (f["assets"] / "libffcc.so", f["assets"] / "libdisc.so", f["assets"] / pipeline_seed.NAME):
        sha = hashlib.sha256(p.read_bytes()).hexdigest()
        table += f"file {p.stat().st_size} {sha} {sha} 0 {p.name}\n"
    (f["assets"] / "refill.txt").write_text(table, encoding="ascii", newline="\n")
    out = work / "ffcc-dev.apk"
    shutil.copy2(gradle(c, sdl_java, work, f["libs"], f["assets"], "debug", "0-dev", 1), out)
    return {"ok": True, "apk": str(out), "bytes": out.stat().st_size, "shaders": f["seed"].get("rows"), "seconds": round(time.time() - t0)}


def main(argv: list[str]) -> int:
    worker = arg(argv, "--worker", repo.checkout_worker("droid"))
    abi = arg(argv, "--abi", "arm64-v8a")
    stages = arg(argv, "--stages", "aurora,mgba,netlibs,port,link").split(",")
    c = Ctx(abi, worker, int(arg(argv, "--jobs", "8")), "--fused" in argv)
    if "--fetch" in argv:
        fetch(c)
    if stages == ["app"]:
        old = json.loads((c.out / "result.json").read_text(encoding="utf-8"))
        presence.compile_turn(f"android/build.py {worker}")
        a = app(c, old["aurora"]["sdl_java"])
        say(f"app: {a}")
        return 0 if a["ok"] else 1
    if "--no-windows" not in argv:
        r = subprocess.run([sys.executable, "-I", str(ROOT / "tools/port/build.py"), "--worker", worker, "--release"],
                           capture_output=True, text=True, errors="replace")
        say("windows: " + (r.stdout.strip().splitlines() or ["(no output)"])[-1])
    bj = json.loads((c.win / "build.json").read_text(encoding="utf-8"))
    c.out.mkdir(parents=True, exist_ok=True)
    nd = nod(c)
    say(f"nod: {'ok' if nd['ok'] else nd['error']} (cached {nd.get('cached')})")
    if not nd["ok"] and not nd.get("stand_in"):
        return 1
    presence.compile_turn(f"android/build.py {worker}")
    res: dict = {"abi": abi, "ndk": NDK, "api": API, "nod": nd}
    with repo.dir_lock(c.out, f"the Android build of {worker}", say):
        for name, fn in (("aurora", lambda: aurora(c, repo.build_side(c.win, "aurora"))), ("mgba", lambda: mgba(c)),
                         ("netlibs", lambda: netlibs(c))):
            t = time.time()
            r = res[name] = fn()
            say(f"{name}: {'ok' if r.get('ok') else r.get('error')} (cached {r.get('cached')}, {time.time() - t:.0f} s)")
            if not r.get("ok") and not (name == "aurora" and r.get("includes")):
                break
        else:
            if "port" in stages:
                pr = res["port"] = port(c, bj, res["aurora"], res["mgba"], res["netlibs"])
                st = pr["stats"]
                say("port: " + ", ".join(f"{k} {v['compiled']}/{v['total']}" for k, v in st.items())
                    + f"; layout failures {pr['layout_failed']}; {pr['compile_seconds']} s")
                if "link" in stages:
                    lk = res["link"] = link(c, res["aurora"], res["mgba"], res["netlibs"], pr, nd)
                    say(f"link: {'ok' if lk['ok'] else 'failed'}: {len(lk.get('undefined', []))} undefined, "
                        f"{len(lk.get('duplicates', []))} duplicates; {lk.get('error') or ''}{lk.get('image_bytes') or ''}")
                pr["objects"] = len(pr["objects"])
                if "--app" in argv and res.get("link", {}).get("ok"):
                    res["app"] = app(c, res["aurora"]["sdl_java"])
                    say(f"app: {res['app']}")
    text = json.dumps(res, indent=1, default=str)
    (c.out / "result.json").write_text(text, encoding="utf-8")
    if "--json" in argv:
        Path(arg(argv, "--json")).write_text(text, encoding="utf-8")
    return 0 if res.get("link", {}).get("ok") and not any(s["failed"] for s in res["port"]["stats"].values()) else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
