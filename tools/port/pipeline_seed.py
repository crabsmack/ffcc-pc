"""The pipeline starter: Aurora's initial_pipeline_cache.db built on this machine from the corpus runs.

    python -I tools/port/pipeline_seed.py OUT_DIR [--json OUT]     (builds OUT_DIR/initial_pipeline_cache.db)
    python -I tools/port/pipeline_seed.py --selftest

Why (the design notes): Aurora skips a GX draw until its pipeline compiles (the pop-in), and
pre-compiles at start, in the background and in first-use order, every config its user dir's
pipeline_cache.db remembers, after merging a seed `initial_pipeline_cache.db` from its resourcesPath
(port/main.cpp: FFCC_PIPELINE_SEED). A play dir only remembers the areas it has played, so every
new area popped in. The corpus runs (tools/port/run.py) keep each worker's pipeline_cache.db in
<artifacts>/port/<worker>/seed/; their configs cover the title, the menus, a new game, the
caravan, the world map, a dungeon and its boss.

What: the union of the GX and clear pipeline configs of every worker seed: per shader type only the
(config_version, config_size) of the newest seed that has the type (older Aurora builds' rows would
be pruned or skipped by Aurora anyway), first_frame_used the minimum over seeds (Aurora's warm-up
order). Configs only: GX state of the game's draws, no game data, no driver blobs, but game-derived,
so the file lives under <artifacts> (never in git). The seeds are opened read-only (immutable for
files no process writes: a WAL-less copy made by run.py's VACUUM INTO).

JSON: {"ok", "out", "rows", "by_type": {type: rows}, "seeds": n, "seed_files": [..], "skipped_rows"}.
"""
from __future__ import annotations

import argparse
import json
import os
import sqlite3
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

NAME = "initial_pipeline_cache.db"
SCHEMA = 1   # Aurora's PipelineCacheSchema (lib/gfx/pipeline_cache.cpp at the pin)
DDL = """CREATE TABLE aurora_schema(value INTEGER);
CREATE TABLE pipeline_cache (
  type INTEGER NOT NULL,
  hash INTEGER NOT NULL,
  config_version INTEGER NOT NULL,
  config_size INTEGER NOT NULL,
  config BLOB NOT NULL,
  first_frame_used INTEGER NOT NULL,
  PRIMARY KEY (type, hash)
);"""


def seed_files() -> list[Path]:
    import repo
    return sorted(repo.artifacts().glob("port/*/seed/pipeline_cache.db"))


def read_rows(db: Path) -> list[tuple]:
    con = sqlite3.connect(f"file:{db.as_posix()}?mode=ro&immutable=1", uri=True)
    try:
        if not con.execute("SELECT 1 FROM aurora_schema WHERE value = ?", (SCHEMA,)).fetchone():
            return []
        return con.execute("SELECT type, hash, config_version, config_size, config, first_frame_used "
                           "FROM pipeline_cache").fetchall()
    except sqlite3.Error:
        return []
    finally:
        con.close()


def build(out_dir: Path, seeds: list[Path] | None = None) -> dict:
    seeds = seed_files() if seeds is None else seeds
    by_seed = []
    for s in sorted(seeds, key=lambda p: p.stat().st_mtime, reverse=True):
        rows = read_rows(s)
        if rows:
            by_seed.append((s, rows))
    # per type, the (version, size) of the newest seed holding that type
    canon: dict[int, tuple[int, int]] = {}
    for _, rows in by_seed:
        for t, _h, v, sz, _c, _f in rows:
            canon.setdefault(t, (v, sz))
    merged: dict[tuple[int, int], list] = {}
    skipped = 0
    for _, rows in by_seed:
        for t, h, v, sz, cfg, ff in rows:
            if canon.get(t) != (v, sz) or len(cfg) != sz:
                skipped += 1
                continue
            k = (t, h)
            if k in merged:
                merged[k][5] = min(merged[k][5], ff)
            else:
                merged[k] = [t, h, v, sz, cfg, ff]
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / NAME
    fd, tmp = tempfile.mkstemp(prefix=NAME, suffix=".tmp", dir=out_dir)
    os.close(fd)
    os.unlink(tmp)
    con = sqlite3.connect(tmp)
    try:
        con.executescript(DDL)
        con.execute("INSERT INTO aurora_schema VALUES (?)", (SCHEMA,))
        con.executemany("INSERT INTO pipeline_cache VALUES (?, ?, ?, ?, ?, ?)", list(merged.values()))
        con.commit()
    finally:
        con.close()
    os.replace(tmp, out)
    by_type: dict[int, int] = {}
    for t, *_ in merged.values():
        by_type[t] = by_type.get(t, 0) + 1
    return {"ok": bool(merged), "out": str(out), "rows": len(merged), "by_type": by_type, "seeds": len(by_seed),
            "seed_files": [str(s) for s, _ in by_seed], "skipped_rows": skipped, "canon": canon}


def selftest() -> dict:
    """Two synthetic seeds: the union, the minimum first frame, an old version's row left out."""
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        def mk(name: str, rows: list[tuple]) -> Path:
            p = d / name / "pipeline_cache.db"
            p.parent.mkdir()
            con = sqlite3.connect(p)
            con.executescript(DDL)
            con.execute("INSERT INTO aurora_schema VALUES (?)", (SCHEMA,))
            con.executemany("INSERT INTO pipeline_cache VALUES (?, ?, ?, ?, ?, ?)", rows)
            con.commit()
            con.close()
            return p
        a = mk("a", [(1, 10, 13, 4, b"abcd", 50), (1, 11, 13, 4, b"efgh", 7), (0, 1, 5, 2, b"zz", 1)])
        b = mk("b", [(1, 10, 13, 4, b"abcd", 20), (1, 12, 12, 4, b"old!", 1)])
        os.utime(a, (1, 1))   # b is the newest: its GX (13, 4) is canonical; the clear type comes from a
        r = build(d / "out", [a, b])
        con = sqlite3.connect(r["out"])
        rows = dict(((t, h), ff) for t, h, ff in con.execute("SELECT type, hash, first_frame_used FROM pipeline_cache"))
        con.close()
    ok = rows == {(1, 10): 20, (1, 11): 7, (0, 1): 1} and r["skipped_rows"] == 1
    return {"ok": ok, "rows": {f"{k}": v for k, v in rows.items()}, "skipped": r["skipped_rows"]}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("out_dir", nargs="?")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--json")
    a = ap.parse_args()
    if a.selftest:
        res = selftest()
    elif a.out_dir:
        res = build(Path(a.out_dir))
    else:
        ap.error("OUT_DIR or --selftest")
    if a.json:
        Path(a.json).write_text(json.dumps(res, indent=1, default=str), encoding="utf-8")
    print(json.dumps({k: v for k, v in res.items() if k != "seed_files"}, default=str))
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
