"""The portable native toolchain: clang/lld-link/llvm-* 23.1.5, CMake 4.4.5, Ninja 1.13.2.

    python -I tools/toolchain.py [--json OUT] [--verify]

Provisions, once per machine and shared by every worktree (nothing installed system-wide):

1. LLVM: the official release tarball pinned in config/pins.toml [toolchain] (SHA-256 and size),
   found under one of `llvm_search` (P0's native probe kept a copy) or downloaded to
   <artifacts>/toolchain/dl/; the listed `bin/` tools, every `bin/*.dll` and `lib/clang/**` are
   extracted to <artifacts>/toolchain/llvm-<version>/ (stamped by `extract.json`);
2. CMake and Ninja: PyPI wheels at the pinned versions in a uv-managed venv
   <artifacts>/toolchain/venv (stamped by `venv.json`; plain `venv` + pip if uv is absent);
3. checks each tool's `--version` against the pin, and reports which MSVC toolset and Windows SDK
   clang picks up by itself (the installed VS; part of tools/aurora/build.py's cache key).

`--verify` rehashes the tarball even when the stamp says it was verified. Prints (and `--json`
writes) `{"ok", "seconds", "llvm": {"version", "bin", "resource_dir", "<tool>": path ...},
"cmake": {"version", "exe"}, "ninja": {"version", "exe"}, "msvc": {"toolset", "dir"},
"windows_sdk": {"version", "dir"}, "target", "path": [dirs to put first on PATH]}`.

From another tool:  `import toolchain; tc = toolchain.ensure(); env = toolchain.env(tc)`.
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

sys.path.insert(0, str(Path(__file__).resolve().parent))   # tools/ (python -I leaves it off sys.path)
import repo  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
# the tool name used in the JSON (clang++ is not a valid key for callers' attribute-style use)
KEYS = {"clang++": "clangxx"}


class ToolchainError(Exception):
    pass


def pin() -> dict:
    return repo.pins()["toolchain"]


def root() -> Path:
    return repo.art("toolchain", "x").parent


def sha256_file(path: Path, chunk: int = 1 << 24) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(chunk), b""):
            h.update(b)
    return h.hexdigest()


def run(cmd: list, **kw) -> subprocess.CompletedProcess:
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, **kw)


# --- 1. LLVM ------------------------------------------------------------------------------------
def tarball(verify: bool) -> Path:
    """The pinned tarball, hash-checked (cached by path + size + mtime in toolchain/tarball.json)."""
    p = pin()
    cands = [repo.artifacts() / d / p["llvm_tarball"] for d in p["llvm_search"]]
    stamp = root() / "tarball.json"
    seen = json.loads(stamp.read_text(encoding="utf-8")) if stamp.exists() else {}
    for c in cands:
        if not c.exists() or c.stat().st_size != p["llvm_size"]:
            continue
        key = f"{c.resolve()}|{c.stat().st_size}|{c.stat().st_mtime_ns}"
        if not verify and seen.get("key") == key and seen.get("sha256") == p["llvm_sha256"]:
            return c
        print(f"hashing {c} ...", flush=True)
        if sha256_file(c) == p["llvm_sha256"]:
            repo.write_atomic(stamp, json.dumps({"key": key, "sha256": p["llvm_sha256"]}))
            return c
        print(f"  {c}: SHA-256 mismatch, ignored", flush=True)
    dest = root() / "dl" / p["llvm_tarball"]
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_suffix(f"{dest.suffix}.{os.getpid()}.part")   # a private temp name
    print(f"downloading {p['llvm_url']} ...", flush=True)
    req = urllib.request.Request(p["llvm_url"], headers={"User-Agent": "ffcc-pc-toolchain"})
    with urllib.request.urlopen(req, timeout=60) as r, open(part, "wb") as f:
        shutil.copyfileobj(r, f, 1 << 22)
    got = sha256_file(part)
    if got != p["llvm_sha256"]:
        part.unlink()
        raise ToolchainError(f"downloaded {p['llvm_tarball']} has SHA-256 {got}, pin {p['llvm_sha256']}")
    part.replace(dest)
    return tarball(verify=False)


def llvm_dir() -> Path:
    return root() / f"llvm-{pin()['llvm_version']}"


def extract(verify: bool) -> Path:
    p = pin()
    dest = llvm_dir()
    stamp = dest / "extract.json"
    want = sorted(p["llvm_bins"])

    def ready() -> bool:
        if not stamp.exists():
            return False
        s = json.loads(stamp.read_text(encoding="utf-8"))
        return (s.get("sha256") == p["llvm_sha256"] and s.get("bins") == want
                and all((dest / "bin" / f"{b}{EXE}").exists() for b in s.get("found", [])))

    if ready():
        if verify:
            tarball(verify=True)
        return dest
    # one extract at a time: two at once shared llvm-<v>.tmp, and the second's delete of the destination came
    # under the first's clang; checked again under the lock (the other may have extracted it meanwhile)
    with repo.key_lock(dest, "the LLVM extract", print):
        if ready():
            return dest
        return extract_locked(p, dest, want, verify)


def extract_locked(p: dict, dest: Path, want: list, verify: bool) -> Path:   # cachelock: extract() holds its key_lock
    src = tarball(verify)
    tmp = dest.with_name(dest.name + ".tmp")
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    names = {f"{b}{EXE}" for b in want}
    found: list[str] = []
    by_hash: dict[str, Path] = {}       # identical tool binaries (clang/clang++, llvm-ar/llvm-lib): hard links
    t0 = time.perf_counter()
    print(f"extracting {src.name} (the pinned bin/ tools + lib/clang) ...", flush=True)
    try:
        with tarfile.open(src, "r|xz") as tf:
            for m in tf:
                parts = m.name.split("/", 1)
                if len(parts) < 2:
                    continue
                rel = parts[1]                                   # strip clang+llvm-<v>-<triple>/
                top = rel.split("/")
                keep = rel.startswith("lib/clang/") or (len(top) == 2 and top[0] == "bin" and top[1] in names)
                if not keep or not (m.isfile() or m.isdir()):
                    continue
                out = tmp / rel
                if m.isdir():
                    out.mkdir(parents=True, exist_ok=True)
                    continue
                out.parent.mkdir(parents=True, exist_ok=True)
                h = hashlib.sha256()
                with tf.extractfile(m) as fsrc, open(out, "wb") as fdst:
                    for b in iter(lambda: fsrc.read(1 << 22), b""):
                        h.update(b)
                        fdst.write(b)
                if top[0] == "bin":
                    found.append(top[1][: -len(EXE)] if EXE else top[1])
                    same = by_hash.get(h.hexdigest())
                    if same is not None:
                        out.unlink()
                        os.link(same, out)
                    else:
                        by_hash[h.hexdigest()] = out
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)           # never leave a partial extract behind
        raise
    missing = sorted(set(want) - set(found))
    for req in ("clang", "clang++", "lld-link", "llvm-nm", "llvm-lib", "llvm-ar", "llvm-rc", "llvm-mt"):
        if req in missing:
            shutil.rmtree(tmp, ignore_errors=True)
            raise ToolchainError(f"{src.name} has no bin/{req}{EXE}")
    (tmp / "extract.json").write_text(json.dumps({
        "sha256": p["llvm_sha256"], "tarball": str(src), "bins": want, "found": sorted(found),
        "missing": missing, "seconds": round(time.perf_counter() - t0, 1)}, indent=1), encoding="utf-8")
    shutil.rmtree(dest, ignore_errors=True)
    tmp.replace(dest)
    return dest


# --- 2. CMake + Ninja ---------------------------------------------------------------------------
def venv_dir() -> Path:
    return root() / "venv"


def scripts() -> Path:
    return venv_dir() / ("Scripts" if os.name == "nt" else "bin")


def ensure_venv() -> Path:
    p = pin()
    stamp = venv_dir() / "venv.json"
    want = {"cmake": p["cmake"], "ninja": p["ninja"]}
    def ready() -> bool:
        return stamp.exists() and json.loads(stamp.read_text(encoding="utf-8")) == want \
            and (scripts() / f"cmake{EXE}").exists() and (scripts() / f"ninja{EXE}").exists()

    if ready():
        return scripts()
    with repo.key_lock(venv_dir(), "the toolchain venv", print):   # one install at a time
        if ready():
            return scripts()
        return install_venv(p, stamp, want)


def install_venv(p: dict, stamp: Path, want: dict) -> Path:
    pkgs =[f"cmake=={p['cmake']}", f"ninja=={p['ninja']}"]
    uv = shutil.which("uv")
    py = scripts() / f"python{EXE}"
    if uv:
        if not py.exists():
            r = run([uv, "venv", "--quiet", "--python", sys.executable, venv_dir()])
            if r.returncode:
                raise ToolchainError(f"uv venv failed: {r.stderr.strip()}")
        r = run([uv, "pip", "install", "--quiet", "--python", py, *pkgs])
    else:
        if not py.exists():
            r = run([sys.executable, "-m", "venv", venv_dir()])
            if r.returncode:
                raise ToolchainError(f"venv failed: {r.stderr.strip()}")
        r = run([py, "-m", "pip", "install", "--quiet", *pkgs])
    if r.returncode:
        raise ToolchainError(f"installing {pkgs} failed: {r.stderr.strip()}")
    repo.write_atomic(stamp, json.dumps(want))
    return scripts()


# --- 3. versions and the MSVC/SDK clang finds ---------------------------------------------------
def version_of(exe: Path, pattern: str) -> str | None:
    r = run([exe, "--version"])
    m = re.search(pattern, r.stdout + r.stderr)
    return m.group(1) if m else None


def msvc_and_sdk(clangxx: Path, target: str) -> tuple[dict, dict]:
    """The MSVC STL and Windows SDK include dirs clang searches (it finds the installed VS itself)."""
    r = run([clangxx, f"--target={target}", "-v", "-E", "-x", "c++", os.devnull])
    msvc, sdk = {}, {}
    for line in (r.stderr or "").splitlines():
        s = line.strip()
        m = re.search(r"(.*[\\/]MSVC[\\/](\d+\.\d+\.\d+))[\\/]include$", s, re.I)
        if m and not msvc:
            msvc = {"toolset": m.group(2), "dir": m.group(1)}
        m = re.search(r"(.*Windows Kits[\\/]10)[\\/]include[\\/](10\.[\d.]+)[\\/]ucrt$", s, re.I)
        if m and not sdk:
            sdk = {"version": m.group(2), "dir": m.group(1)}
    return msvc, sdk


def ensure(verify: bool = False) -> dict:
    p = pin()
    t0 = time.perf_counter()
    ld = extract(verify)
    sc = ensure_venv()
    bin_ = ld / "bin"
    found = json.loads((ld / "extract.json").read_text(encoding="utf-8"))["found"]
    llvm = {"version": None, "bin": str(bin_)}
    for b in found:
        llvm[KEYS.get(b, b.replace("-", "_"))] = str(bin_ / f"{b}{EXE}")
    llvm["version"] = version_of(bin_ / f"clang{EXE}", r"clang version (\d+\.\d+\.\d+)")
    lld = version_of(bin_ / f"lld-link{EXE}", r"LLD (\d+\.\d+\.\d+)")
    res = sorted((ld / "lib" / "clang").iterdir())
    llvm["resource_dir"] = str(res[-1]) if res else None
    cm = version_of(sc / f"cmake{EXE}", r"cmake version (\d+\.\d+\.\d+)")
    nj = version_of(sc / f"ninja{EXE}", r"(\d+\.\d+\.\d+)")
    msvc, sdk = msvc_and_sdk(bin_ / f"clang++{EXE}", p["target"])
    problems = []
    if llvm["version"] != p["llvm_version"]:
        problems.append(f"clang {llvm['version']} != pin {p['llvm_version']}")
    if lld != p["llvm_version"]:
        problems.append(f"lld-link {lld} != pin {p['llvm_version']}")
    if cm != p["cmake"]:
        problems.append(f"cmake {cm} != pin {p['cmake']}")
    if nj != p["ninja"]:
        problems.append(f"ninja {nj} != pin {p['ninja']}")
    if not msvc or not sdk:
        problems.append("clang found no MSVC STL / Windows SDK (install VS 2022 Build Tools + a Windows 10/11 SDK)")
    return {"ok": not problems, "problems": problems, "seconds": round(time.perf_counter() - t0, 1),
            "llvm": llvm, "cmake": {"version": cm, "exe": str(sc / f"cmake{EXE}")},
            "ninja": {"version": nj, "exe": str(sc / f"ninja{EXE}")}, "msvc": msvc, "windows_sdk": sdk,
            "target": p["target"], "path": [str(bin_), str(sc)]}


def env(tc: dict, base: dict | None = None) -> dict:
    """An environment with the toolchain first on PATH (and nothing else changed)."""
    e = dict(os.environ if base is None else base)
    e["PATH"] = os.pathsep.join([*tc["path"], e.get("PATH", "")])
    return e


def fingerprint(tc: dict) -> dict:
    """What identifies this toolchain in a build cache key."""
    return {"llvm": tc["llvm"]["version"], "llvm_sha256": pin()["llvm_sha256"], "cmake": tc["cmake"]["version"],
            "ninja": tc["ninja"]["version"], "msvc": tc["msvc"].get("toolset"),
            "windows_sdk": tc["windows_sdk"].get("version"), "target": tc["target"]}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--json", type=Path, help="write the result here")
    ap.add_argument("--verify", action="store_true", help="rehash the tarball even if stamped")
    a = ap.parse_args()
    try:
        rec = ensure(a.verify)
    except (ToolchainError, OSError) as e:
        rec = {"ok": False, "problems": [str(e)], "error": str(e)}
    if a.json:
        repo.write_atomic(a.json, json.dumps(rec, indent=1))   # callers in parallel steps read it back
    print(json.dumps(rec, indent=1))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
