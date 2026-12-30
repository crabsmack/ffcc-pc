"""The one disc check: every tool that reads the disc calls `require()` first.

    python -I tools/disccheck.py [ISO] [--fresh]    verify $FFCC_ISO (or ISO); exit 1 and say why if not

It accepts only the USA dump pinned in config/pins.toml [disc] (GCCE01, SHA-1 3aced851…,
1,459,978,240 bytes) and refuses anything else with the reason. Hashing the 1.46 GB image takes
seconds to minutes depending on the drive, so the result is cached in
`<artifacts>/cache/disc-sha1.json`, keyed on the resolved path + size + mtime: any change to the
file (or a different file at the path) is rehashed. `--fresh` ignores the cache.

    sys.path.insert(0, str(Path(__file__).resolve().parent))   # from another tool in tools/
    import disccheck
    iso = disccheck.require(path_or_None)                      # exits with the message on refusal
"""
from __future__ import annotations

import hashlib
import json
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import repo  # noqa: E402


class DiscError(Exception):
    pass


def expected() -> dict:
    return repo.pins()["disc"]


def sha1_file(path: Path, chunk: int = 1 << 24) -> str:
    h = hashlib.sha1()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(chunk), b""):
            h.update(b)
    return h.hexdigest()


def _cache_path() -> Path:
    return repo.art("cache", "disc-sha1.json")


def _load_cache() -> dict:
    try:
        return json.loads(_cache_path().read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}


def _store(key: str, sha: str) -> None:
    c = _load_cache()
    c[key] = sha
    p = _cache_path()
    tmp = p.with_suffix(f".{os.getpid()}.tmp")
    tmp.write_text(json.dumps(c, indent=1), encoding="utf-8")
    os.replace(tmp, p)


def disc_path(path: str | os.PathLike | None = None) -> Path:
    env = expected().get("env", "FFCC_ISO")
    p = path or os.environ.get(env)
    if not p:
        raise DiscError(f"no disc: set {env} to your USA dump (GCCE01) or pass its path")
    return Path(p)


def verify(path: str | os.PathLike | None = None, *, fresh: bool = False, log=None,
           expect: dict | None = None) -> Path:
    """The verified disc path, or DiscError saying why it is refused. `expect` overrides the pinned
    {sha1, size} (the checker's negative control only)."""
    want = expect or expected()
    p = disc_path(path)
    if not p.is_file():
        raise DiscError(f"no disc at {p}")
    p = p.resolve()
    st = p.stat()
    if st.st_size != want["size"]:
        raise DiscError(f"{p} is {st.st_size:,} bytes; the USA dump (GCCE01, SHA-1 {want['sha1']}) is "
                        f"{want['size']:,}: refusing it (a trimmed, compressed or other-region image)")
    key = f"{p}|{st.st_size}|{st.st_mtime_ns}"
    sha = None if fresh else _load_cache().get(key)
    if sha is None:
        t = time.perf_counter()
        sha = sha1_file(p)
        _store(key, sha)
        if log:
            log(f"disc SHA-1 computed in {time.perf_counter() - t:.1f} s (cached for next time)")
    if sha != want["sha1"]:
        raise DiscError(f"{p} has SHA-1 {sha}, not the USA dump's {want['sha1']}: refusing it")
    return p


def require(path: str | os.PathLike | None = None, *, fresh: bool = False) -> Path:
    """verify(), exiting with the refusal message (for command-line tools)."""
    try:
        return verify(path, fresh=fresh, log=lambda m: print(m, file=sys.stderr))
    except DiscError as e:
        sys.exit(f"disc check: {e}")


def main(argv: list[str]) -> int:
    args = [a for a in argv if a != "--fresh"]
    t = time.perf_counter()
    p = require(args[0] if args else None, fresh="--fresh" in argv)
    print(f"OK {p} is the USA dump (SHA-1 {expected()['sha1']}) [{time.perf_counter() - t:.2f} s]")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
