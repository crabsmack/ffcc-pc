"""Fetch and build mGBA (MPL-2.0) at the pin as a static core-only library, cached by content
(tools/aurora/build.py's way).

    python -I tools/p3/mgba.py [--clean] [--jobs N] [--json OUT]

Inputs: config/pins.toml [mgba] (repo, commit, the SHA-256 of GitHub's tarball of that commit)
and [toolchain] (tools/toolchain.py: clang 23.1.5 + lld-link, CMake, Ninja). Steps:

1. fetch: one download of https://codeload.github.com/<repo>/tar.gz/<commit> into
   <artifacts>/p3/mgba/dl/, checked against the pinned SHA-256 (a missing pin prints the measured
   hash and stops: pin it first);
2. extract: into <artifacts>/p3/mgba/src/<commit>/ (tarfile's "data" filter; never edited);
3. key: SHA-256 over commit + tarball SHA-256 + this script's VERSION + OPTIONS + the toolchain
   fingerprint; the build lives in <artifacts>/p3/mgba/keys/<key>/ (`build/` = the CMake tree,
   `result.json`); a key whose result.json is complete is returned as is ("cached"); one build per
   key at a time (an OS lock, as tools/aurora/build.py), shared by every worker and worktree;
4. configure: CMake + Ninja, clang/clang++ for x86_64-pc-windows-msvc, LIBMGBA_ONLY (no Qt, no
   SDL, no frontends), the GBA core only (M_CORE_GB off), every optional dependency off (zlib,
   png, zip, lzma, sqlite, lua, ffmpeg, elf, debuggers, GL); static library, /MD;
5. build: ninja target `mgba` (the library); times recorded;
6. licences: every compiled source is classified from its own header (MPL-2.0's notice, or one of
   the few known non-MPL files: inih BSD-3-Clause, crc32.c Gary S. Brown's free-use notice,
   MurmurHash3 public domain, two generated tables of mGBA's own); a source naming the GNU GPL or
   LGPL, or with no recognised notice, fails the build ("gpl_sources", "unknown_sources"). The
   notices a release must carry are listed with their files and SHA-256s ("notices"): mGBA's
   LICENSE (MPL-2.0) and inih's LICENSE.txt (BSD-3-Clause). tools/port/build.py checks the
   members it links against "objects" (no GPL object in the link map).

`--clean` deletes the key's build dir first (a clean build's time). `--json OUT`: {"ok", "kind":
"cached"|"clean"|"incremental"|"failed", "commit", "sha256", "key", "dir", "seconds",
"seconds_configure", "seconds_build", "lib", "lib_bytes", "include_dirs", "defines",
"system_libs", "options", "tree", "build", "objects": {member: {"source", "licence"}},
"licences": {licence: count}, "notices": [{"name", "licence", "file", "sha256"}],
"gpl_sources", "unknown_sources", "toolchain"}.
mGBA is MPL-2.0: linking it is allowed; its files stay MPL (file-level copyleft), so a change to an
mGBA file is published under MPL with the port ("Licence"). Nothing
of mGBA is copied into this repo.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/ (python -I leaves it off sys.path)
import repo  # noqa: E402
import toolchain  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "aurora"))
from build import Lock  # noqa: E402  (tools/aurora/build.py: the per-key OS lock)

VERSION = 4   # bump when what this script builds or records changes (part of the key); 2: content-keyed,
#               licences; 3: "toolchain" gains "clang" (the P3 checker's M2 (a)); 4: RENAMES
# Core-only: everything optional off. LIBMGBA_ONLY drops the frontends, tests and tools.
OPTIONS = {
    "LIBMGBA_ONLY": "ON", "BUILD_STATIC": "ON", "BUILD_SHARED": "OFF",
    "M_CORE_GBA": "ON", "M_CORE_GB": "OFF",
    "USE_ZLIB": "OFF", "USE_PNG": "OFF", "USE_LIBZIP": "OFF", "USE_MINIZIP": "OFF",
    "USE_LZMA": "OFF", "USE_SQLITE3": "OFF", "USE_ELF": "OFF", "USE_FFMPEG": "OFF",
    "USE_LUA": "OFF", "USE_JSON_C": "OFF", "USE_EDITLINE": "OFF", "USE_EPOXY": "OFF",
    "ENABLE_DEBUGGERS": "OFF", "ENABLE_GDB_STUB": "OFF", "USE_DISCORD_RPC": "OFF",
    "ENABLE_SCRIPTING": "OFF", "BUILD_GL": "OFF", "BUILD_GLES2": "OFF", "BUILD_GLES3": "OFF",
    "SKIP_GIT": "ON",
}
# mGBA's external C names that collide with the Dolphin SDK's the game calls (measured: lld-link's
# duplicate-symbol error linking ffcc.exe, 2026-11-30: mGBA's ARM reset handler GBAReset, gba.c, vs
# the SDK's GBAReset). Renamed by a define on mGBA's own compile lines and given to every consumer
# with its defines, so no mGBA file is edited.
RENAMES = {"GBAReset": "mgba_GBAReset"}
# what a consumer links besides mgba.lib (measured with the K8 probe: sockets and the path API)
# + shell32/ole32 for mCoreConfigDirectory (SHGetKnownFolderPath, CoTaskMemFree; measured linking
# the link tests without Aurora's libraries, which bring them to ffcc.exe)
SYSTEM_LIBS = ["ws2_32.lib", "shlwapi.lib", "shell32.lib", "ole32.lib"]
# compiled sources with no MPL header, each classified by reading it (2026-11-30, the pin):
KNOWN = {
    "src/third-party/inih/ini.c": "BSD-3-Clause",          # "SPDX-License-Identifier: BSD-3-Clause" (Ben Hoyt)
    "src/util/crc32.c": "free-use (Gary S. Brown)",         # "You may use this program ... without restriction"
    "src/util/hash.c": "public-domain (MurmurHash3)",       # "placed in the public domain"
    "src/gba/hle-bios.c": "MPL-2.0 (generated from src/gba/hle-bios.s)",
    "src/util/gbk-table.c": "MPL-2.0 (generated table, mGBA's LICENSE)",
}
NOTICES = [("mGBA", "MPL-2.0", "LICENSE"), ("inih", "BSD-3-Clause", "src/third-party/inih/LICENSE.txt")]
MPL_RE = re.compile(r"Mozilla Public\s*(?:\n\s*[*#/]*\s*)?License,? v\. 2\.0", re.I)
GPL_RE = re.compile(r"GNU (?:Lesser |Library )?General Public License|\bL?GPL-?[23]", re.I)


def pin() -> dict:
    return repo.pins()["mgba"]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch(p: dict) -> Path:
    owner_repo = p["repo"].removeprefix("https://github.com/")
    url = f"https://codeload.github.com/{owner_repo}/tar.gz/{p['commit']}"
    dst = repo.art("p3", "mgba", "dl", f"mgba-{p['commit']}.tar.gz")
    if not dst.exists():
        tmp = dst.with_suffix(f".{os.getpid()}.part")   # a private temp name
        req = urllib.request.Request(url, headers={"User-Agent": "ffcc-pc-build"})
        with urllib.request.urlopen(req, timeout=120) as r, open(tmp, "wb") as f:
            shutil.copyfileobj(r, f)
        tmp.replace(dst)
    got = sha256_file(dst)
    want = p.get("sha256")
    if not want:
        sys.exit(f"mgba: no sha256 pinned; measured {got} ({dst.stat().st_size} bytes): pin it in config/pins.toml [mgba]")
    if got != want:
        sys.exit(f"mgba: {dst} has sha256 {got}, the pin says {want}")
    return dst


def extract(tgz: Path, commit: str) -> Path:
    root = repo.art("p3", "mgba", "src", commit)
    tree = root / f"mgba-{commit}"
    if (tree / "CMakeLists.txt").exists():
        return tree
    with Lock(root.parent / f"{commit}.lock"):
        if not (tree / "CMakeLists.txt").exists():
            with tarfile.open(tgz) as t:
                t.extractall(root, filter="data")
    return tree


def key_inputs(p: dict, tc: dict) -> dict:
    return {"version": VERSION, "repo": p["repo"], "commit": p["commit"], "sha256": p["sha256"],
            "options": OPTIONS, "renames": RENAMES, "toolchain": toolchain.fingerprint(tc)}


def rel_source(tree: Path, build: Path, src: Path) -> str:
    """A source's path in the tree, or `build/<path>` for one CMake generated (version.c)."""
    s = src.resolve()
    for base, prefix in ((tree.resolve(), ""), (build.resolve(), "build/")):
        if s.is_relative_to(base):
            return prefix + s.relative_to(base).as_posix()
    return s.as_posix()


def classify(rel: str, src: Path) -> str:
    head = src.read_text(encoding="utf-8", errors="replace")[:4000]
    if GPL_RE.search(head):
        return "GPL"
    if MPL_RE.search(head):
        return "MPL-2.0"
    return KNOWN.get(rel, "unknown")


def objects(build: Path, tree: Path) -> dict:
    """Each object of the library (its path under CMakeFiles/mgba.dir/) -> source and licence."""
    text = (build / "build.ninja").read_text(encoding="utf-8", errors="replace")
    out = {}
    for m in re.finditer(r"^build (CMakeFiles/mgba\.dir/\S+?\.obj): C_COMPILER\S* (\S+)", text, re.M):
        src = Path(m.group(2).replace("$:", ":").replace("$ ", " "))
        member = m.group(1).removeprefix("CMakeFiles/mgba.dir/")
        rel = rel_source(tree, build, src)
        out[member] = {"source": rel, "licence": classify(rel, src)}
    return out


def configure(tc: dict, tree: Path, build: Path) -> subprocess.CompletedProcess:
    llvm = tc["llvm"]
    px = lambda s: Path(s).as_posix()   # noqa: E731 (CMake reads backslashes as escapes)
    cmd = [tc["cmake"]["exe"], "-S", tree, "-B", build, "-G", "Ninja",
           f"-DCMAKE_MAKE_PROGRAM={px(tc['ninja']['exe'])}",
           "-DCMAKE_BUILD_TYPE=Release",
           f"-DCMAKE_C_COMPILER={px(llvm['clang'])}", f"-DCMAKE_CXX_COMPILER={px(llvm['clangxx'])}",
           f"-DCMAKE_C_COMPILER_TARGET={tc['target']}", f"-DCMAKE_CXX_COMPILER_TARGET={tc['target']}",
           "-DCMAKE_LINKER_TYPE=LLD", f"-DCMAKE_RC_COMPILER={px(llvm['llvm_rc'])}", f"-DCMAKE_MT={px(llvm['llvm_mt'])}",
           f"-DCMAKE_AR={px(llvm['llvm_ar'])}", "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL",
           "-DCMAKE_C_FLAGS=" + " ".join(f"-D{a}={b}" for a, b in RENAMES.items()),
           *[f"-D{k}={v}" for k, v in OPTIONS.items()]]
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, env=toolchain.env(tc))


def build_key(a, p: dict, tc: dict, tree: Path, inputs: dict, key: str) -> dict:   # cachelock: build() holds the key's Lock
    kdir = repo.art("p3", "mgba", "keys", key, "x").parent
    result, build = kdir / "result.json", kdir / "build"
    t0 = time.perf_counter()
    if result.exists() and not a.clean:
        rec = json.loads(result.read_text(encoding="utf-8"))
        if rec.get("ok") and Path(rec["lib"]).exists():
            rec.update(kind="cached", cached=True, seconds=round(time.perf_counter() - t0, 2),
                       system_libs=SYSTEM_LIBS)   # a consumer's link input, not part of the build
            return rec
    import presence   # a compile waits while a timing run on this machine asks for quiet
    presence.compile_turn(f"p3/mgba.py {key[:12]}")
    if a.clean:
        shutil.rmtree(build, ignore_errors=True)
        result.unlink(missing_ok=True)
    kdir.mkdir(parents=True, exist_ok=True)
    (kdir / "key.json").write_text(json.dumps(inputs, indent=1), encoding="utf-8")
    fresh = not (build / "build.ninja").exists()
    t_conf = 0.0
    if fresh:
        shutil.rmtree(build, ignore_errors=True)
        build.mkdir(parents=True)
        r = configure(tc, tree, build)
        (kdir / "configure.log").write_text(r.stdout + r.stderr, encoding="utf-8")
        t_conf = time.perf_counter() - t0
        if r.returncode:
            shutil.rmtree(build, ignore_errors=True)
            return {"ok": False, "kind": "failed", "error": f"configure failed ({kdir / 'configure.log'})"}
    t1 = time.perf_counter()
    r = subprocess.run([tc["ninja"]["exe"], "-C", str(build), "-j", str(a.jobs), "mgba"],
                       capture_output=True, text=True, env=toolchain.env(tc))
    (kdir / "build.log").write_text(r.stdout + r.stderr, encoding="utf-8")
    t_build = time.perf_counter() - t1
    if r.returncode:
        return {"ok": False, "kind": "failed", "error": f"build failed ({kdir / 'build.log'})"}
    libs = sorted(build.glob("mgba*.lib"))
    # the defines a consumer needs: what CMake put on the library's own compile lines
    ninja = (build / "build.ninja").read_text(encoding="utf-8", errors="replace")
    defines = sorted(set(re.findall(r"-D(\w+(?:=\S+)?)", " ".join(
        l for l in ninja.splitlines() if l.strip().startswith("DEFINES"))))) + [f"{a}={b}" for a, b in RENAMES.items()]
    objs = objects(build, tree)
    lic: dict[str, int] = {}
    for o in objs.values():
        lic[o["licence"]] = lic.get(o["licence"], 0) + 1
    gpl = sorted(o["source"] for o in objs.values() if o["licence"] == "GPL")
    unknown = sorted(o["source"] for o in objs.values() if o["licence"] == "unknown")
    still = []
    if libs:   # the renamed names must be gone from the library's definitions
        nm = subprocess.run([str(Path(tc["llvm"]["llvm_nm"])), "-g", "-P", "--defined-only", str(libs[0])],
                            capture_output=True, text=True, errors="replace").stdout
        defined = {ln.split()[0] for ln in nm.splitlines() if ln.split() and not ln.endswith(":")}
        still = sorted(n for n in RENAMES if n in defined)
    notices = [{"name": n, "licence": l, "file": str(tree / f), "sha256": sha256_file(tree / f)} for n, l, f in NOTICES]
    rec = {"ok": bool(libs) and not gpl and not unknown and bool(objs) and not still, "renames": RENAMES,
           "renames_left": still, "kind": "clean" if fresh else "incremental",
           "cached": False, "commit": p["commit"], "sha256": p["sha256"], "key": key, "dir": str(kdir),
           "seconds": round(time.perf_counter() - t0, 1),
           "seconds_configure": round(t_conf, 1), "seconds_build": round(t_build, 1),
           "lib": str(libs[0]) if libs else None, "lib_bytes": libs[0].stat().st_size if libs else 0,
           "include_dirs": [str(tree / "include"), str(build / "include")],
           "defines": defines, "system_libs": SYSTEM_LIBS, "options": OPTIONS, "tree": str(tree), "build": str(build),
           "objects": objs, "licences": lic, "notices": notices, "gpl_sources": gpl, "unknown_sources": unknown,
           "toolchain": {"clang": tc["llvm"]["version"], **toolchain.fingerprint(tc)},
           "when": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
    if rec["ok"]:
        result.write_text(json.dumps(rec, indent=1), encoding="utf-8")
    return rec


def build(a) -> dict:
    p = pin()
    tc = toolchain.ensure()
    if not tc["ok"]:
        return {"ok": False, "kind": "failed", "error": "toolchain: " + "; ".join(tc["problems"])}
    tgz = fetch(p)
    tree = extract(tgz, p["commit"])
    inputs = key_inputs(p, tc)
    key = hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest()[:16]
    with Lock(repo.art("p3", "mgba", "keys", f"{key}.lock")):
        return build_key(a, p, tc, tree, inputs, key)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--jobs", type=int, default=12)
    ap.add_argument("--json")
    a = ap.parse_args()
    a.jobs = max(1, min(a.jobs, 12))
    rec = build(a)
    out = json.dumps(rec, indent=1)
    if a.json:
        Path(a.json).parent.mkdir(parents=True, exist_ok=True)
        Path(a.json).write_text(out, encoding="utf-8")
    print(json.dumps({k: rec.get(k) for k in ("ok", "kind", "key", "seconds", "lib", "licences", "gpl_sources",
                                              "unknown_sources", "error") if k in rec}))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
