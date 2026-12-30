"""the minigame images the USA game boots, and how each differs from mgr00.bin.

    uv run python -I tools/p4/mgr_variants.py [--json OUT]     (FFCC_ISO exported, or the images cached)

The disc holds dvd/minigame/mgr/mgr00-08.bin and mgrsp00-08.bin (the game names them in
src/p_minigame.cpp: mgr%02d by the scripts' manager index, mgrsp%02d for a player in sp mode). The
decomp has the source of mgr00.bin only; FFCC-Decomp's gba/README calls the others the same program
with other data. Measured here, per image against mgr00.bin:
- its .text is mgr00's word for word but for literal-pool words that are addresses (the data moved:
  courses, parameters, graphics and songs of other sizes), and in mgr03-05 three words 3 -> 4 (m4a's
  gNumMusicPlayers, an absolute symbol: those three have a fourth music player);
- so every data symbol the code refers to has, in each image, the address its literal says.

The native build (tools/p4/gba_build.py) compiles mgr00's code once, and for each image the runtime
copies, at load, the bytes of every such data symbol of the image-dependent units from the image (in
EWRAM, where the load put it) into the module's object of that name (its "slot", sized for the largest
image), and sets m4a's player count. Pointers inside those bytes stay GBA addresses into the image in
EWRAM, as the client's assets' do. No game data: the tables hold addresses and sizes only.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import repo  # noqa: E402

TEXT_END = 0x0200EC98            # mgr00's .text end (splits.txt: the last .text unit)
BASE = 0x02000000
# the units whose data differ between the images (measured: scratch analysis) and
# whose symbols the code refers to: copied per image (gMPlayTable stays native: it points at the
# native music players)
UNITS = ["param", "course", "config", "sound_data", "sound_assets", "menu_gfx", "obj_gfx", "field_gfx", "font_gfx"]
KEEP_NATIVE = {"gMPlayTable"}
NUM_PLAYERS_WORDS = 3            # the .text words that hold gNumMusicPlayers


def names() -> list[str]:
    return [f"mgr{i:02d}.bin" for i in range(9)] + [f"mgrsp{i:02d}.bin" for i in range(9)]


def image(name: str) -> bytes:
    """A minigame image from the disc (cached in <artifacts>/disc/gba, as datascan keeps it)."""
    cache = repo.art("disc", "gba", name)
    if cache.is_file():
        return cache.read_bytes()
    import disccheck
    import disc
    d = disc.Disc(str(disccheck.require()))
    data = next(d.rd(o, s) for p, o, s in d.files() if p == f"dvd/minigame/mgr/{name}")
    cache.write_bytes(data)
    return data


def config(rel: str) -> str:
    import gba_build
    return gba_build.pinned_text(f"gba/config/GCCE01/mgr/{rel}")


def symbols() -> list[tuple[int, str, str]]:
    out = []
    for line in config("symbols.txt").splitlines():
        m = re.match(r"(\S+) = (\.\w+):0x([0-9A-Fa-f]+);", line)
        if m:
            out.append((int(m.group(3), 16), m.group(1), m.group(2)))
    return sorted(out)


def unit_ranges() -> dict[str, list[tuple[str, int, int]]]:
    """splits.txt's sections per unit (a unit named twice, as sound_data's .rodata and .data, keeps both)"""
    units: dict[str, list[tuple[str, int, int]]] = {}
    cur = None
    for line in config("splits.txt").splitlines():
        if line and not line[0].isspace() and line.rstrip().endswith(":"):
            cur = line.strip()[:-1]
            units.setdefault(cur, [])
            continue
        m = re.match(r"\s+(\.\w+)\s+start:0x([0-9A-Fa-f]+)\s+end:0x([0-9A-Fa-f]+)", line)
        if m and cur:
            units[cur].append((m.group(1), int(m.group(2), 16), int(m.group(3), 16)))
    return units


def digest(img: bytes) -> int:
    import gba_build
    return gba_build.image_digest(img)


def analyze() -> dict:
    syms = symbols()
    count: dict[str, int] = {}
    for _, n, _ in syms:
        count[n] = count.get(n, 0) + 1
    # unique names only (symbols.txt repeats file-local ones: C0, thenan.3, ...)
    data_syms = [(a, n, s) for a, n, s in syms if s in (".rodata", ".data", ".bss") and a >= TEXT_END and count[n] == 1]
    by_start = {a: (a, n, s) for a, n, s in data_syms}
    starts = [a for a, _, _ in data_syms]
    splits = unit_ranges()
    in_units = []
    for u in UNITS:
        for sec, s, e in splits[u]:
            if sec == ".rodata":
                in_units.append((s, e, u))

    def sym_at(x: int):
        import bisect
        k = bisect.bisect_right(starts, x) - 1
        return data_syms[k] if k >= 0 else None

    base = image("mgr00.bin")
    lit = [(k, struct.unpack_from("<I", base, k)[0]) for k in range(0, TEXT_END - BASE, 4)]
    out: dict = {"variants": {}, "slots": {}, "problems": []}
    for name in names():
        img = image(name)
        moved: dict[str, int] = {}
        nonptr = 0
        for k, x in lit:
            y = struct.unpack_from("<I", img, k)[0]
            if not (TEXT_END <= x < BASE + len(base)) and not (0x03000000 <= x < 0x03008000):
                if x != y:
                    nonptr += 1
                continue
            s = by_start.get(x)   # a literal of a symbol's start (an inside one says nothing of a moved size)
            if not s:
                continue
            v = y
            if moved.setdefault(s[1], v) != v:
                out["problems"].append(f"{name}: {s[1]} at two addresses")
        players = 4 if nonptr == NUM_PLAYERS_WORDS else 3
        if nonptr not in (0, NUM_PLAYERS_WORDS):
            out["problems"].append(f"{name}: {nonptr} non-address .text words differ")
        by_code = set(moved)   # the code refers to these: the ones copied
        import bisect
        # more symbols placed by the pointers inside placed ones (gSongTable's entries name the song
        # headers, the next of them its end): an object's word that held symbol T's start in mgr00
        # holds T's address in the image, within the object's mgr00 extent and below the next placed
        # address; repeated until nothing new
        all_starts = sorted({a for a, _, s in syms if a >= TEXT_END})
        while True:
            known = sorted(set(moved.values()))
            new = 0
            for n, v in list(moved.items()):
                a = next((x for x, nn, _ in data_syms if nn == n), None)
                if a is None or not (BASE <= v < BASE + len(img)):
                    continue
                k0 = bisect.bisect_right(all_starts, a)
                e0 = (all_starts[k0] if k0 < len(all_starts) else BASE + len(base)) - a
                k1 = bisect.bisect_right(known, v)
                e1 = (known[k1] if k1 < len(known) else BASE + len(img)) - v
                for off in range(0, min(e0, e1) - 3, 4):
                    if a % 4 or (a + off) - BASE + 4 > len(base) or (v + off) - BASE + 4 > len(img):
                        break
                    x = struct.unpack_from("<I", base, a + off - BASE)[0]
                    t = by_start.get(x)
                    if not t or t[1] in moved:
                        continue
                    y = struct.unpack_from("<I", img, v + off - BASE)[0]
                    if BASE <= y < BASE + len(img) or 0x03000000 <= y < 0x03008000:
                        moved[t[1]] = y
                        new += 1
            if not new:
                break
        known = sorted(set(moved.values()))
        syms_v = {}
        for a, n, s in data_syms:
            if n in KEEP_NATIVE or n not in by_code or s != ".rodata":
                continue
            if not any(us <= a < ue for us, ue, _ in in_units):
                continue
            v = moved[n]
            k = bisect.bisect_right(known, v)
            nxt = known[k] if k < len(known) else BASE + len(img)
            syms_v[n] = (v, min(nxt, BASE + len(img)) - v)
        out["variants"][name] = {"sha1": hashlib.sha1(img).hexdigest(), "bytes": len(img), "digest": f"{digest(img):016X}",
                                 "players": players, "symbols": syms_v,
                                 # the RAM objects (.data/.bss) the image's code places: where they are
                                 # in this image (gba_to_native's table per image)
                                 "ram": {n: moved[n] for a, n, s in data_syms if s in (".data", ".bss") and n in moved}}
        for n, (_, size) in syms_v.items():
            out["slots"][n] = max(out["slots"].get(n, 0), size)
    # every image must name the same symbols (the same code)
    sets = {name: set(v["symbols"]) for name, v in out["variants"].items()}
    ref = sets["mgr00.bin"]
    for name, s in sets.items():
        if s != ref:
            out["problems"].append(f"{name}: copies {sorted(s ^ ref)[:6]} unlike mgr00")
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--json")
    a = ap.parse_args()
    r = analyze()
    print(json.dumps({"problems": r["problems"], "slots": len(r["slots"]),
                      "variants": {k: {"players": v["players"], "copies": len(v["symbols"])} for k, v in r["variants"].items()}},
                     indent=1))
    if a.json:
        Path(a.json).write_text(json.dumps(r, indent=1), encoding="utf-8")
    return 0 if not r["problems"] else 1


if __name__ == "__main__":
    sys.exit(main())
