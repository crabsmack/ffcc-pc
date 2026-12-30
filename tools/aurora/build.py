"""Build Aurora at the pin plus the ffcc-pc patches, cached by content.

    python -I tools/aurora/build.py [--clean] [--jobs N] [--json OUT]

Inputs: config/pins.toml [aurora] (repo, commit, options, the SHA-256 of every downloaded
archive) and [toolchain] (tools/toolchain.py: clang 23.1.5 + lld-link, CMake, Ninja), the patch
files tools/aurora/patches/*.patch (applied in name order) and the wrapper project
tools/aurora/cmake/. Steps:

1. fetch: the pinned commit into the shared <artifacts>/aurora/src (one shallow fetch for every
   worktree; never checked out or edited);
2. key: SHA-256 over commit + patch SHA-256s + toolchain fingerprint + options + wrapper files;
   the build lives in <artifacts>/aurora/keys/<key>/ (`tree/` = `git archive` of the commit with
   the patches applied, `build/` = the CMake tree); a key whose result.json is complete is
   returned as is ("cached"); one build per key at a time (an OS lock; others wait for it);
3. packages: Dawn, SDL3 and nod are downloaded by this script into <artifacts>/aurora/dl/,
   checked against their pinned SHA-256 and handed to CMake as file:// URLs; after configure every
   archive under build/_deps is checked against [aurora.packages] (unknown or different: fail);
4. build: CMake (Ninja, clang/clang++ for x86_64-pc-windows-msvc, lld) + ninja -j<=12 of the
   probe target aurora_linkinfo, which links the GameCube library set; its compile and link lines
   in build.ninja give the consumer's include dirs, defines, flags, libraries and DLLs.

`--clean` deletes the key's tree and build first and records the time as the key's clean build
(clean.json; any build from an empty key dir counts too). A DLL or exe of the key held open by a
running process makes a clean rebuild refuse with kind "busy" rather than fail obscurely.
`--json OUT`: {"ok", "kind": "cached"|"clean"|"incremental"|"busy"|"failed", "commit",
"patches": [sha256], "patch_files", "cached", "seconds", "clean_seconds", "configure_seconds",
"build_seconds", "include_dirs", "defines", "cxxflags", "aurora_cxxflags", "lib_dir", "libs",
"system_libs", "link_flags", "dlls", "key", "dir", "packages": {name: sha256}, "toolchain"}.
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

HERE = Path(__file__).resolve().parent
WRAPPER = HERE / "cmake"
PROBE = "aurora_linkinfo"
VERSION = 2          # bump when this script changes what it builds (part of the key); 2: LF export
# the exported tree is LF whatever the user's global core.autocrlf (upstream's bytes, reproducible)
LF = ["-c", "core.autocrlf=false", "-c", "core.eol=lf"]


class BuildError(Exception):
    def __init__(self, msg: str, kind: str = "failed"):
        super().__init__(msg)
        self.kind = kind


def pin() -> dict:
    return repo.pins()["aurora"]


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 22), b""):
            h.update(b)
    return h.hexdigest()


def sha256_text(p: Path) -> str:
    """A tracked text file's hash with CRLF read as LF: a worktree checked out with core.autocrlf
    must get the same key as one checked out LF, or every worktree builds its own Aurora."""
    return sha256_bytes(p.read_bytes().replace(b"\r\n", b"\n"))


def run(cmd: list, log: Path | None = None, **kw) -> subprocess.CompletedProcess:
    cmd = [str(c) for c in cmd]
    print("+", " ".join(cmd), flush=True)
    if log is None:
        return subprocess.run(cmd, capture_output=True, text=True, **kw)
    with open(log, "a", encoding="utf-8", errors="replace") as f:
        f.write("+ " + " ".join(cmd) + "\n")
        f.flush()
        return subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT, **kw)


def git(src: Path, *args, check: bool = True) -> subprocess.CompletedProcess:
    r = subprocess.run(["git", "-C", str(src), *args], capture_output=True)
    if check and r.returncode:
        raise BuildError(f"git {' '.join(args)}: {r.stderr.decode(errors='replace').strip()}")
    return r


class Lock:
    """An OS lock on PATH, released when the process dies; waits up to `wait` seconds."""
    def __init__(self, path: Path, wait: float = 1800):
        path.parent.mkdir(parents=True, exist_ok=True)
        self.f, self.wait = open(path, "a+"), wait

    def __enter__(self):
        import msvcrt
        t0, said = time.monotonic(), False
        while True:
            self.f.seek(0)
            try:
                msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
                return self
            except OSError:
                if time.monotonic() - t0 > self.wait:
                    raise BuildError(f"{self.f.name} still locked after {self.wait:.0f} s", "busy")
                if not said:
                    print(f"waiting for {self.f.name} (another build of this key) ...", flush=True)
                    said = True
                time.sleep(2)

    def __exit__(self, *exc):
        self.f.close()


# --- 1. fetch -----------------------------------------------------------------------------------
def fetch() -> Path:
    src = repo.artifacts() / "aurora" / "src"
    commit = pin()["commit"]
    with Lock(src.parent / "src.lock"):
        if not (src / ".git").exists():
            src.mkdir(parents=True, exist_ok=True)
            git(src, "init", "--quiet")
            git(src, "remote", "add", "origin", pin()["repo"])
        if git(src, "cat-file", "-e", f"{commit}^{{commit}}", check=False).returncode:
            print(f"fetching {pin()['repo']} {commit[:10]} ...", flush=True)
            git(src, "fetch", "--quiet", "--depth", "1", "origin", commit)
        got = git(src, "rev-parse", f"{commit}^{{commit}}").stdout.decode().strip()
        if got != commit:
            raise BuildError(f"{src}: {commit} resolves to {got}")
    return src


# --- 2. key -------------------------------------------------------------------------------------
def patch_files() -> list[Path]:
    return sorted((repo.ROOT / pin()["patches"]).glob("*.patch"))


def key_inputs(tc: dict, build_type: str) -> dict:
    p = pin()
    return {
        "version": VERSION, "repo": p["repo"], "commit": p["commit"],
        "patches": [[f.name, sha256_text(f)] for f in patch_files()],
        "toolchain": toolchain.fingerprint(tc), "build_type": build_type,
        "cmake_options": p["cmake_options"],
        "packages": {k: v["sha256"] for k, v in sorted(p["packages"].items())},
        "wrapper": {f.name: sha256_text(f) for f in sorted(WRAPPER.iterdir()) if f.is_file()},
    }


def key_of(inputs: dict) -> str:
    return sha256_bytes(json.dumps(inputs, sort_keys=True).encode())[:16]


# --- 3. packages --------------------------------------------------------------------------------
def prefetch() -> dict[str, Path]:
    """The pinned prebuilt binary packages, downloaded once and hash-checked."""
    out = {}
    for name, pk in pin()["packages"].items():
        if "url" not in pk:
            continue
        dest = repo.artifacts() / "aurora" / "dl" / pk["sha256"][:16] / pk["file"]
        if dest.exists() and sha256_file(dest) == pk["sha256"]:
            out[name] = dest
            continue
        dest.parent.mkdir(parents=True, exist_ok=True)
        part = dest.with_name(f"{dest.name}.{os.getpid()}.part")   # a private temp name
        print(f"downloading {pk['url']} ...", flush=True)
        req = urllib.request.Request(pk["url"], headers={"User-Agent": "ffcc-pc-build"})
        with urllib.request.urlopen(req, timeout=60) as r, open(part, "wb") as f:
            shutil.copyfileobj(r, f, 1 << 22)
        got = sha256_file(part)
        if got != pk["sha256"]:
            part.unlink()
            raise BuildError(f"{name}: {pk['url']} has SHA-256 {got}, pin {pk['sha256']}")
        part.replace(dest)
        out[name] = dest
    return out


def check_deps(build: Path, prefetched: dict[str, Path]) -> dict:
    """Every archive CMake downloaded is pinned, with the pinned hash (the prefetched ones were
    checked by prefetch(); CMake extracts those from <artifacts>/aurora/dl/ in place)."""
    pins = pin()["packages"]
    seen = {n: pins[n]["sha256"] for n in prefetched}
    bad = []
    for f in sorted(build.glob("_deps/*-subbuild/*-populate-prefix/src/*")):
        if not f.is_file():
            continue
        name = f.parents[2].name.removesuffix("-subbuild")
        got = sha256_file(f)
        pk = pins.get(name)
        if pk is None:
            bad.append(f"{name}: {f.name} is not pinned in [aurora.packages] (sha256 {got})")
        elif got != pk["sha256"] or f.name != pk["file"]:
            bad.append(f"{name}: {f.name} sha256 {got}, pin {pk['file']} {pk['sha256']}")
        seen[name] = got
    if len(seen) == len(prefetched):
        bad.append(f"no downloaded archives found under {build / '_deps'} (layout changed?)")
    if bad:
        raise BuildError("unpinned or changed downloads: " + "; ".join(bad))
    return seen


# --- 4. build -----------------------------------------------------------------------------------
def export_tree(src: Path, tree: Path, log: Path) -> None:   # cachelock: build() holds the key's Lock (via build_key)
    tmp = tree.with_name(tree.name + ".tmp")
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    proc = subprocess.Popen(["git", "-C", str(src), *LF, "archive", "--format=tar", pin()["commit"]],
                            stdout=subprocess.PIPE)
    with tarfile.open(fileobj=proc.stdout, mode="r|") as tf:
        tf.extractall(tmp, filter="data")
    if proc.wait():
        raise BuildError("git archive failed")
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(tmp.parent))   # not inside the ffcc-pc repo
    for f in patch_files():
        r = run(["git", *LF, "apply", "--whitespace=nowarn", f], log=log, cwd=tmp, env=env)
        if r.returncode:
            raise BuildError(f"patch {f.name} does not apply to {pin()['commit'][:10]}; see {log}")
    tmp.replace(tree)


def in_use(paths: list[Path]) -> list[str]:
    """Files a running process maps (Windows refuses to open them for writing); nothing written."""
    held = []
    for p in paths:
        try:
            with open(p, "r+b"):
                pass
        except PermissionError:
            held.append(str(p))
        except OSError:
            pass
    return held


def key_binaries(kdir: Path) -> list[Path]:
    b = kdir / "build"
    return [*b.glob("*.dll"), *b.glob("*.exe"), *b.glob("_deps/*/bin/*.dll"), *b.glob("_deps/*/*/bin/*.dll")]


def configure(tc: dict, tree: Path, build: Path, pkgs: dict[str, Path], log: Path, build_type: str) -> None:
    p = pin()
    llvm = {k: Path(v).as_posix() if isinstance(v, str) else v for k, v in tc["llvm"].items()}   # CMake: no backslashes
    # a local archive path (CMake reads file:///S:/... as /S:/...): extracted in place, never re-fetched
    urls = [f"-D{p['packages'][n]['cmake']}={path.as_posix()}" for n, path in pkgs.items()]
    cmd = [tc["cmake"]["exe"], "-S", WRAPPER, "-B", build, "-G", "Ninja",
           f"-DCMAKE_MAKE_PROGRAM={Path(tc['ninja']['exe']).as_posix()}",
           f"-DCMAKE_BUILD_TYPE={build_type}",
           f"-DCMAKE_C_COMPILER={llvm['clang']}", f"-DCMAKE_CXX_COMPILER={llvm['clangxx']}",
           f"-DCMAKE_C_COMPILER_TARGET={tc['target']}", f"-DCMAKE_CXX_COMPILER_TARGET={tc['target']}",
           "-DCMAKE_LINKER_TYPE=LLD", f"-DCMAKE_RC_COMPILER={llvm['llvm_rc']}", f"-DCMAKE_MT={llvm['llvm_mt']}",
           f"-DCMAKE_AR={llvm['llvm_ar']}", f"-DAURORA_SOURCE_DIR={tree.as_posix()}",
           *p["cmake_options"], *urls]
    r = run(cmd, log=log, env=toolchain.env(tc))
    if r.returncode:
        raise BuildError(f"configure failed; see {log}")


def ninja_vars(build: Path, out_prefix: str) -> dict:
    """The variables of the first build statement whose outputs start with out_prefix."""
    text = (build / "build.ninja").read_text(encoding="utf-8", errors="replace")
    text = text.replace("$\n", "")                       # ninja line continuations
    lines = text.splitlines()
    for i, ln in enumerate(lines):
        if ln.startswith("build ") and ln[6:].startswith(out_prefix):
            v = {"_rule": ln}
            for nxt in lines[i + 1:]:
                if not nxt.startswith("  "):
                    break
                k, _, val = nxt.strip().partition(" = ")
                v[k] = val.replace("$:", ":").replace("$ ", " ").replace("$$", "$")
            return v
    raise BuildError(f"no build statement for {out_prefix} in {build / 'build.ninja'}")


def tokens(s: str) -> list[str]:
    return [a or b for a, b in re.findall(r'"([^"]*)"|(\S+)', s or "")]


def absolute(build: Path, p: str) -> str:
    q = Path(p)
    return str((q if q.is_absolute() else build / q).resolve())


def link_info(build: Path) -> dict:
    comp = ninja_vars(build, f"CMakeFiles/{PROBE}.dir/linkinfo.cpp.obj")
    link = ninja_vars(build, f"{PROBE}.exe")
    inc, t = [], tokens(comp.get("INCLUDES", ""))
    i = 0
    while i < len(t):
        a = t[i]
        if a in ("-isystem", "-I", "-iquote"):
            inc.append(absolute(build, t[i + 1]))
            i += 2
            continue
        if a.startswith("-I"):
            inc.append(absolute(build, a[2:]))
        elif a.startswith("-isystem"):
            inc.append(absolute(build, a[8:]))
        i += 1
    defines = [a[2:] for a in tokens(comp.get("DEFINES", "")) if a.startswith("-D")]
    libs, system, flags = [], [], []
    for a in tokens(link.get("LINK_LIBRARIES", "")):
        if a.startswith("-l"):
            a = a[2:]
            system.append(a if a.lower().endswith(".lib") else a + ".lib")
        elif a.lower().endswith(".lib") and ("/" in a or "\\" in a):
            libs.append(absolute(build, a))
        elif a.lower().endswith(".lib"):
            system.append(a)
        elif a.startswith("-l"):
            system.append(a[2:] + ".lib")
        else:
            flags.append(a)
    flags = tokens(link.get("LINK_FLAGS", "")) + flags
    return {"include_dirs": list(dict.fromkeys(inc)), "defines": defines,
            "cxxflags": tokens(comp.get("FLAGS", "")), "libs": list(dict.fromkeys(libs)),
            "system_libs": list(dict.fromkeys(system)), "link_flags": flags}


def c_flags(build: Path) -> list[str]:
    try:
        v = ninja_vars(build, "aurora/CMakeFiles/aurora_core.dir/")
    except BuildError:
        return []
    return tokens(v.get("FLAGS", ""))


def build_key(a: argparse.Namespace, tc: dict, src: Path, inputs: dict, key: str) -> dict:   # cachelock: build() holds the key's Lock
    kdir = repo.artifacts() / "aurora" / "keys" / key
    result, cleanf, log = kdir / "result.json", kdir / "clean.json", kdir / "build.log"
    tree, build = kdir / "tree", kdir / "build"
    t0 = time.perf_counter()
    if result.exists() and not a.clean:
        rec = json.loads(result.read_text(encoding="utf-8"))
        if rec.get("ok") and all(Path(x).exists() for x in rec["libs"] + rec["dlls"]):
            rec.pop("cflags", None)
            rec.update(link_info(build), aurora_cxxflags=c_flags(build))    # reported fresh from build.ninja
            rec.update(cached=True, kind="cached", seconds=round(time.perf_counter() - t0, 2))
            if cleanf.exists():
                rec["clean_seconds"] = json.loads(cleanf.read_text(encoding="utf-8"))["seconds"]
            return rec
    if a.clean and kdir.exists():
        held = in_use(key_binaries(kdir))
        if held:
            raise BuildError(f"{len(held)} file(s) of this Aurora build are open in a running process "
                             f"(e.g. {held[0]}); rebuild when none is running", "busy")
        for d in (tree, build):
            shutil.rmtree(d, ignore_errors=True)
        result.unlink(missing_ok=True)
    kdir.mkdir(parents=True, exist_ok=True)
    import presence   # a compile waits while a timing run on this machine asks for quiet
    presence.compile_turn(f"aurora/build.py {key[:12]}")
    fresh = not (build / "build.ninja").exists()
    log.write_text("", encoding="utf-8")
    (kdir / "key.json").write_text(json.dumps(inputs, indent=1), encoding="utf-8")
    if not tree.exists():
        export_tree(src, tree, log)
    pkgs = prefetch()
    t_cfg = time.perf_counter()
    try:
        if fresh:
            shutil.rmtree(build, ignore_errors=True)       # a half-configured tree from a failed run
            configure(tc, tree, build, pkgs, log, inputs["build_type"])
        configure_s = round(time.perf_counter() - t_cfg, 1)
        deps = check_deps(build, pkgs)
        t_b = time.perf_counter()
        r = run([tc["ninja"]["exe"], "-C", build, "-j", str(a.jobs), PROBE], log=log, env=toolchain.env(tc))
        build_s = round(time.perf_counter() - t_b, 1)
        if r.returncode:
            raise BuildError(f"ninja failed; see {log}")
    except BaseException:
        if fresh:      # no half-built 1 GB trees left behind (disk space); the log stays
            shutil.rmtree(build, ignore_errors=True)
        raise
    info = link_info(build)
    dlls = sorted(str(p) for p in build.glob("*.dll"))
    seconds = round(time.perf_counter() - t0, 1)
    if fresh:
        cleanf.write_text(json.dumps({"seconds": seconds, "configure_seconds": configure_s, "build_seconds": build_s,
                                      "jobs": a.jobs, "when": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())},
                                     indent=1), encoding="utf-8")
    rec = {"ok": True, "kind": "clean" if fresh else "incremental", "commit": pin()["commit"],
           "patches": [h for _, h in inputs["patches"]], "patch_files": [n for n, _ in inputs["patches"]],
           "cached": False, "seconds": seconds,
           "clean_seconds": json.loads(cleanf.read_text(encoding="utf-8"))["seconds"] if cleanf.exists() else None,
           "configure_seconds": configure_s, "build_seconds": build_s, "jobs": a.jobs, "build_type": inputs["build_type"],
           **info, "aurora_cxxflags": c_flags(build), "lib_dir": str(build / "aurora"), "dlls": dlls,
           "probe": str(build / f"{PROBE}.exe"), "key": key, "dir": str(kdir), "packages": deps,
           "toolchain": {k: tc["llvm"][k] for k in ("version", "bin", "clang", "clangxx", "lld_link", "llvm_nm",
                                                    "llvm_lib", "resource_dir") if k in tc["llvm"]},
           "msvc": tc["msvc"], "windows_sdk": tc["windows_sdk"],
           "when": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
    missing = [x for x in rec["libs"] + rec["dlls"] if not Path(x).exists()]
    if missing or not rec["libs"] or not rec["dlls"]:
        raise BuildError(f"build finished but outputs are missing: {missing[:3] or 'no libs/dlls parsed'}")
    result.write_text(json.dumps(rec, indent=1), encoding="utf-8")
    return rec


def build(a: argparse.Namespace) -> dict:
    tc = toolchain.ensure()
    if not tc["ok"]:
        raise BuildError("toolchain: " + "; ".join(tc["problems"]))
    src = fetch()
    inputs = key_inputs(tc, a.build_type or pin()["build_type"])
    key = key_of(inputs)
    with Lock(repo.artifacts() / "aurora" / "keys" / f"{key}.lock"):
        return build_key(a, tc, src, inputs, key)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--clean", action="store_true", help="rebuild this key from scratch (a clean-build timing)")
    ap.add_argument("--build-type", help="override the pin's CMAKE_BUILD_TYPE (e.g. Debug; its own key)")
    ap.add_argument("--jobs", type=int, default=min(pin()["max_jobs"], os.cpu_count() or 1))
    ap.add_argument("--json", type=Path, help="write the result here")
    a = ap.parse_args()
    a.jobs = max(1, min(a.jobs, pin()["max_jobs"]))
    t0 = time.perf_counter()
    try:
        rec = build(a)
    except (BuildError, toolchain.ToolchainError, OSError) as e:
        rec = {"ok": False, "kind": getattr(e, "kind", "failed"), "commit": pin()["commit"], "cached": False,
               "seconds": round(time.perf_counter() - t0, 1), "error": str(e)}
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        a.json.write_text(json.dumps(rec, indent=1), encoding="utf-8")
    print(json.dumps({k: rec.get(k) for k in ("ok", "kind", "key", "seconds", "clean_seconds", "error") if k in rec}))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
