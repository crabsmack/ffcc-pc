#!/usr/bin/env python3
"""The Linux build's WSL half: run by tools/linux/build.py inside the ffcc-noble distro.

    python3 tools/linux/inwsl.py JOB.json      (JOB from build.py: paths as WSL sees them)

Stages (each skipped when its stamp matches its inputs):
  aurora  the Windows build's patched Aurora tree (its key dir's tree/, LF) configured with
          tools/aurora/cmake for x86_64-linux-gnu: the pinned LLVM's clang + lld, Dawn and nod's Linux
          prebuilts and SDL3 3.4.20's source from [linux.packages] (local files, SHA-256 checked by
          build.py); every other archive Aurora's configure fetches checked against [aurora.packages]
          as on Windows. In /var/ffcc/aurora/<key>/ (the distro's ext4; its disk is in <artifacts>).
  mgba    mGBA at the [mgba] pin, core-only static, tools/p3/mgba.py's options and renames.
  port    the port's units (tools/port/units.toml + port/ + the native GBA programs) with
          tools/port/build.py's release flags for x86_64-linux-gnu, one ninja file, then one lld link
          (non-PIE at lld's default base, a GNU map). The game's sources (game/src, game/include, the
          overlay of the excluded files, the fallback SDK headers) compile from a mirror with LP64's
          `long` rewritten to `int` (long32(): the GameCube's and Windows' 32-bit long; the layout
          gate checks the result), written only where the text changed so ninja rebuilds what did.
          The overlay, fallback headers and the native GBA programs' wasm2c C come from the Windows
          release build of the same worker (build.py runs it first: they are plain text).
Output: /var/ffcc/port/<worker>/ (build), and <artifacts>/linux/port/<worker>/{bin/ffcc, bin/ffcc.map,
result.json}.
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
from pathlib import Path

VERSION = 1
WORK = Path("/var/ffcc")
# port files with no POSIX meaning, replaced on Linux by port/compat/linux/'s (which the Windows build
# skips): debug.cpp (SEH, dbghelp) by port/compat/linux/debug.cpp, which also stands for sampler.cpp
LINUX_REPLACED = {"port/debug/debug.cpp": "port/compat/linux/debug.cpp", "port/debug/sampler.cpp": "port/compat/linux/debug.cpp",
                  # the loopback guard re-points PE import slots; Linux's defines the socket calls
                  "port/p6/loopguard.cpp": "port/compat/linux/loopguard.cpp"}
# the game units with a goto past an initialization (15 sites in 8 units): C++ forbids it;
# clang accepts it in Microsoft mode, which the Windows target has and this one gets per unit
MS_GOTO = ["src/fontman.cpp", "src/gobject.cpp", "src/gobjwork.cpp", "src/map.cpp", "src/mapanim.cpp",
           "src/p_minigame.cpp", "src/pppVertexAp.cpp", "src/pppVertexApMtx.cpp"]
# (Microsoft mode drops __GNUC__, which Aurora's dolphin/types.h needs: -fgnuc-version puts it back)
UNIT_EXTRA = {u: ["-fms-compatibility", "-fgnuc-version=4.2.1"] for u in MS_GOTO}
# the first Linux link's duplicate symbols from MSL's C inline functions (2026-12-02)
C_INLINE_DEFS = ["fabs", "__fpclassifyf", "__fpclassifyd"]
# mGBA names that collide with another static library on Linux only (nod is a DLL on Windows):
# util/crc32.c's crc32 vs libnod.a's (the first Linux link, 2026-12-02)
MGBA_LINUX_RENAMES = {"crc32": "mgba_crc32"}
LONG_TOK = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|\blong(?:\s+(?:long|double)\b)?(?:\s+int\b)?', re.S)
SRC_EXT = (".c", ".cpp", ".h", ".inc", ".hpp", ".cp")


def say(msg: str) -> None:
    print(msg, flush=True)


def sh(cmd: list, log: Path | None = None, **kw) -> subprocess.CompletedProcess:
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, errors="replace", **kw)
    if log:
        log.parent.mkdir(parents=True, exist_ok=True)
        log.write_text(" ".join(shlex.quote(str(c)) for c in cmd) + "\n" + r.stdout + r.stderr)
    return r


def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 22), b""):
            h.update(b)
    return h.hexdigest()


def write_if_changed(p: Path, b: bytes) -> bool:
    if p.exists() and p.read_bytes() == b:
        return False
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(b)
    return True


def long32(text: str) -> tuple[str, int]:
    """`long` -> `int` in code (LP64's long is 64-bit, the GameCube's 32): every `long` token and
    `long int`, never `long long` / `long double`, string or char literals or comments."""
    out, n, i = [], 0, 0
    for m in LONG_TOK.finditer(text):
        s = m.group(0)
        out.append(text[i:m.start()])
        i = m.end()
        if s.startswith("long") and not re.match(r"long\s+(?:long|double)\b", s):
            out.append("int")
            n += 1
        else:
            out.append(s)
    out.append(text[i:])
    return "".join(out), n


def mirror(pairs: list[tuple[Path, Path]]) -> dict:
    """Each (source root, mirror root): every file copied, source text with long32() applied; only
    changed files are written (ninja's mtimes), files gone from the source removed."""
    st = {"files": 0, "rewritten_files": 0, "sites": 0, "written": 0}
    for src, dst in pairs:
        seen = set()
        for p in src.rglob("*"):
            if not p.is_file():
                continue
            rel = p.relative_to(src)
            seen.add(rel)
            b = p.read_bytes()
            if p.suffix in SRC_EXT:
                t, n = long32(b.decode("latin-1"))
                st["files"] += 1
                if n:
                    st["rewritten_files"] += 1
                    st["sites"] += n
                    b = t.encode("latin-1")
            st["written"] += write_if_changed(dst / rel, b)
        for q in list(dst.rglob("*")) if dst.exists() else []:
            if q.is_file() and q.relative_to(dst) not in seen:
                q.unlink()
    return st


INCLUDE_RE = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*([<"])([^>"\n]+)[>"]', re.M)


def ci_resolve(base: Path, rel: str, cache: dict) -> Path | None:
    """`rel` under `base` the way Windows finds it: each component matched without case."""
    cur = base
    for part in rel.replace("\\", "/").split("/"):
        if part in ("", "."):
            continue
        if part == "..":
            cur = cur.parent
            continue
        if cur not in cache:
            try:
                cache[cur] = {n.lower(): n for n in os.listdir(cur)}
            except OSError:
                cache[cur] = {}
        n = cache[cur].get(part.lower())
        if n is None:
            return None
        cur = cur / n
    return cur if cur.is_file() else None


def case_aliases(sources: list[Path], roots: list[Path], alias_dir: Path) -> dict:
    """The game's includes are spelled for a case-insensitive file system (`Dolphin/types.h`,
    `ffcc/File.h`). Every #include in `sources` (and what they include, transitively) that finds no
    file case-sensitively but one without case gets a symlink of exactly its spelling: next to the
    including file for a quoted include found there (the mirror is ours to write), else in
    `alias_dir` (on the path last, -idirafter) to the first root that has it, Windows' order."""
    cache: dict = {}
    made, seen, todo = 0, set(), list(sources)
    want: dict[Path, Path] = {}
    while todo:
        f = todo.pop()
        if f in seen:
            continue
        seen.add(f)
        try:
            text = f.read_bytes()
        except OSError:
            continue
        for m in INCLUDE_RE.finditer(text):
            quoted, rel = m.group(1) == b'"', m.group(2).decode("latin-1").strip()
            cands = ([f.parent] if quoted else []) + roots
            hit = next((c / rel for c in cands if (c / rel).is_file()), None)
            if hit:
                if str(hit).startswith(str(WORK)):
                    todo.append(hit)
                continue
            for i, c in enumerate(cands):
                got = ci_resolve(c, rel, cache)
                if got:
                    link = (f.parent / rel) if (quoted and i == 0 and str(f).startswith(str(WORK))) else alias_dir / rel
                    want[link] = got
                    if str(got).startswith(str(WORK)):
                        todo.append(got)
                    break
    for link, target in want.items():
        if link.is_symlink() and os.readlink(link) == str(target):
            continue
        link.parent.mkdir(parents=True, exist_ok=True)
        if link.is_symlink() or link.exists():
            link.unlink()
        link.symlink_to(target)
        made += 1
    return {"aliases": len(want), "made": made, "files_scanned": len(seen)}


class key_lock:
    """An exclusive OS lock on `<d>.lock` beside directory d (flock; msvcrt where the tests run it on Windows), held for
    a `with` block, released when the holder exits, crashes or is killed. Beside d, never in it: the holder deletes d.

    Why: two checks ran at once; both found no Aurora build of
    key 62d3b360144518df and built it in /var/ffcc/aurora/<key>/, each deleting that dir first. The second's delete
    came 1 s before the first's ninja finished: "aurora: build rc 1". mgba() and netlibs() had the same shape."""

    def __init__(self, d: Path):
        self.d = Path(d)
        self.path = self.d.with_name(self.d.name + ".lock")
        self.f = None

    def __enter__(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.f = open(self.path, "a+b")
        said = False
        while True:
            try:
                if sys.platform == "win32":
                    import msvcrt
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(self.f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                return self
            except OSError:
                if not said:
                    say(f"[linux] waiting for {self.d} (another build of it holds {self.path.name})")
                    said = True
                time.sleep(0.5)

    def __exit__(self, *exc):
        self.f.close()   # releases the lock
        return False


def keyed(d: Path, build) -> dict:
    """Key dir d's build: its done.json when built; else, under d's lock, done.json checked again (another process may
    have built it while this one waited), d emptied, build(d) run, and done.json written last, only when ok. A key dir
    without done.json is never read, so only a lock holder ever deletes or fills one."""
    done = d / "done.json"

    def cached() -> dict:
        r = json.loads(done.read_text())
        r["cached"] = True
        return r

    if done.exists():
        return cached()
    with key_lock(d):
        if done.exists():
            return cached()
        shutil.rmtree(d, ignore_errors=True)
        d.mkdir(parents=True)
        res = build(d)
        if res.get("ok"):
            done.write_text(json.dumps(res, indent=1))
        res["cached"] = False
        return res


class Job:
    def __init__(self, path: str):
        self.j = json.loads(Path(path).read_text())
        self.repo = Path(self.j["repo"])
        self.art = Path(self.j["art"])
        self.win = Path(self.j["win_build"])
        self.llvm = Path(self.j["llvm"])
        self.jobs = int(self.j.get("jobs", 4))
        self.worker = self.j["worker"]
        self.pins = tomllib.loads((self.repo / "config" / "pins.toml").read_text())
        self.out = self.art / "linux" / "port" / self.worker
        self.cc, self.cxx = self.llvm / "bin" / "clang", self.llvm / "bin" / "clang++"

    def env(self) -> dict:
        e = dict(os.environ)
        e["PATH"] = f"{self.llvm / 'bin'}:{e.get('PATH', '/usr/bin:/bin')}"
        return e


# --- aurora ---------------------------------------------------------------------------------------
def aurora(job: Job) -> dict:
    win_key = job.j["aurora_key"]
    lp = job.pins["linux"]
    key = hashlib.sha256(json.dumps([VERSION, win_key, lp["packages"], lp["llvm_sha256"], lp["apt_snapshot"]],
                                    sort_keys=True).encode()).hexdigest()[:16]
    return keyed(WORK / "aurora" / key, lambda d: aurora_build(job, d, key, win_key))


def aurora_build(job: Job, d: Path, key: str, win_key: str) -> dict:   # cachelock: keyed() holds the key's lock
    lp = job.pins["linux"]
    t0 = time.time()
    shutil.copytree(job.art / "aurora" / "keys" / win_key / "tree", d / "tree", symlinks=True)
    sdl = d / "sdl3"
    with tarfile.open(job.j["pkgs"]["sdl3_source"]) as tf:
        tf.extractall(d / "sdl3-x", filter="data")
    (d / "sdl3-x" / next(iter(os.listdir(d / "sdl3-x")))).rename(sdl)
    b = d / "build"
    cmd = ["cmake", "-G", "Ninja", "-S", job.repo / "tools" / "aurora" / "cmake", "-B", b,
           f"-DAURORA_SOURCE_DIR={d / 'tree'}", f"-DCMAKE_BUILD_TYPE={job.pins['aurora']['build_type']}",
           f"-DCMAKE_C_COMPILER={job.cc}", f"-DCMAKE_CXX_COMPILER={job.cxx}",
           f"-DCMAKE_AR={job.llvm / 'bin' / 'llvm-ar'}",
           "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld", "-DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=lld",
           *job.pins["aurora"]["cmake_options"], "-DAURORA_SDL3_PROVIDER=vendor", f"-DFETCHCONTENT_SOURCE_DIR_SDL={sdl}",
           f"-DAURORA_DAWN_PACKAGE_URL=file://{job.j['pkgs']['dawn_prebuilt']}",
           f"-DAURORA_NOD_PACKAGE_URL=file://{job.j['pkgs']['nod_prebuilt']}"]
    r = sh(cmd, d / "configure.log", env=job.env())
    t1 = time.time()
    if r.returncode:
        return {"ok": False, "error": f"configure rc {r.returncode} ({d / 'configure.log'})"}
    # every archive the configure fetched: [aurora.packages] by file name, the Linux prebuilts by theirs
    want = {v["file"]: v["sha256"] for v in job.pins["aurora"]["packages"].values()}
    want.update({v["file"]: v["sha256"] for v in lp["packages"].values()})
    bad, seen = [], {}
    for f in sorted(b.glob("_deps/*-subbuild/*-populate-prefix/src/*")):
        if f.is_file():
            got = sha256(f)
            seen[f.name] = got
            if want.get(f.name) != got:
                bad.append(f"{f.name}: sha256 {got}, pin {want.get(f.name)}")
    if bad:
        return {"ok": False, "error": f"unpinned or changed archives: {bad}"}
    r = sh(["ninja", "-C", b, f"-j{job.jobs}", "aurora_linkinfo"], d / "build.log", env=job.env())
    if r.returncode:
        return {"ok": False, "error": f"build rc {r.returncode} ({d / 'build.log'})"}
    nj = (b / "build.ninja").read_text()
    m = re.search(r"build CMakeFiles/aurora_linkinfo\.dir/linkinfo\.cpp\.o:.*?\n((?:  .*\n)+)", nj)
    attrs = dict(re.findall(r"^  (\w+) = (.*)$", m.group(1), re.M))
    lm = re.search(r"build aurora_linkinfo:.*?\n((?:  .*\n)+)", nj)
    lattrs = dict(re.findall(r"^  (\w+) = (.*)$", lm.group(1), re.M))
    libs = [a if a.startswith("-") else str(b / a) for a in shlex.split(lattrs["LINK_LIBRARIES"])]
    res = {"ok": True, "key": key, "win_key": win_key, "dir": str(d), "archives": seen,
           "defines": shlex.split(attrs.get("DEFINES", "")), "includes": shlex.split(attrs.get("INCLUDES", "")),
           "flags": shlex.split(attrs.get("FLAGS", "")), "libs": libs, "link_flags": shlex.split(lattrs.get("LINK_FLAGS", "")),
           "seconds_configure": round(t1 - t0), "seconds_build": round(time.time() - t1), "probe": str(b / "aurora_linkinfo")}
    return res


# --- mgba -----------------------------------------------------------------------------------------
def mgba_options(repo: Path) -> tuple[dict, dict]:
    """OPTIONS and RENAMES from tools/p3/mgba.py, read as text (it imports Windows-side modules)."""
    src = (repo / "tools" / "p3" / "mgba.py").read_text()
    ns: dict = {}
    for name in ("OPTIONS", "RENAMES"):
        m = re.search(rf"^{name} = (\{{.*?\n\}}|\{{[^\n]*\}})", src, re.S | re.M)
        exec(f"{name} = {m.group(1)}", {}, ns)   # noqa: S102 (a literal dict from this repo)
    return ns["OPTIONS"], ns["RENAMES"]


def mgba(job: Job) -> dict:
    p = job.pins["mgba"]
    opts, ren = mgba_options(job.repo)
    ren = {**ren, **MGBA_LINUX_RENAMES}
    key = hashlib.sha256(json.dumps([VERSION, p["commit"], p["sha256"], opts, ren, job.pins["linux"]["llvm_sha256"]],
                                    sort_keys=True).encode()).hexdigest()[:16]
    tarball = Path(job.j["mgba_tarball"])
    if not (WORK / "mgba" / key / "done.json").exists() and sha256(tarball) != p["sha256"]:
        return {"ok": False, "error": f"{tarball}: SHA-256 is not the [mgba] pin"}
    return keyed(WORK / "mgba" / key, lambda d: mgba_build(job, d, key, tarball, opts, ren))


def mgba_build(job: Job, d: Path, key: str, tarball: Path, opts: dict, ren: dict) -> dict:   # cachelock: keyed() holds the key's lock
    p = job.pins["mgba"]
    with tarfile.open(tarball) as tf:
        tf.extractall(d / "x", filter="data")
    tree = d / "tree"
    (d / "x" / next(iter(os.listdir(d / "x")))).rename(tree)
    b = d / "build"
    t0 = time.time()
    cmd = ["cmake", "-G", "Ninja", "-S", tree, "-B", b, "-DCMAKE_BUILD_TYPE=Release",
           f"-DCMAKE_C_COMPILER={job.cc}", f"-DCMAKE_CXX_COMPILER={job.cxx}", f"-DCMAKE_AR={job.llvm / 'bin' / 'llvm-ar'}",
           "-DCMAKE_C_FLAGS=" + " ".join([*(f"-D{a}={v}" for a, v in ren.items()), "-fvisibility=hidden"]),
           *[f"-D{k}={v}" for k, v in opts.items()]]
    r = sh(cmd, d / "configure.log", env=job.env())
    if r.returncode:
        return {"ok": False, "error": f"configure rc {r.returncode} ({d / 'configure.log'})"}
    r = sh(["ninja", "-C", b, f"-j{job.jobs}", "mgba"], d / "build.log", env=job.env())
    if r.returncode:
        return {"ok": False, "error": f"build rc {r.returncode} ({d / 'build.log'})"}
    libs = sorted(b.glob("libmgba*.a"))
    nj = (b / "build.ninja").read_text(errors="replace")
    defines = sorted(set(re.findall(r"-D(\w+(?:=\S+)?)", " ".join(
        ln for ln in nj.splitlines() if ln.strip().startswith("DEFINES"))))) + [f"{a}={v}" for a, v in ren.items()]
    res = {"ok": bool(libs), "key": key, "commit": p["commit"], "lib": str(libs[0]) if libs else None,
           "include_dirs": [str(tree / "include"), str(b / "include")], "defines": defines, "tree": str(tree),
           "seconds": round(time.time() - t0)}
    return res


# --- netlibs --------------------------------------------------------------------------------------
def netlibs(job: Job) -> dict:
    """the recomp-net and rbengine (tools/p6/netlibs.py's LINKED: targets and options), static, from
    the trees the Windows build extracted (<artifacts>/p6/netlibs/src/<name>-<commit>/, pin-checked)."""
    src = (job.repo / "tools" / "p6" / "netlibs.py").read_text()
    m = re.search(r"^LINKED = (\{.*?\n\})", src, re.S | re.M)
    ns: dict = {}
    exec(f"LINKED = {m.group(1)}", {}, ns)   # noqa: S102 (a literal dict from this repo)
    linked = ns["LINKED"]
    pins = {n: job.pins[n] for n in linked}
    # 2026-12-03: the patched tree, as the Windows build's (tools/p6/netlibs.py patched(): the copy
    # <name>-<commit>-<sha256 of [[patch, sha256], ..]>[:12]); before this the Linux libraries were built
    # from the pristine extract, without tools/p6/patches/ (0001-0009's rollback fixes, 0010-0011)
    patches = {}
    for name in linked:
        files = sorted((job.repo / "tools" / "p6" / "patches" / name).glob("*.patch"))
        patches[name] = [[f.name, hashlib.sha256(f.read_bytes()).hexdigest()] for f in files]
    key = hashlib.sha256(json.dumps([VERSION, pins, linked, job.pins["linux"]["llvm_sha256"], patches], sort_keys=True,
                                    default=str).encode()).hexdigest()[:16]
    return keyed(WORK / "netlibs" / key, lambda d: netlibs_build(job, d, key, linked, pins, patches))


def netlibs_build(job: Job, d: Path, key: str, linked: dict, pins: dict, patches: dict) -> dict:   # cachelock: keyed() holds the key's lock
    t0 = time.time()
    libs, incs = [], []
    for name, (target, _libfile, opts) in linked.items():
        pk = hashlib.sha256(json.dumps(patches[name]).encode()).hexdigest()[:12] if patches[name] else ""
        root = job.art / "p6" / "netlibs" / "src" / (f"{name}-{pins[name]['commit']}" + (f"-{pk}" if pk else ""))
        subs = [x for x in root.iterdir() if x.is_dir()] if root.exists() else []
        if len(subs) != 1 or (pk and not (root / ".patched").exists()):
            return {"ok": False, "error": f"{root}: not extracted / patched (the Windows build makes it)"}
        tree, b = subs[0], d / name
        r = sh(["cmake", "-G", "Ninja", "-S", tree, "-B", b, "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_C_COMPILER={job.cc}",
                f"-DCMAKE_CXX_COMPILER={job.cxx}", f"-DCMAKE_AR={job.llvm / 'bin' / 'llvm-ar'}",
                "-DCMAKE_C_FLAGS=-fvisibility=hidden", "-DCMAKE_CXX_FLAGS=-fvisibility=hidden",
                *[f"-D{k}={v}" for k, v in opts.items()]], d / f"{name}-configure.log", env=job.env())
        if r.returncode:
            return {"ok": False, "error": f"{name} configure rc {r.returncode} ({d / (name + '-configure.log')})"}
        r = sh(["ninja", "-C", b, f"-j{job.jobs}", target], d / f"{name}-build.log", env=job.env())
        if r.returncode:
            return {"ok": False, "error": f"{name} build rc {r.returncode} ({d / (name + '-build.log')})"}
        found = sorted(b.rglob(f"lib{target}.a"))
        if not found:
            return {"ok": False, "error": f"{name}: no lib{target}.a"}
        libs.append(str(found[0]))
        incs.append(str(tree / "include"))
    return {"ok": True, "key": key, "libs": libs, "include_dirs": incs, "seconds": round(time.time() - t0)}


# --- port -----------------------------------------------------------------------------------------
# tools/port/build.py's sets, read from its source so the two builds never disagree on a unit's kind
def build_sets(repo: Path) -> dict:
    src = (repo / "tools" / "port" / "build.py").read_text()
    out = {}
    for name in ("GAME_FLAG_PORT", "GBA_PORT", "GBA_SDK", "NET_PORT", "NATIVE_C", "PORT_SKIP", "W2C_DEFINES",
                 "DECOMP_DEFINES", "GAME_FP", "SDK_FP_PREFIX", "NOFMA_UNITS", "NOFMA_FP", "MSL_FP", "BASE", "NATIVE_GEN",
                 "RC_UNITS", "RC_INCLUDES", "RC_FLAGS", "ACH_PORT", "SECP_PORT", "SECP_GEN"):
        m = re.search(rf"^{name} = (.*?)\n(?=\S)", src, re.S | re.M)
        out[name] = eval(m.group(1).split("  #")[0] if "\n" not in m.group(1) else m.group(1), {})   # noqa: S307
    return out


def port(job: Job, au: dict, mg: dict) -> dict:
    t0 = time.time()
    S = build_sets(job.repo)
    pins = job.pins
    units = tomllib.loads((job.repo / "tools" / "port" / "units.toml").read_text())
    excluded = set(pins["port"]["excluded"])
    B = WORK / "port" / job.worker
    src = B / "src"
    mst = mirror([(job.repo / "game" / "src", src / "game" / "src"), (job.repo / "game" / "include", src / "game" / "include"),
                  (job.win / "src-overlay", src / "ovl"), (job.win / "fallback", src / "fallback")])
    link = src / "port"   # the excluded files' `../../port/dm/...` (as on Windows, a junction there)
    # 2026-12-03: re-pointed when it names another checkout (a shared worker such as the checker's
    # `phase8` kept the first worktree's link, and once that worktree was removed every excluded file
    # failed: "'../../port/dm/gc_ptr.h' file not found", 122 game units)
    if link.is_symlink() and os.readlink(link) != str(job.repo / "port"):
        link.unlink()
    if not link.is_symlink():
        link.symlink_to(job.repo / "port")
    GAME, OVL, FB = src / "game", src / "ovl", src / "fallback"
    PORT, COMPAT = job.repo / "port", job.repo / "port" / "compat"
    LNX = job.repo / "port" / "compat" / "linux"

    rel_opt = ["-O2", "-g", "-fno-strict-aliasing", "-fwrapv"]
    base = ["-fms-extensions", "-fsigned-char", "-Werror=return-type", "-Wno-register", "-fno-color-diagnostics",
            "-fPIE", "-fvisibility=hidden", *rel_opt]   # RIP-relative: the image links at S["BASE"] (> 2 GB)
    defs = list(au["defines"]) + [f"-D{d}" for d in S["DECOMP_DEFINES"]]
    warn = ["-Wpointer-to-int-cast", "-Wint-to-pointer-cast"]
    common = [*base, *defs, *warn]
    # the Linux prelude first (port/compat/linux/prelude.h: the system headers MSL's shadow)
    pre = ["-include", str(LNX / "prelude.h")]
    inc = [f"-I{COMPAT / 'include'}", *au["includes"], f"-I{FB}", f"-I{GAME / 'include'}", f"-I{GAME}",
           f"-I{OVL / 'include'}", f"-I{OVL}", f"-idirafter{src / 'case'}"]
    inc_roots = [Path(a[2:]) if a.startswith("-I") else Path(a) for a in inc[:-1] if a != "-isystem"]
    resec = ["-include", str(COMPAT / "ffcc_reset_sections.h")]
    tail = ["-include", str(COMPAT / "ffcc_compat.h"), *inc]
    fp = list(S["GAME_FP"])
    cflags = ["-x", "c", "-std=gnu11", "-fgnu89-inline"]
    fl = {
        "game": ["-x", "c++", "-std=gnu++20", *common, *pre, *fp, "-ferror-limit=0", *resec, *tail],
        "gameport": ["-x", "c++", "-std=gnu++20", *common, *pre, *fp, "-ferror-limit=0", *tail],
        "msl": [*cflags, *common, *pre, *S["MSL_FP"], *resec, "-include", str(COMPAT / "ffcc_intrinsics.h"), *inc],
        "sdk": [*cflags, *common, *pre, *resec, "-include", str(COMPAT / "ffcc_compat.h"), *inc],
        "sdkfp": [*cflags, *common, *pre, *fp, *resec, "-include", str(COMPAT / "ffcc_compat.h"), *inc],
        # build.py's NOFMA_UNITS (src/mtx): MWCC drops -fp_contract there, no contraction
        "sdknofma": [*cflags, *common, *pre, *S["NOFMA_FP"], *resec, "-include", str(COMPAT / "ffcc_compat.h"), *inc],
    }
    # port files: port/'s dirs by -iquote (port/debug/debug.h would shadow libstdc++'s <debug/debug.h>),
    # and the Win32 subset (port/compat/linux/win: <windows.h> over POSIX)
    portf = [*common, "-iquote", str(PORT), "-iquote", str(PORT / "sdk"), "-iquote", str(PORT / "debug"),
             "-isystem", str(LNX / "win"), f"-I{COMPAT / 'include'}", *au["includes"],
             f'-DFFCC_PIN_DISC_SHA1="{pins["disc"]["sha1"]}"', f"-DFFCC_PIN_DISC_SIZE={pins['disc']['size']}ULL",
             f'-DFFCC_PIN_GBA_BIOS_SHA1="{pins["gba_bios"]["sha1"]}"']
    port_cxx = ["-x", "c++", "-std=gnu++20", *portf]
    aur_inc0 = au["includes"][0][2:] if au["includes"][0].startswith("-I") else au["includes"][0]
    gba_h = [f"-idirafter{aur_inc0}/dolphin"]
    gba_extra = [*[f"-I{i}" for i in mg["include_dirs"]], *[f"-D{d}" for d in mg["defines"]], *gba_h,
                 "-Wno-deprecated-declarations"]
    fl["port"] = port_cxx
    fl["portgba"] = [*port_cxx, *gba_extra, "-DFFCC_GBA_BACKENDS"]
    fl["portgbac"] = ["-x", "c", "-std=gnu11", *portf, *gba_extra]
    fl["portgbasdk"] = [*port_cxx, *gba_h]
    fl["portnet"] = [*port_cxx, *[f"-I{i}" for i in job.j.get("net_includes", [])]]
    # RetroAchievements: rcheevos as C with its own flags, the client files with its headers
    # (build.py's RC_UNITS / ACH_PORT); its HTTPS is libcurl by dlopen here (port/achievements/http.cpp, -ldl)
    rc_inc = [f"-I{job.repo / d}" for d in S["RC_INCLUDES"]]
    fl["portach"] = [*port_cxx, *rc_inc]
    fl["rcheevos"] = ["-x", "c", "-std=gnu11", *common, *rc_inc, *S["RC_FLAGS"]]
    # the open game list's libsecp256k1 (build.py's SECP_PORT; the tree, units and defines from the Windows side's job)
    secp = job.j["secp256k1"]
    fl["secp"] = ["-x", "c", "-std=gnu11", *common, "-w", f"-I{secp['tree']}/include", *[f"-D{x}" for x in secp["defines"]]]
    fl["portsecp"] = [*port_cxx, f"-I{secp['tree']}/include", "-DSECP256K1_STATIC"]
    fl["portnativec"] = ["-x", "c", "-std=gnu11", *portf, f"-I{PORT / 'gba' / 'native'}", f"-I{job.j['wabt_include']}",
                         *[f"-D{d}" for d in S["W2C_DEFINES"]], "-w", "-O2"]

    todo = []   # (kind, rel, src, flag set)
    for u in units["game"]:
        todo.append(("game", u, (OVL / u) if u in excluded else GAME / u, "game"))
    for u in units["msl"]:
        todo.append(("msl", u, (OVL / u) if u in excluded else GAME / u, "msl"))
    for u in units.get("sdk", []):
        todo.append(("sdk", u, (OVL / u) if u in excluded else GAME / u,
                     ("sdknofma" if u in S["NOFMA_UNITS"] else "sdkfp") if u.startswith(S["SDK_FP_PREFIX"]) else "sdk"))
    for p in sorted([*PORT.rglob("*.cpp"), *(PORT / "gba").glob("*.c")]):
        rel = p.relative_to(job.repo).as_posix()
        # port/launcher/: the release packages' front doors, their own programs built by
        # tools/port/package.py, never part of ffcc (as tools/port/build.py's port_sources)
        if rel.startswith(("port/tests/", "port/gba/native/tests/", "port/launcher/")) or rel in S["PORT_SKIP"] \
                or rel == "port/skeleton_game.cpp":
            continue
        if rel in LINUX_REPLACED:
            continue
        k = ("gameport" if rel in S["GAME_FLAG_PORT"] else
             ("portgbac" if rel.endswith(".c") else "portgba") if rel in S["GBA_PORT"] else
             "portgbasdk" if rel in S["GBA_SDK"] else "portnet" if rel in S["NET_PORT"] else
             "portach" if rel in S["ACH_PORT"] else "portsecp" if rel in S["SECP_PORT"] else "port")
        todo.append(("port", rel, p, k))
    for rel in S["RC_UNITS"]:
        todo.append(("port", rel, job.repo / rel, "rcheevos"))
    for u in secp["units"]:
        todo.append(("port", S["SECP_GEN"] + u, Path(secp["tree"]) / u, "secp"))
    for rel in sorted(S["NATIVE_C"]):
        todo.append(("port", rel, job.repo / rel, "portnativec"))
    for prog, pr in job.j["native_programs"].items():
        for k2 in ("c", "glue"):
            todo.append(("port", f"{S['NATIVE_GEN']}{Path(pr[k2]).name}", Path(pr[k2]), "portnativec"))

    cases = case_aliases([s for kind, rel, s, k in todo if k in ("game", "gameport", "msl", "sdk", "sdkfp", "sdknofma")],
                         inc_roots, src / "case")
    bdir = B / "build"
    (bdir / "obj").mkdir(parents=True, exist_ok=True)
    for k, v in fl.items():
        write_if_changed(bdir / f"{k}.rsp", ("\n".join(shlex.quote(str(a)) for a in v) + "\n").encode())
    wrap = job.repo / "tools" / "port" / "cc.py"
    # the DOL's units (game, MSL, SDK: ffcc_reset_sections.h's) get their .init_array renamed to
    # gctor_array: port/runtime/reset.cpp runs those initializers, at start-up and after a soft reset
    # and MSL's C inline definitions (math.h's `extern inline fabs`, float.h's `inline __fpclassify*`:
    # one external definition per C unit under either C inline model; COMDAT-like in Windows' MS mode)
    # become weak, so the link keeps one, as Windows' does
    objcopy = job.llvm / "bin" / "llvm-objcopy"
    weaken = " ".join(f"--weaken-symbol={s}" for s in C_INLINE_DEFS)
    lines = ["ninja_required_version = 1.10", "rule cc",
             f"  command = python3 -I {wrap} $log $dep $obj -- $compiler @$rsp $extra -MD -MF $dep -c $in -o $obj",
             "  deps = gcc", "  depfile = $dep", "  description = CC $in", "", "rule ccg",
             f"  command = python3 -I {wrap} $log $dep $obj -- $compiler @$rsp $extra -MD -MF $dep -c $in -o $obj && "
             f"(test ! -f $obj || {objcopy} --rename-section .init_array=gctor_array {weaken} $obj)",
             "  deps = gcc", "  depfile = $dep", "  description = CC $in", ""]
    flat = {}
    for kind, rel, s, k in todo:
        o = bdir / "obj" / rel.replace("/", "__")
        flat[rel] = o
        comp = job.cc if fl[k][1] == "c" else job.cxx
        rule = "ccg" if kind in ("game", "msl", "sdk") else "cc"
        lines += [f"build {o}.log: {rule} {s} | {bdir / (k + '.rsp')}", f"  log = {o}.log", f"  dep = {o}.d", f"  obj = {o}.o",
                  f"  rsp = {bdir / (k + '.rsp')}", f"  compiler = {comp}", f"  extra = {' '.join(UNIT_EXTRA.get(rel, []))}"]
    write_if_changed(bdir / "build.ninja", ("\n".join(lines) + "\n").encode())
    t1 = time.time()
    r = sh(["ninja", "-C", bdir, f"-j{job.jobs}", "-k", "0"], B / "ninja.log", env=job.env())
    t2 = time.time()

    err_re = re.compile(r"^(.*?):(\d+):(\d+): (?:fatal )?error: (.*)$", re.M)
    stats = {k: {"total": 0, "compiled": 0, "failed": []} for k in ("game", "msl", "sdk", "port")}
    msgs: dict[str, int] = {}
    first: dict[str, str] = {}
    layout_fail = 0
    objs = []
    for kind, rel, s, k in todo:
        o = flat[rel]
        stats[kind]["total"] += 1
        try:
            text = Path(f"{o}.log").read_text(errors="replace")
            rc = json.loads(text.partition("\n")[0])["rc"]
        except (OSError, ValueError, KeyError):
            rc, text = None, ""
        if rc == 0 and Path(f"{o}.o").exists():
            stats[kind]["compiled"] += 1
            objs.append((kind, rel, Path(f"{o}.o")))
        else:
            stats[kind]["failed"].append(rel)
        for m in err_re.finditer(text):
            if "GC_LAYOUT" in m.group(4):
                layout_fail += 1
            nm = re.sub(r"\d+", "N", re.sub(r"'[^']*'", "'X'", m.group(4)))[:110]
            msgs[nm] = msgs.get(nm, 0) + 1
            first.setdefault(rel, f"{Path(m.group(1)).name}:{m.group(2)}: {m.group(4)}"[:240])
    res: dict = {"ok": False, "worker": job.worker, "mirror": mst, "case_aliases": cases, "compile_seconds": round(t2 - t1, 1), "stats": stats,
                 "layout_failed": layout_fail, "errors_top": sorted(msgs.items(), key=lambda x: -x[1])[:40],
                 "first_error": first}
    # --- link: game, MSL, SDK, port in build.py's order, then Aurora's libraries and mGBA
    order = {"game": 0, "msl": 1, "sdk": 2, "port": 3}
    link_objs = [str(o) for kind, rel, o in sorted(objs, key=lambda x: order[x[0]])]
    bindir = job.out / "bin"
    bindir.mkdir(parents=True, exist_ok=True)
    exe, mp = B / "ffcc", B / "ffcc.map"
    if not any(s["failed"] for s in stats.values()) or job.j.get("link_anyway"):
        # the start files by hand: the non-PIE crtbegin.o holds absolute 32-bit relocations (out of range
        # above 2 GB), its PIC twin crtbeginS.o / crtendS.o none
        crt = {n: sh([job.cxx, f"-print-file-name={n}"]).stdout.strip()
               for n in ("crt1.o", "crti.o", "crtbeginS.o", "crtendS.o", "crtn.o")}
        args = ["-nostartfiles", crt["crt1.o"], crt["crti.o"], crt["crtbeginS.o"],
                *link_objs, *au["libs"], mg["lib"], *job.j.get("net_libs", []), "-lpthread", "-ldl", "-lm",
                crt["crtendS.o"], crt["crtn.o"],
                # non-PIE at Windows' /BASE (tools/port/build.py BASE, 0x84000000): the
                # game's objects in MEM1 hold image addresses (vtables, 32-bit slots), and netplay's
                # portable digest masks one fixed window of them, the same on both builds (the code is
                # -fPIE: RIP-relative, no absolute 32-bit relocation needs the image below 2 GB)
                "-fuse-ld=lld", "-no-pie", f"-Wl,--image-base={S['BASE']}", f"-Wl,-Map={mp}", "-Wl,--error-limit=0",
                "-o", str(exe)]
        (B / "link.rsp").write_text("\n".join(shlex.quote(a) for a in args) + "\n")
        t3 = time.time()
        lr = sh([job.cxx, f"@{B / 'link.rsp'}"], B / "link.log", env=job.env())
        text = lr.stdout + lr.stderr
        res["link"] = {"rc": lr.returncode, "seconds": round(time.time() - t3, 1),
                       "undefined": sorted(set(re.findall(r"undefined symbol: (.+)", text)))[:400],
                       "duplicates": sorted(set(re.findall(r"duplicate symbol: (.+)", text)))[:100]}
        if lr.returncode == 0:
            shutil.copy2(exe, bindir / "ffcc")
            shutil.copy2(mp, bindir / "ffcc.map")
            res["ok"] = True
            res["exe"] = str(bindir / "ffcc")
            g = sh(["sh", "-c", f"{job.llvm / 'bin' / 'llvm-objdump'} -T {exe} | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1"])
            res["glibc_floor"] = g.stdout.strip()
            gx = sh(["sh", "-c", f"{job.llvm / 'bin' / 'llvm-objdump'} -T {exe} | grep -o 'GLIBCXX_[0-9.]*' | sort -uV | tail -1"])
            res["glibcxx_floor"] = gx.stdout.strip()
            nd = sh([job.llvm / "bin" / "llvm-readelf", "-d", exe])
            res["needed"] = re.findall(r"\(NEEDED\).*\[(.+)\]", nd.stdout)
            res["exe_bytes"] = exe.stat().st_size
    res["seconds"] = round(time.time() - t0, 1)
    return res


def main(argv: list[str]) -> int:
    global WORK
    job = Job(argv[0])
    # another work root (the job's "work", from FFCC_LINUX_WORK): a cold cache for a control, e.g. two builds of one
    # key at once (the race control), never the shared /var/ffcc
    WORK = Path(job.j.get("work") or WORK)
    if not str(WORK).startswith("/var/"):   # Git Bash rewrote /var/x as C:/Program Files/Git/var/x once: a relative path
        raise SystemExit(f"work root {WORK}: not under the distro's /var/ (FFCC_LINUX_WORK)")
    stages = job.j.get("stages", ["aurora", "mgba", "port"])
    out: dict = {"stages": stages}
    job.out.mkdir(parents=True, exist_ok=True)
    t = time.time()
    au = aurora(job)
    out["aurora"] = {k: v for k, v in au.items() if k not in ("libs", "includes", "defines", "flags")}
    say(f"[linux] aurora: {'ok' if au.get('ok') else au.get('error')} (cached {au.get('cached')}, {time.time() - t:.0f} s)")
    if au.get("ok") and "mgba" in stages + ["port"]:
        t = time.time()
        mg = mgba(job)
        out["mgba"] = mg
        say(f"[linux] mgba: {'ok' if mg.get('ok') else mg.get('error')} (cached {mg.get('cached')}, {time.time() - t:.0f} s)")
        nl = netlibs(job) if mg.get("ok") else {"ok": False}
        out["netlibs"] = nl
        say(f"[linux] netlibs: {'ok' if nl.get('ok') else nl.get('error')} (cached {nl.get('cached')})")
        if mg.get("ok") and nl.get("ok") and "port" in stages:
            job.j["net_includes"] = nl["include_dirs"]
            job.j["net_libs"] = nl["libs"]
            with key_lock(WORK / "port" / job.worker):   # one build of a worker's tree at a time (its mirror, ninja)
                pr = port(job, au, mg)
            out["port"] = pr
            st = pr["stats"]
            say(f"[linux] port: game {st['game']['compiled']}/{st['game']['total']}, msl {st['msl']['compiled']}/{st['msl']['total']}, "
                f"sdk {st['sdk']['compiled']}/{st['sdk']['total']}, port {st['port']['compiled']}/{st['port']['total']}; "
                f"layout failures {pr['layout_failed']}; compile {pr['compile_seconds']} s; link "
                f"{pr.get('link', {}).get('rc', 'not run')}; glibc {pr.get('glibc_floor')}")
    (job.out / "result.json").write_text(json.dumps(out, indent=1))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
