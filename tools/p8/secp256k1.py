"""libsecp256k1 for the launcher's open game list (port/online/relay_crypto.cpp), at its pin.

    python -I tools/p8/secp256k1.py          fetch if needed, check, extract; print the tree

config/pins.toml [secp256k1]: the release archive's URL, size and SHA-256. The archive goes to
<artifacts>/p8/secp256k1/dl/ and is refused unless both match; it is unpacked (tarfile's "data" filter) into
<artifacts>/p8/secp256k1/src/ and never edited. Nothing of its own build system runs: tools/port/build.py and
tools/linux/inwsl.py compile UNITS with DEFINES, which turn on the three modules used and no other (ecdh, extrakeys,
schnorrsig); the rest are the values its CMakeLists.txt sets by default.
"""
from __future__ import annotations

import hashlib
import os
import shutil
import sys
import tarfile
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/
import repo  # noqa: E402

UNITS = ["src/secp256k1.c", "src/precomputed_ecmult.c", "src/precomputed_ecmult_gen.c"]
DEFINES = ["SECP256K1_STATIC", "ENABLE_MODULE_ECDH=1", "ENABLE_MODULE_EXTRAKEYS=1", "ENABLE_MODULE_SCHNORRSIG=1",
           "ECMULT_WINDOW_SIZE=15", "COMB_BLOCKS=43", "COMB_TEETH=6"]


def fetch(p: dict) -> Path:
    dst = repo.art("p8", "secp256k1", "dl", p["url"].rsplit("/", 1)[1])
    if not dst.exists():
        dst.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst.with_suffix(f".{os.getpid()}.part")
        req = urllib.request.Request(p["url"], headers={"User-Agent": "ffcc-pc-build"})
        with urllib.request.urlopen(req, timeout=120) as r, open(tmp, "wb") as f:
            shutil.copyfileobj(r, f)
        tmp.replace(dst)
    b = dst.read_bytes()
    got = hashlib.sha256(b).hexdigest()
    if len(b) != p["size"] or got != p["sha256"]:
        raise SystemExit(f"secp256k1: {dst} has {len(b)} bytes, sha256 {got}; the pin says {p['size']}, {p['sha256']}")
    return dst


def tree(pin: dict | None = None) -> Path:
    p = pin or repo.pins()["secp256k1"]
    tgz = fetch(p)
    root = repo.art("p8", "secp256k1", "src")
    out = root / tgz.name.removesuffix(".tar.gz")
    if not (out / UNITS[0]).exists():
        tmp = root / f"tmp-{os.getpid()}"
        tmp.mkdir(parents=True)
        with tarfile.open(tgz) as t:
            t.extractall(tmp, filter="data")
        try:
            (tmp / out.name).rename(out)
        except OSError:   # another build was first
            if not (out / UNITS[0]).exists():
                raise
        shutil.rmtree(tmp, ignore_errors=True)   # cachelock: this process's own temp dir; the tree is moved into place whole
    return out


if __name__ == "__main__":
    print(tree())
