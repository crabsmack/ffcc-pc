"""WABT (wasm2c) at the [wabt] pin: fetch the release's Windows binaries once, check the SHA-256,
extract into <artifacts>/p4/wabt/<version>/ (the decomp's GBA programs compiled
for wasm32, then translated to C).

    uv run python -I tools/p4/wabt.py [--json OUT]

Prints (or writes) {"version", "dir", "wasm2c", "wasm_objdump", "include", "runtime_dir"}. The
download is a pinned build tool: one
request, no retry loop.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import repo  # noqa: E402


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def ensure() -> dict:
    p = repo.pins()["wabt"]
    ver = p["version"]
    dl = repo.art("p4", "wabt", "dl", Path(p["url"]).name)
    root = repo.art("p4", "wabt", ver, "x").parent
    tree = root / f"wabt-{ver}"
    if not (tree / "bin" / "wasm2c.exe").exists():
        # one fetch and extract at a time: two at once wrote one .part and extracted over each other's files
        with repo.key_lock(root, "the WABT extract", print):
            if not dl.exists():
                tmp = dl.with_suffix(f".{os.getpid()}.part")   # a private temp name
                req = urllib.request.Request(p["url"], headers={"User-Agent": "ffcc-pc-build"})
                with urllib.request.urlopen(req, timeout=120) as r, open(tmp, "wb") as f:
                    shutil.copyfileobj(r, f)
                tmp.replace(dl)
            got = sha256_file(dl)
            if got != p["sha256"]:
                sys.exit(f"wabt: {dl} has sha256 {got}, the pin says {p['sha256']}")
            if not (tree / "bin" / "wasm2c.exe").exists():
                with tarfile.open(dl) as t:
                    t.extractall(root, filter="data")
    if not (tree / "bin" / "wasm2c.exe").exists():
        sys.exit(f"wabt: no bin/wasm2c.exe under {tree}")
    dll = libcrypto_beside(tree / "bin")
    inc = next((d for d in (tree / "include",) if (d / "wasm-rt.h").exists()), None)
    if inc is None:
        hits = sorted(tree.rglob("wasm-rt.h"))
        inc = hits[0].parent if hits else None
    impl = sorted(tree.rglob("wasm-rt-impl.c"))
    return {"version": ver, "dir": str(tree), "wasm2c": str(tree / "bin" / "wasm2c.exe"),
            "wasm_objdump": str(tree / "bin" / "wasm-objdump.exe"),
            "include": str(inc) if inc else None, "runtime_dir": str(impl[0].parent) if impl else None,
            "libcrypto": str(dll)}


# The release's wasm2c.exe imports libcrypto-3-x64.dll (OpenSSL, for its SHA-256 of function types)
# and the release doesn't carry it. Only Git Bash's PATH (/ucrt64/bin) had it, so a build started from
# PowerShell or cmd failed with 0xC0000135 (STATUS_DLL_NOT_FOUND) at every wasm2c call (
# 251, 276). Windows looks in the exe's own directory first, so a copy beside wasm2c.exe makes the tool
# independent of the calling shell. The copy comes from Git for Windows (always present where this repo
# is checked out; its libcrypto imports only system DLLs) or FFCC_LIBCRYPTO; wasm2c's output doesn't
# depend on which OpenSSL build computes the hashes (SHA-256 is SHA-256).
LIBCRYPTO = "libcrypto-3-x64.dll"


def libcrypto_sources() -> list[Path]:
    """Where a libcrypto-3-x64.dll can be found on this machine, in order of preference."""
    out: list[Path] = []
    if os.environ.get("FFCC_LIBCRYPTO"):
        out.append(Path(os.environ["FFCC_LIBCRYPTO"]))
    git = shutil.which("git")
    if git:
        try:
            # wall: a hang guard on a one-line git query (milliseconds); a timeout only skips this PATH hint
            ex = subprocess.run([git, "--exec-path"], capture_output=True, text=True, timeout=30).stdout.strip()
        except (OSError, subprocess.SubprocessError):
            ex = ""
        if ex:
            out += [Path(ex) / LIBCRYPTO, Path(ex).parents[1] / "bin" / LIBCRYPTO]
        g = Path(git).resolve()
        for top in (g.parent.parent, g.parent.parent.parent):   # <Git>/cmd/git.exe, <Git>/mingw64/bin/git.exe
            out += [top / d / "bin" / LIBCRYPTO for d in ("ucrt64", "mingw64", "clang64")]
    for pf in (os.environ.get("ProgramFiles", r"C:\Program Files"), os.environ.get("ProgramW6432", "")):
        if pf:
            out += [Path(pf) / "Git" / d / "bin" / LIBCRYPTO for d in ("ucrt64", "mingw64", "clang64")]
    return out


def libcrypto_beside(bindir: Path) -> Path:
    """Put libcrypto-3-x64.dll beside wasm2c.exe (once) and return its path."""
    dst = bindir / LIBCRYPTO
    if dst.exists():
        return dst
    src = next((p for p in libcrypto_sources() if p.is_file()), None)
    if src is None:
        sys.exit(f"wabt: wasm2c.exe needs {LIBCRYPTO} and none was found (Git for Windows' ucrt64/bin has one; "
                 f"or set FFCC_LIBCRYPTO to a 64-bit OpenSSL 3 libcrypto)")
    tmp = dst.with_suffix(f".{os.getpid()}.part")   # workers share <artifacts>: a private temp name
    shutil.copyfile(src, tmp)
    try:
        tmp.replace(dst)
    except OSError:          # another worker's copy landed first and is loaded by its wasm2c
        tmp.unlink(missing_ok=True)
        if not dst.exists():
            raise
    return dst


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--json")
    a = ap.parse_args()
    info = ensure()
    text = json.dumps(info, indent=1)
    if a.json:
        Path(a.json).write_text(text + "\n", encoding="utf-8")
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
