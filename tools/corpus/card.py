"""GameCube raw memory cards (.raw) for the corpus: build one from .gci saves, list one, check one.

usage: python -I tools/corpus/card.py build OUT.raw GCI [GCI ...] [--format-time N]
       python -I tools/corpus/card.py ls CARD.raw [--json]
       python -I tools/corpus/card.py extract CARD.raw GAMECODE OUT.gci
       python -I tools/corpus/card.py corpus [--json OUT]     (the corpus card, see below)

The format is Dolphin's GCMemcard (Source/Core/Core/HW/GCMemcard/GCMemcard.{h,cpp} at the pin;
read, not copied): 8 KiB blocks; block 0 the header, 1-2 the directory and its backup, 3-4 the
block allocation table (BAT) and its backup, data from block 5. `build` does what Dolphin does
when its Memory Card Manager formats a new 2043-block card (GCMemcard::Format) and then imports
each GCI (GCMemcard::ImportFile): the directory/BAT copy that is not active gets the new state and
its update counter + 1, the save's first block is the next free block after the last allocated
one, its copy counter + 1. Everything Dolphin takes from the host there (the format time, the
SRAM flash id, RTC bias, language) is fixed here instead, so the same inputs give the same bytes:
format time 0 unless --format-time, flash id zeros, bias 0, language 0 (English), ANSI encoding.
Dolphin derives the console's SRAM flash id from the inserted card's header
(Sram.cpp SetCardFlashID), so any fixed header is a consistent card.

The corpus card: a USA save (22 blocks), read only, never modified; written to <artifacts>/corpus/card/card.raw (gitignored: a save is
game data) with a JSON record of the inputs' and the output's SHA-1s. run.py copies it fresh into
each run's user dir.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import repo  # noqa: E402

BLOCK = 0x2000
DENTRY = 0x40
DIRLEN = 127
FST_BLOCKS = 5
SIZE_MB = 0x80  # 2043-block card, 16 MiB
MBIT_TO_BLOCKS = (1024 * 1024) // (BLOCK * 8)

ARCHIVE = Path(os.environ.get("FFCC_CARD_ARCHIVE", "cards"))
USER_SAVE = "01-GCCE-FFCC.gci"
USER_SAVE_SHA256 = os.environ.get("FFCC_CARD_SAVE_SHA256", "")
USER_CARD = "card.raw"  # the card that save was exported from (cross-check only)


def checksums(data: bytes) -> tuple[int, int]:
    """CalculateMemcardChecksums: u16 big-endian sum and sum of complements; 0xFFFF becomes 0."""
    s = inv = 0
    for (w,) in struct.iter_unpack(">H", data):
        s = (s + w) & 0xFFFF
        inv = (inv + (w ^ 0xFFFF)) & 0xFFFF
    return (0 if s == 0xFFFF else s), (0 if inv == 0xFFFF else inv)


def lcg(r: int) -> int:
    return ((r * 0x41C64E6D + 0x3039) & 0xFFFFFFFFFFFFFFFF) >> 16


def header_block(format_time: int, flash_id: bytes = bytes(12)) -> bytearray:
    h = bytearray(b"\xff" * BLOCK)
    r = format_time
    serial = bytearray(12)
    for i in range(12):
        r = lcg(r)
        serial[i] = (flash_id[i] + r) & 0xFF
        r = lcg(r) & 0x7FFF
    h[0:12] = serial
    struct.pack_into(">QIIIHHH", h, 12, format_time, 0, 0, 0, 0, SIZE_MB, 0)
    struct.pack_into(">HH", h, 0x1FC, *checksums(bytes(h[0:0x1FC])))
    return h


def dir_block(entries: list[bytes], counter: int) -> bytearray:
    d = bytearray(b"\xff" * BLOCK)
    for i, e in enumerate(entries):
        d[i * DENTRY:(i + 1) * DENTRY] = e
    struct.pack_into(">h", d, 0x1FFA, counter)
    struct.pack_into(">HH", d, 0x1FFC, *checksums(bytes(d[0:0x1FFC])))
    return d


def bat_block(bmap: list[int], free: int, last: int, counter: int) -> bytearray:
    b = bytearray(BLOCK)
    struct.pack_into(">hHH", b, 4, counter, free, last)
    for i, v in enumerate(bmap):
        struct.pack_into(">H", b, 10 + 2 * i, v)
    struct.pack_into(">HH", b, 0, *checksums(bytes(b[4:])))
    return b


def build(gcis: list[bytes], format_time: int = 0) -> bytes:
    nblocks = SIZE_MB * MBIT_TO_BLOCKS
    card = bytearray(nblocks * BLOCK)
    card[0:BLOCK] = header_block(format_time)
    entries: list[bytes] = []
    bmap = [0] * (nblocks - FST_BLOCKS)
    free, last = nblocks - FST_BLOCKS, 4
    dir_counter = bat_counter = 0
    dirs = [dir_block([], 0), dir_block([], 0)]
    bats = [bat_block(bmap, free, last, 0), bat_block(bmap, free, last, 0)]
    active = 0
    for g in gcis:
        e = bytearray(g[:DENTRY])
        count = struct.unpack_from(">H", e, 0x38)[0]
        body = g[DENTRY:]
        if len(body) != count * BLOCK:
            raise ValueError(f"GCI body {len(body)} bytes, its entry says {count} blocks")
        if len(entries) >= DIRLEN or count > free:
            raise ValueError("card full")
        first = next(i for i in list(range(last + 1, nblocks)) + list(range(FST_BLOCKS, last + 1))
                     if bmap[i - FST_BLOCKS] == 0)
        struct.pack_into(">H", e, 0x36, first)
        e[0x35] = (e[0x35] + 1) & 0xFF  # copy counter, as ImportFile does
        entries.append(bytes(e))
        blk = first
        for i in range(count):
            card[blk * BLOCK:(blk + 1) * BLOCK] = body[i * BLOCK:(i + 1) * BLOCK]
            nxt = 0xFFFF if i == count - 1 else next(j for j in range(blk + 1, nblocks) if bmap[j - FST_BLOCKS] == 0)
            bmap[blk - FST_BLOCKS] = nxt
            last = blk
            blk = nxt
        free -= count
        dir_counter += 1
        bat_counter += 1
        active ^= 1
        dirs[active] = dir_block(entries, dir_counter)
        bats[active] = bat_block(bmap, free, last, bat_counter)
    card[BLOCK:2 * BLOCK], card[2 * BLOCK:3 * BLOCK] = dirs
    card[3 * BLOCK:4 * BLOCK], card[4 * BLOCK:5 * BLOCK] = bats
    return bytes(card)


def parse(card: bytes) -> dict:
    """Header, both directories and BATs with their checksum verdicts, the active pair's files."""
    if len(card) % BLOCK or len(card) < FST_BLOCKS * BLOCK:
        raise ValueError(f"{len(card)} bytes is not a raw card")
    blk = [card[i * BLOCK:(i + 1) * BLOCK] for i in range(FST_BLOCKS)]
    size_mb = struct.unpack_from(">H", blk[0], 0x22)[0]
    errors = []
    if checksums(blk[0][0:0x1FC]) != struct.unpack_from(">HH", blk[0], 0x1FC):
        errors.append("header checksum")
    if size_mb * MBIT_TO_BLOCKS * BLOCK != len(card):
        errors.append(f"header size {size_mb} Mbit vs file {len(card)} bytes")
    dirs, bats = [], []
    for i in (1, 2):
        ok = checksums(blk[i][0:0x1FFC]) == struct.unpack_from(">HH", blk[i], 0x1FFC)
        dirs.append({"ok": ok, "counter": struct.unpack_from(">h", blk[i], 0x1FFA)[0]})
    for i in (3, 4):
        ok = checksums(blk[i][4:]) == struct.unpack_from(">HH", blk[i], 0)
        c, free, last = struct.unpack_from(">hHH", blk[i], 4)
        bats.append({"ok": ok, "counter": c, "free": free, "last_allocated": last})
    for name, pair in (("directory", dirs), ("BAT", bats)):
        if not any(p["ok"] for p in pair):
            errors.append(f"{name}: both copies fail their checksum")
    ad = 0 if dirs[0]["counter"] >= dirs[1]["counter"] else 1
    ab = 0 if bats[0]["counter"] >= bats[1]["counter"] else 1
    d, b = blk[1 + ad], blk[3 + ab]
    files = []
    for i in range(DIRLEN):
        e = d[i * DENTRY:(i + 1) * DENTRY]
        if e[0:4] == b"\xff\xff\xff\xff":
            continue
        first, count = struct.unpack_from(">HH", e, 0x36)
        chain, blkno = [], first
        while blkno not in (0, 0xFFFF) and len(chain) <= count:
            chain.append(blkno)
            blkno = struct.unpack_from(">H", b, 10 + 2 * (blkno - FST_BLOCKS))[0] if blkno >= FST_BLOCKS else 0
        if len(chain) != count:
            errors.append(f"entry {i}: BAT chain {len(chain)} blocks, entry says {count}")
        files.append({"index": i, "gamecode": e[0:4].decode("latin-1"), "maker": e[4:6].decode("latin-1"),
                      "filename": e[8:0x28].split(b"\0")[0].decode("latin-1"),
                      "modified": struct.unpack_from(">I", e, 0x28)[0], "first_block": first, "blocks": count,
                      "copy_counter": e[0x35], "chain": chain})
    return {"bytes": len(card), "size_mb": size_mb, "format_time": struct.unpack_from(">Q", blk[0], 12)[0],
            "directory": dirs, "bat": bats, "active": {"directory": ad, "bat": ab}, "files": files,
            "errors": errors}


def extract(card: bytes, gamecode: str) -> bytes:
    """The save as a .gci (its directory entry + its blocks), as Dolphin's ExportFile writes it."""
    info = parse(card)
    f = next(x for x in info["files"] if x["gamecode"] == gamecode)
    d = card[BLOCK * (1 + info["active"]["directory"]):][:BLOCK]
    entry = d[f["index"] * DENTRY:(f["index"] + 1) * DENTRY]
    return entry + b"".join(card[n * BLOCK:(n + 1) * BLOCK] for n in f["chain"])


def sha1(b: bytes) -> str:
    return hashlib.sha1(b).hexdigest()


def corpus_card(force: bool = False) -> dict:
    """Build (or confirm) the corpus card from a save; returns its record."""
    out = repo.art("corpus", "card", "card.raw")
    rec_path = out.with_suffix(".json")
    src = ARCHIVE / USER_SAVE
    gci = src.read_bytes()  # read only: the archive is never written
    if hashlib.sha256(gci).hexdigest() != USER_SAVE_SHA256:
        raise SystemExit(f"{src}: SHA-256 differs from the archive's MANIFEST entry; refusing")
    card = build([gci])
    info = parse(card)
    if info["errors"] or [f["gamecode"] for f in info["files"]] != ["GCCE"]:
        raise SystemExit(f"built card fails its own check: {info['errors']}")
    # Round trip: the save comes back out byte for byte, apart from the two fields an import sets.
    back = bytearray(extract(card, "GCCE"))
    back[0x35] = gci[0x35]
    back[0x36:0x38] = gci[0x36:0x38]
    rec = {"card": str(out), "card_sha1": sha1(card), "source": str(src), "source_sha1": sha1(gci),
           "source_sha256": USER_SAVE_SHA256, "format_time": 0, "files": info["files"],
           "round_trip_equal": bytes(back) == gci}
    # Cross-check against the card the save came from (read only), when it is there.
    orig = ARCHIVE / USER_CARD
    if orig.exists():
        oc = orig.read_bytes()
        oi = parse(oc)
        og = bytearray(extract(oc, "GCCE"))
        rec["origin_card"] = {"path": str(orig), "errors": oi["errors"], "files": len(oi["files"]),
                              "save_equal_except_first_block": og[:0x36] + og[0x38:] == gci[:0x36] + gci[0x38:]}
    if not out.exists() or sha1(out.read_bytes()) != rec["card_sha1"] or force:
        out.write_bytes(card)
    rec_path.write_text(json.dumps(rec, indent=1), encoding="utf-8")
    return rec


def path() -> Path:
    """The corpus card, built on first use."""
    p = repo.art("corpus", "card", "card.raw")
    if not p.exists():
        corpus_card()
    return p


def main() -> int:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build")
    b.add_argument("out")
    b.add_argument("gci", nargs="+")
    b.add_argument("--format-time", type=int, default=0)
    s = sub.add_parser("ls")
    s.add_argument("card")
    s.add_argument("--json", action="store_true")
    x = sub.add_parser("extract")
    x.add_argument("card")
    x.add_argument("gamecode")
    x.add_argument("out")
    c = sub.add_parser("corpus")
    c.add_argument("--json")
    c.add_argument("--force", action="store_true")
    a = ap.parse_args()
    if a.cmd == "build":
        data = build([Path(g).read_bytes() for g in a.gci], a.format_time)
        Path(a.out).write_bytes(data)
        print(a.out, sha1(data))
        return 0
    if a.cmd == "ls":
        info = parse(Path(a.card).read_bytes())
        if a.json:
            print(json.dumps(info, indent=1))
        else:
            print(f"{info['bytes']} bytes, {info['size_mb']} Mbit, format time {info['format_time']}; "
                  f"dir {info['directory']}, bat {info['bat']}; errors {info['errors'] or 'none'}")
            for f in info["files"]:
                print(f"  {f['index']:3d} {f['gamecode']}{f['maker']} {f['blocks']:4d} blocks at {f['first_block']:4d} "
                      f"copy {f['copy_counter']} {f['filename']}")
        return 1 if info["errors"] else 0
    if a.cmd == "extract":
        Path(a.out).write_bytes(extract(Path(a.card).read_bytes(), a.gamecode))
        return 0
    rec = corpus_card(a.force)
    text = json.dumps(rec, indent=1)
    if a.json:
        Path(a.json).write_text(text, encoding="utf-8")
    print(text)
    return 0 if rec["round_trip_equal"] else 1


if __name__ == "__main__":
    sys.exit(main())
