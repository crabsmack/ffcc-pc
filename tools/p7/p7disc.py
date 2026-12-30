"""the extracted scripts and tables: `dvd/cft/*` of the pinned disc under <artifacts>/p7/disc/.

    cft_dir()   the directory <artifacts>/p7/disc/dvd/cft, extracted on first use (FFCC_ISO set: the
                disc check runs first, tools/disccheck.py require())

Every P7 tool that needs the disc's scripts (`.cft`, `.cft.dbg[.N]`) or tables (`.cfd`) takes them
from here: 309 files (132 `.cft`, 132 `.cft.dbg`, `miya_0.cft.dbg.1`, 44 `.cfd`). Game data:
artifacts only, never git.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))     # tools
import repo  # noqa: E402

PREFIX = "dvd/cft/"
EXPECT = 309


def cft_dir() -> Path:
    base = repo.artifacts() / "p7" / "disc"
    out = base / "dvd" / "cft"
    mark = base / "extracted.json"
    if mark.exists():
        try:
            if json.loads(mark.read_text(encoding="utf-8")).get("files") == EXPECT and out.is_dir():
                return out
        except ValueError:
            pass
    import disccheck
    from disc import Disc
    iso = disccheck.require()
    d = Disc(str(iso))
    n = 0
    out.mkdir(parents=True, exist_ok=True)
    for p, o, s in d.files():
        if p.startswith(PREFIX) and "/" not in p[len(PREFIX):]:
            (base / p).write_bytes(d.rd(o, s))
            n += 1
    if n != EXPECT:
        raise SystemExit(f"p7disc: {n} files under {PREFIX} on the disc (want {EXPECT})")
    mark.write_text(json.dumps({"files": n, "disc": str(iso)}), encoding="utf-8")
    return out


if __name__ == "__main__":
    print(cft_dir())
