"""No game data in git: scan what git tracks for sizes, extensions and the disc's content.

    python -I tools/datascan.py              the index (every tracked file, as it would be committed)
    python -I tools/datascan.py --history    every blob reachable from any ref (a deleted DOL still counts)
    python -I tools/datascan.py --json       machine-readable result (the P0 checker reads it)
    python -I tools/datascan.py --tree DIR   every file under DIR on disk instead (e.g. the pinned decomp)
    python -I tools/datascan.py --selftest   the disc checks' planted controls, one line each, then the scan
    python -I tools/datascan.py --no-cache   vet every blob again (ignore the pass cache, check 5)
    python -I tools/datascan.py --rebuild-index   rebuild the disc index (needs FFCC_ISO)

Run it before a commit (it is S1 of `tools/phase.py 0`, part of N1 of `tools/phase.py 1`). Exit 0
when clean, 1 with every hit listed. Checks per file :


1. size over 1 MiB (1,048,576 bytes);
2. a disc, image, executable, save or movie extension (EXTENSIONS below);
3. any 256-byte window of the retail main.dol (2,227,488 bytes, SHA-1 ba57add3…, taken from
   the verified disc by `disc.py dol` into <artifacts>/disc/). Method: every 128-byte window of the
   DOL, at every offset, goes into a hash set (~2.2 M hashes); each file is probed at a 32-byte
   stride, so any shared 256-byte run puts at least four aligned 128-byte probes inside it; a probe
   that hits is confirmed byte for byte by extending the match both ways to 256 bytes. Runs with a
   period of 8 bytes or less (zero fill, repeated words) are excluded: they are not the game's
   content, and a test file with 256 zero bytes is not a DOL leak;
4. the same window search over each text file's source literals: hex,
   decimal and float literals packed at their written width, string and char literals as their
   bytes; the streams are described at `literal_streams` below. Both searches run their own
   negative controls first (`selftest`, `literal_selftest`): a control that fails is a hit.
   The pinned GBA BIOS (whole file by SHA-1; its windows when present in artifacts) everywhere,
   and the disc's 19 GBA images (raw and as literals) in game/gba/.
5. any 256-byte window of any file on the disc (the FST's 8,371 files, 1,327,365,043 bytes), and
   any file equal to one (SHA-1). The index (`DiscIndex`; built once from the verified disc by
   `disccheck.require()`, cached in <artifacts>/cache/datascan-disc-v<DISC_VERSION>-<disc SHA-1>/,
   118 MB) holds each disc file's 128-byte blocks at stride 128 from its start, so any shared
   256-byte run holds a whole one: 10,154,564 blocks (211,993 periodic ones left out), 9,599,231
   kept after MAX_OCC; built in 27 s with the disc in the OS cache (reading it cold: ~60 s).
   Each tracked file is probed at every offset; a candidate block is extended byte for byte against
   the disc to 256 bytes (without the disc: two consecutive blocks by key, else an "unconfirmed" hit,
   the safe side). The probe costs ~0.4 us a byte, so blobs already vetted against this index are
   remembered by blob SHA-1 (`passed-v<SCAN_VERSION>.txt` beside it, written only by a run whose
   controls passed) and new ones over 2 MiB go to 8 worker processes. Measured 2026-12-01 on the
   tree (1,692 files, 15.2 MB): +0.4 s when vetted (5.8 s in all, as before), +1.5 s vetting all
   (7.3 s; ~7 s more in one process); --history (3,419 blobs, 57.7 MB) 19.8 s;
6. paths of mod folders: `mods/` at the top, a path ending in a disc path (`<mod>/dvd/cft/x.cfd`);
   every disc extension but .txt (DISC_EXTENSIONS) and the dump formats (.cfa, .cfdt);
7. text dumps of game data (text files): the header line ("; ffcc-pc P7 ... game data, never
   commit"), CFA_MIN or more lines in cfa.py / cfd.py's line forms, or the game's own text: the
   56,352 strings of the .cfd MES/TABL and .cft STR chunks as 5-word shingles, refused from
   TEXT_FULL_MIN whole strings or TEXT_ANY_MIN partial ones. The tree's most on 2026-12-01: 0 cfa
   lines (one file had 14 before the instruction form was tightened), 1 whole string and 11 partial
   (quotes the menus it drives); the 44 .cfdt dumps: 23-8,418 lines,
   4-700 whole strings; its 132 .cfa: 30,618-66,626 lines;
8. the disc checks' planted controls (`disc_selftest`, every run, in memory, no disc needed: the
   material is stored with the index): a copy of a disc file, 256 disc bytes inside binary and text
   noise found where planted and 255 not, 4 dialogue strings as prose and escaped (3 pass), a cfa
   and a cfdt dump (15 lines pass), the header, the path rules, every disc extension covered.
"""
from __future__ import annotations

import bisect
import json
import math
import re
import struct
import subprocess
import sys
import time
import zlib
from itertools import compress
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # tools/ (python -I leaves it off sys.path)
import repo  # noqa: E402

MAX_BYTES = 1 << 20
WINDOW = 256
BLOCK = 128          # indexed DOL window
STRIDE = 32          # file probe stride; BLOCK + 4 * STRIDE <= WINDOW gives >= 4 probes per window
PERIOD = 8
EXTENSIONS = {
    # disc images and containers
    "iso", "gcm", "rvz", "ciso", "gcz", "wia", "wbfs", "tgc", "nkit", "dec",
    # executables and link maps taken from the disc
    "dol", "rel", "map", "elf",
    # GBA images, memory cards, saves, savestates, movies
    "gba", "gci", "gcs", "sav", "raw", "mcd", "dtm", "sgm", "s01", "s02", "s03", "s04", "s05",
    "s06", "s07", "s08", "s09", "s10",
    # BIOS dumps and the archives game data arrives in (the GBA BIOS, 2026-12-01)
    "bin", "zip", "7z", "rar",
}


def git(*args: str, input: bytes | None = None) -> bytes:
    return subprocess.run(["git", *args], cwd=repo.ROOT, input=input, capture_output=True, check=True).stdout


def tracked(history: bool) -> list[tuple[str, str]]:
    """(blob sha, path) for each file in the index, or each blob reachable from any ref."""
    if not history:
        out = []
        for rec in git("ls-files", "-s", "-z").split(b"\0"):
            if rec:
                meta, path = rec.split(b"\t", 1)
                mode, sha, _stage = meta.split()
                if mode != b"160000":          # submodules are commits, not files
                    out.append((sha.decode(), path.decode("utf-8", "replace")))
        return out
    seen, out = set(), []
    for line in git("rev-list", "--objects", "--all").decode("utf-8", "replace").splitlines():
        sha, _, path = line.partition(" ")
        if path and sha not in seen:
            seen.add(sha)
            out.append((sha, path))
    kinds = git("cat-file", "--batch-check=%(objectname) %(objecttype)",
                input="\n".join(s for s, _ in out).encode()).decode().split("\n")
    blobs = {k.split()[0] for k in kinds if k.endswith(" blob")}
    return [(s, p) for s, p in out if s in blobs]


def blobs(shas: list[str]):
    """Yield the content of each blob, in order (one `git cat-file --batch`)."""
    import threading
    p = subprocess.Popen(["git", "cat-file", "--batch"], cwd=repo.ROOT, stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE)

    def feed() -> None:
        # from a thread: with ~1,000 blobs git blocks on its full stdout pipe while the list is
        # still being written (a deadlock measured on game/'s 1,069 files)
        p.stdin.write(("\n".join(shas) + "\n").encode())
        p.stdin.close()
    threading.Thread(target=feed, daemon=True).start()
    for _ in shas:
        header = p.stdout.readline().split()
        size = int(header[2])
        data = p.stdout.read(size)
        p.stdout.read(1)
        yield data
    p.wait()


def periodic(b: bytes) -> bool:
    return b == (b[:PERIOD] * (len(b) // PERIOD + 1))[:len(b)]


class DolIndex:
    def __init__(self, dol: bytes):
        self.dol = dol
        m = memoryview(dol)
        self.hashes = {hash(m[i:i + BLOCK]) for i in range(len(dol) - BLOCK + 1)}

    def find(self, data: bytes) -> tuple[int, int] | None:
        """(file offset, dol offset) of the first non-periodic 256-byte run shared with the DOL."""
        m, dol = memoryview(data), self.dol
        for q in range(0, len(data) - BLOCK + 1, STRIDE):
            if hash(m[q:q + BLOCK]) not in self.hashes:
                continue
            blk = data[q:q + BLOCK]
            if periodic(blk):
                continue
            o = dol.find(blk)
            tries = 0
            while o >= 0 and tries < 64:
                back = 0
                while back < WINDOW and q - back > 0 and o - back > 0 and data[q - back - 1] == dol[o - back - 1]:
                    back += 1
                fwd = 0
                while back + BLOCK + fwd < WINDOW and q + BLOCK + fwd < len(data) and \
                        o + BLOCK + fwd < len(dol) and data[q + BLOCK + fwd] == dol[o + BLOCK + fwd]:
                    fwd += 1
                if back + BLOCK + fwd >= WINDOW:
                    start = q - back
                    run = data[start:start + max(WINDOW, back + BLOCK + fwd)]
                    if not periodic(run[:WINDOW]):
                        return start, o - back
                o = dol.find(blk, o + 1)
                tries += 1
        return None


def selftest(index: DolIndex, seed: int = 1) -> list[str]:
    """Negative controls, in memory only: 256 DOL bytes at odd offsets inside noise must be found
    (at the right place), 255 must not, and a 4 KiB zero run must not. Returns the failures."""
    import random
    rng = random.Random(seed)
    dol, bad = index.dol, []
    for _ in range(8):
        o = rng.randrange(0, len(dol) - WINDOW)
        while periodic(dol[o:o + WINDOW]):
            o = rng.randrange(0, len(dol) - WINDOW)
        pre = rng.randrange(0, 97)
        for n, want in ((WINDOW, True), (WINDOW - 1, False)):
            # the noise next to the slice differs from the DOL's neighbours, so the run is exactly n
            before = bytes([dol[o - 1] ^ 0xFF]) if o else b""
            after = bytes([dol[o + n] ^ 0xFF]) if o + n < len(dol) else b""
            blob = rng.randbytes(pre) + before + dol[o:o + n] + after + rng.randbytes(61)
            pre_n = pre + len(before)
            got = index.find(blob)
            if want and (got is None or got[0] != pre_n or dol[got[1]:got[1] + WINDOW] != blob[got[0]:got[0] + WINDOW]):
                bad.append(f"256 DOL bytes from {o:#x} at file offset {pre} not found (got {got})")
            if not want and got is not None:
                bad.append(f"255 DOL bytes from {o:#x} reported as a 256-byte window at {got}")
    if index.find(bytes(4096)) is not None:
        bad.append("a zero run was reported (periodic runs are excluded)")
    return bad


# --- source literals ---------------------------------------------------------------
# A byte-window scan can't see data written as source text: the decomp embeds main.dol as
# `0x46, 0x4F, ...` tables. Each text file is decoded into literal streams, and each stream is
# searched with the same DolIndex:
#   hex    every hex integer literal in file order at its written width (0xNN 1 byte, 0xNNNN 2,
#          0xNNNNNNNN 4, 16 digits 8; odd widths round up; big-endian), comments included;
#   runs   runs of numeric literals separated only by `,{}`, whitespace and comments, concatenated
#          in file order: hex at its written width, decimals at the narrowest of 1/2/4/8 bytes
#          that holds every decimal in the run (so a byte array written in decimal packs as bytes),
#          floats as float32;
#   f32 / f64   every floating literal in file order as a big-endian float / double;
#   str / str0 / str4   string tables (STR_TABLE_MIN or more string literals separated only by
#          `,{}`, whitespace and comments; escapes decoded; adjacent literals merged) concatenated in
#          file order bare, each NUL-terminated, and NUL-terminated padded to 4 bytes (the
#          compilers' layouts), plus any single string of 256 bytes or more. Strings scattered
#          through code (format strings, file names) are not chained: the compiler pools a unit's
#          strings contiguously in .data, so chaining every string flags decompiled code, not data
#          (measured on the pinned decomp's 1,014 src/include files, 2026-11-26: 29 files with a
#          string-stream hit when chained, OSReport formats and the like, 10 with tables only);
#   chr    char literals in file order (multi-char constants big-endian).
# Text = a file with no NUL byte. A literal stream that equals 256 bytes of main.dol is a hit.
_NUM = re.compile(
    rb"(?<![\w.])(-\s*)?(?:"
    rb"(?P<f>(?:\d+\.\d*|\.\d+)(?:[eE][-+]?\d+)?[fFlL]?|\d+[eE][-+]?\d+[fFlL]?)"
    rb"|0[xX](?P<h>[0-9A-Fa-f]+)[uUlL]*"
    rb"|(?P<d>\d+)[uUlL]*)(?![\w.])")
STR_TABLE_MIN = 2
_GAP = re.compile(rb"(?:[\s,{}]|//[^\n]*|/\*(?:[^*]|\*(?!/))*\*/)*")
_WS = re.compile(rb"(?:\s|//[^\n]*|/\*(?:[^*]|\*(?!/))*\*/)*")      # between adjacent string literals
_STR = re.compile(
    rb"//[^\n]*|/\*(?:[^*]|\*(?!/))*\*/"
    rb"|(?:u8|[LuU])?\"(?P<s>(?:[^\"\\\n]|\\.)*)\""
    rb"|(?:[LuU])?'(?P<c>(?:[^'\\\n]|\\.){1,8})'", re.S)
_ESC = re.compile(rb"\\(?:x([0-9A-Fa-f]+)|([0-7]{1,3})|u([0-9A-Fa-f]{4})|U([0-9A-Fa-f]{8})|(.))", re.S)
_SIMPLE = {b"n": 10, b"t": 9, b"r": 13, b"0": 0, b"a": 7, b"b": 8, b"f": 12, b"v": 11, b"e": 27}


def _unescape(body: bytes) -> bytes:
    if b"\\" not in body:
        return body
    out, pos = bytearray(), 0
    for m in _ESC.finditer(body):
        out += body[pos:m.start()]
        pos = m.end()
        x, o, u, U, ch = m.groups()
        if x is not None:
            out.append(int(x, 16) & 0xFF)          # C's hex escape is greedy; the char keeps the low byte
        elif o is not None:
            out.append(int(o, 8) & 0xFF)
        elif u is not None or U is not None:
            out += chr(int(u or U, 16)).encode("utf-8", "replace")
        else:
            out.append(_SIMPLE.get(ch, ch[0]))
    out += body[pos:]
    return bytes(out)


def _int_bytes(v: int, width: int) -> bytes:
    return (v & ((1 << (8 * width)) - 1)).to_bytes(width, "big")


def _dec_width(vals: list[int]) -> int:
    lo, hi = min(vals), max(vals)
    for w in (1, 2, 4):
        if lo >= -(1 << (8 * w - 1)) and hi < (1 << (8 * w)):
            return w
    return 8


def literal_streams(data: bytes) -> dict[str, tuple[bytes, list[int], list[int]]]:
    """name -> (stream, stream offsets, file offsets): each literal's place in both, for line numbers."""
    streams: dict[str, tuple[bytearray, list[int], list[int]]] = {
        k: (bytearray(), [], []) for k in ("hex", "runs", "f32", "f64", "str", "str0", "str4", "chr")}

    def put(name: str, b: bytes, at: int) -> None:
        s, so, fo = streams[name]
        so.append(len(s))
        fo.append(at)
        s += b

    run: list[tuple[str, bytes | int, int]] = []

    def flush() -> None:
        decs = [v for k, v, _ in run if k == "d"]
        w = _dec_width(decs) if decs else 0
        for k, v, at in run:
            put("runs", _int_bytes(v, w) if k == "d" else v, at)
        run.clear()

    prev_end = -1
    for m in _NUM.finditer(data):
        neg = m.group(1) is not None
        if prev_end >= 0 and _GAP.fullmatch(data, prev_end, m.start()) is None:
            flush()
        prev_end = m.end()
        at = m.start()
        if m.group("h") is not None:
            h = m.group("h")
            n = len(h)
            if n > 16:
                continue
            w = 1 if n <= 2 else 2 if n <= 4 else 4 if n <= 8 else 8
            v = int(h, 16)
            b = _int_bytes(-v if neg else v, w)
            put("hex", b, at)
            run.append(("h", b, at))
        elif m.group("d") is not None:
            v = int(m.group("d"))
            run.append(("d", -v if neg else v, at))
        else:
            txt = m.group("f").rstrip(b"fFlL")
            try:
                v = float(txt) * (-1 if neg else 1)
                b32 = struct.pack(">f", v)
            except (ValueError, OverflowError):
                continue
            put("f32", b32, at)
            put("f64", struct.pack(">d", v), at)
            run.append(("f", b32, at))
    flush()
    s_end, merged, s_at = -1, None, 0
    pieces: list[list] = []          # [bytes, start, end] per string (adjacent literals merged)
    for m in _STR.finditer(data):
        if m.group("s") is not None:
            body = _unescape(m.group("s"))
            if merged is not None and _WS.fullmatch(data, s_end, m.start()) is not None:
                merged += body
            else:
                if merged is not None:
                    pieces.append([bytes(merged), s_at, s_end])
                merged, s_at = bytearray(body), m.start()
            s_end = m.end()
        elif m.group("c") is not None:
            v = _unescape(m.group("c"))
            put("chr", v, m.start())
    if merged is not None:
        pieces.append([bytes(merged), s_at, s_end])
    # tables: runs of strings separated only by `,{}`, whitespace and comments; a string alone in
    # code counts only when it holds a whole window by itself (see STR_TABLE_MIN)
    runs, cur = [], []
    for p in pieces:
        if cur and _GAP.fullmatch(data, cur[-1][2], p[1]) is None:
            runs.append(cur)
            cur = []
        cur.append(p)
    if cur:
        runs.append(cur)
    for r in runs:
        if len(r) < STR_TABLE_MIN:
            r = [p for p in r if len(p[0]) >= WINDOW]
        for body, at, _end in r:
            put("str", body, at)
            put("str0", body + b"\0", at)
            put("str4", body + b"\0" * (4 - len(body) % 4), at)     # NUL, then up to a 4-byte boundary
    return {k: (bytes(s), so, fo) for k, (s, so, fo) in streams.items()}


def literal_find(index: DolIndex, data: bytes) -> list[tuple[str, int, int]]:
    """(stream, file offset of the literal starting the window, dol offset) for each stream that hits."""
    out = []
    for name, (s, so, fo) in literal_streams(data).items():
        if len(s) < WINDOW:
            continue
        got = index.find(s)
        if got:
            i = max(0, bisect.bisect_right(so, got[0]) - 1)
            out.append((name, fo[i] if fo else 0, got[1]))
    return out


def is_text(data: bytes) -> bool:
    return b"\0" not in data


def literal_hits(index: DolIndex, path: str, data: bytes) -> list[str]:
    hits = []
    for name, at, o in literal_find(index, data):
        line = data.count(b"\n", 0, at) + 1
        hits.append(f"{path}: {name} literals from line {line} equal 256 bytes of main.dol at {o:#x}")
    return hits


def literal_selftest(index: DolIndex, seed: int = 2) -> list[str]:
    """The literal scan's negative controls, in memory: one non-periodic 256-byte DOL window written
    as hex bytes, hex words, a decimal byte array, a string literal (octal escapes, split across
    adjacent literals) and floats must each be found; random arrays, a random string and 255
    DOL bytes written as hex must not. Returns the failures."""
    import random
    rng = random.Random(seed)
    dol, bad = index.dol, []
    o = rng.randrange(0, len(dol) - WINDOW) & ~3
    while periodic(dol[o:o + WINDOW]):
        o = rng.randrange(0, len(dol) - WINDOW) & ~3
    win = dol[o:o + WINDOW]

    def arr(items: list[str], per: int) -> bytes:
        lines = [", ".join(items[i:i + per]) + ", // row" for i in range(0, len(items), per)]
        return ("static const unsigned char t[] = {\n    " + "\n    ".join(lines) + "\n};\n").encode()

    def cstr(b: bytes) -> bytes:
        def esc(c: int) -> str:
            ch = chr(c)
            return ch if 32 <= c < 127 and ch not in "\\\"?" else f"\\{c:03o}"
        parts = ["\"" + "".join(esc(c) for c in b[i:i + 40]) + "\"" for i in range(0, len(b), 40)]
        return ("const char s[] =\n    " + "\n    ".join(parts) + ";\n").encode()

    def floats(b: bytes) -> bytes:
        vals = struct.unpack(f">{len(b) // 4}f", b)
        return arr([repr(v) + "f" for v in vals], 4)

    words = [f"0x{int.from_bytes(win[i:i + 4], 'big'):08X}" for i in range(0, WINDOW, 4)]
    want = {
        "hex bytes": arr([f"0x{c:02X}" for c in win], 16),
        "hex words": arr(words, 8),
        "decimal bytes": arr([str(c) for c in win], 16),
        "string": cstr(win),
    }
    if all(math.isfinite(v) for v in struct.unpack(f">{WINDOW // 4}f", win)):   # repr round-trips
        want["floats"] = floats(win)
    for what, text in want.items():
        if not literal_find(index, b"int pre = 3;\n" + text + b"int post = 4;\n"):
            bad.append(f"a 256-byte main.dol window from {o:#x} written as {what} literals was not found")
    rnd = rng.randbytes(4096)
    # 255 DOL bytes between noise bytes that differ from the DOL's neighbours: the run is exactly 255
    short = rng.randbytes(40) + bytes([dol[o - 1] ^ 0xFF]) + win[:255] + bytes([dol[o + 255] ^ 0xFF]) + \
        rng.randbytes(40)
    for what, text in {"a random hex array": arr([f"0x{c:02X}" for c in rnd], 16),
                       "a random decimal array": arr([str(c) for c in rnd], 16),
                       "a random string": cstr(rnd),
                       "255 DOL bytes as hex": arr([f"0x{c:02X}" for c in short], 16),
                       "255 DOL bytes as a string": cstr(short)}.items():
        got = literal_find(index, text)
        if got:
            bad.append(f"{what} was reported as main.dol: {got}")
    return bad





def gba_reference() -> tuple[bytes, list[tuple[int, str]]] | None:
    """The disc's GBA images (the decomp's GBA sources vendored in game/gba must not carry them):
    dvd/gba/*.bin and dvd/minigame/mgr/*.bin, concatenated with a 512-byte non-periodic separator so
    no window spans two images; (blob, [(start, name)]). Cached in <artifacts>/disc/gba/ (extracted
    from the verified disc once); None when neither the cache nor the disc is available."""
    import hashlib
    cache = repo.art("disc", "gba", "x").parent
    names = sorted(p for p in cache.glob("*.bin"))
    if not names:
        try:
            import disc
            import disccheck
            d = disc.Disc(str(disccheck.require()))
        except SystemExit:
            return None
        for path, off, size in d.files():
            if (path.startswith("dvd/gba/") or path.startswith("dvd/minigame/mgr/")) and path.endswith(".bin"):
                (cache / path.rsplit("/", 1)[1]).write_bytes(d.rd(off, size))
        names = sorted(p for p in cache.glob("*.bin"))
    sep = b"".join(hashlib.sha256(b"ffcc-pc datascan separator %d" % i).digest() for i in range(16))
    blob, starts = bytearray(), []
    for p in names:
        starts.append((len(blob), p.name))
        blob += p.read_bytes() + sep
    return bytes(blob), starts


def gba_where(starts: list[tuple[int, str]], o: int) -> str:
    i = max(0, bisect.bisect_right([s for s, _ in starts], o) - 1)
    return f"{starts[i][1]} at {o - starts[i][0]:#x}"


# --- every disc file (the gap, 2026-12-01) ------------------------------------------------
# The checks above see main.dol, the GBA images and the BIOS; a mod folder of replaced disc files
# (.cft, .cfd, models, textures, sounds) and text dumps of game data (the cfa.py / cfd.py) passed
# them. The disc index below covers every file in the disc's FST.
DISC_VERSION = 1     # the index's format and parameters: a change builds a new index
SCAN_VERSION = 1     # the per-blob checks against it and their thresholds: a change starts a new pass cache
DBLOCK = 128         # disc blocks: at stride DBLOCK from each disc file's start, so any 256-byte run holds one
MAX_OCC = 8          # places kept per distinct block (a block repeated more often is looked up at its first 8)
_CTRL = rb"\x00-\x08\x0b\x0c\x0e-\x1f\x7f"
_HAS_CTRL = re.compile(rb"[" + _CTRL + rb"]")
_CLEAN_RUN = re.compile(rb"[^" + _CTRL + rb"]{%d,}" % DBLOCK)
_CONTAINERS = {b"CFLT", b"CLAS", b"FUNC", b"BLCK", b"CFLD"}     # chunk containers (src/chunkfile.cpp)
_TEXT_TAGS = {b"MES ", b"TABL", b"STR "}                          # .cfd messages/tables, .cft strings
# the disc's file extensions (8,371 files, measured 2026-12-01) but txt, and the text dumps
# (tools/p7/cfa.py writes .cfa, tools/p7/cfd.py .cfdt)
DISC_EXTENSIONS = {
    "mrg", "thp", "mtx", "wd", "mpl", "cha", "str", "dbg", "cft", "tex", "pdt", "mws", "mid", "otm",
    "chm", "ptx", "nrm", "map", "bin", "pri", "cfd", "tm2", "fnt", "pmd", "pan", "bgm", "cmd", "sep",
    "mcd", "1", "chd", "wi", "cha_old", "seb", "spt", "dat", "bnr", "pit", "lnb", "lgt", "sub", "dyn",
    "tam", "lin"}
DUMP_EXTENSIONS = {"cfa", "cfdt"}
# text dumps: the header line, cfa/cfdt-form lines, and the game's own sentences (word shingles)
_DUMP_HEAD = re.compile(rb"(?m)^; ffcc-pc P7 [^\n]*game data, never commit")
_CFA_MNEMONICS = (b"load|addr|sysref|pushi|pushf|pushs|objcall|jmp|jz|jnz|call|new|pop|st|stadd|stsub|stf|"
                  b"stfadd|stfsub|setsys|setsysadd|setsyssub|setsysf|setsysfadd|setsysfsub|add|sub|mul|div|"
                  b"mod|or|and|neg|shr|shl|not|xor|bnot|fadd|fsub|fmul|fdiv|fmod|fneg|eq|ne|lt|le|gt|ge|feq|"
                  b"fne|flt|fle|fgt|fge|retobj|dup|ret|f2i|i2f|push0|op[0-9A-F]{2}")
_CFA_LINE = re.compile(
    rb"(?m)^(?:[ \t]*\.(?:chunk|strs|vals|vtbl|words|raw|data) \"[^\"\n]{1,16}\" -?\d+ -?\d+"     # directives
    rb"|[ \t]*\.code -?\d+ -?\d+\r?$|[ \t]*\.dbgcode \d+ \d+ \d+|\.file dbg \""
    rb"|  (?:L[0-9A-F]{4}: | {7})(?:" + _CFA_MNEMONICS + rb")(?: [-\w.=+]+){0,2}"                # instructions
    rb"(?: @\d+,\d+,\d+,\d+)?(?: ; [^\n]*)?\r?$"
    rb"|  L[0-9A-F]{4}:\r?$"                                                                       # end labels
    rb"|[ \t]+(?:s|tail) \"[^\n]*\"\r?$"                                                           # string entries
    rb"|[ \t]+v -?\d+ 0x[0-9a-f]{2} -?\d+"                                                         # variable records
    rb"|[ \t]+r \d+ [A-Za-z]\w*=-?\d"                                                              # cfdt table rows
    rb"|[ \t]+w \d+(?: \d+)*\r?$)")                                                                # cfdt word rows
CFA_MIN = 16         # cfa/cfdt-form lines that make a file a dump (the tree's most: 0, 2026-12-01)
SHINGLE = 5          # words per shingle of the game's text
TEXT_FULL_MIN = 4    # whole game strings (>= 3 shingles, all present) that make a file a dump (tree: 1)
TEXT_ANY_MIN = 24    # game strings sharing any shingle with a file that make it a dump (tree: 11)
_WORD = re.compile(rb"[a-z]+(?:'[a-z]+)*")
_ESCAPE = re.compile(rb"\\(?:x[0-9A-Fa-f]{2}|u[0-9A-Fa-f]{4}|[nrt0\"\\])")   # a dump's escapes split words


def _key(b) -> int:
    return zlib.crc32(b) << 32 | zlib.adler32(b)


def shingles(text: bytes):
    w = _WORD.findall(_ESCAPE.sub(b" ", text).lower())
    return zip(*(w[i:] for i in range(SHINGLE)))


def chunk_strings(d: bytes, off: int = 0, end: int | None = None, out: list | None = None) -> list[bytes]:
    """The strings of a chunk file's MES/TABL/STR chunks (.cfd dialogue and tables, .cft strings).
    Lenient: a malformed chunk ends the walk."""
    end = len(d) if end is None else end
    out = [] if out is None else out
    while off + 16 <= end:
        tag, size = d[off:off + 4], int.from_bytes(d[off + 4:off + 8], "big")
        body = off + 16
        if body + size > end:
            break
        if tag in _CONTAINERS:
            chunk_strings(d, body, body + size, out)
        elif tag in _TEXT_TAGS:
            out += [s for s in d[body:body + size].split(b"\0") if s]
        off = body + ((size + 15) & ~15)
    return out


def disc_index_dir() -> Path:
    return repo.art("cache", "x").parent / f"datascan-disc-v{DISC_VERSION}-{repo.pins()['disc']['sha1'][:12]}"


# cachelock: built in a pid-private tmp dir, moved into place whole (os.replace); only a half-built index (no meta.json) is deleted
def build_disc_index(out: Path, log=print) -> None:
    """Read every FST file of the verified disc once and write the index to `out` (see DiscIndex)."""
    import array
    import hashlib
    import os
    import shutil
    import disc
    import disccheck
    t0 = time.perf_counter()
    d = disc.Disc(str(disccheck.require()))
    files = sorted(d.files(), key=lambda f: f[1])
    buckets = {k: [array.array("Q") for _ in range(256)] for k in ("clean", "dirty")}
    offs = {k: [array.array("I") for _ in range(256)] for k in ("clean", "dirty")}
    whole, strings, exts, periodic_blocks = {}, [], set(), 0
    samples, text_sample, bin_sample = {}, None, None
    for path, off, size in files:
        data = d.rd(off, size)
        name = path.rsplit("/", 1)[-1]
        ext = name.rsplit(".", 1)[-1].lower() if "." in name else ""
        exts.add(ext)
        if size >= 16 and not periodic(data):
            whole.setdefault(hashlib.sha1(data).hexdigest(), path)
        m = memoryview(data)
        for k in range(0, size - DBLOCK + 1, DBLOCK):
            if data[k:k + PERIOD] * (DBLOCK // PERIOD) == data[k:k + DBLOCK]:
                periodic_blocks += 1
                continue
            blk = m[k:k + DBLOCK]
            key = _key(blk)
            kind = "dirty" if _HAS_CTRL.search(data, k, k + DBLOCK) else "clean"
            buckets[kind][key >> 56].append(key)
            offs[kind][key >> 56].append(off + k)
        if ext in ("cfd", "cft"):
            strings += chunk_strings(data)
        # the controls' material (DiscIndex.samples): a small whole file, a binary region, a text region
        if ext == "cfd" and 4096 <= size <= 65536 and "whole" not in samples:
            samples["whole"] = (path, off, data)
        if bin_sample is None and ext == "cha" and size >= 65536:
            bin_sample = (path, off + 8192, data[8192:8192 + 4096])
        if text_sample is None and ext != "txt":
            r = re.search(rb"[\t\n\r\x20-\x7e]{4096,}", data)
            if r:
                text_sample = (path, off + r.start(), data[r.start():r.start() + 4096])
    t_read = time.perf_counter()
    tmp = out.with_name(out.name + f".tmp{os.getpid()}")
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    counts = {}
    for kind in ("clean", "dirty"):
        keys_out, offs_out, n_in, dropped = array.array("Q"), array.array("I"), 0, 0
        for b in range(256):
            pairs = sorted(zip(buckets[kind][b], offs[kind][b]))
            n_in += len(pairs)
            prev, run = None, 0
            for key, o in pairs:
                run = run + 1 if key == prev else 1
                prev = key
                if run > MAX_OCC:
                    dropped += 1
                    continue
                keys_out.append(key)
                offs_out.append(o)
            buckets[kind][b] = offs[kind][b] = None
        (tmp / f"{kind}.q").write_bytes(keys_out.tobytes())
        (tmp / f"{kind}.i").write_bytes(offs_out.tobytes())
        counts[kind] = {"blocks": n_in, "entries": len(keys_out), "dropped": dropped}
    ctl = {k: {"path": p, "iso": o, "hex": b.hex()} for k, (p, o, b) in
           (("whole", samples["whole"]), ("binary", bin_sample), ("text", text_sample))}
    (tmp / "controls.json").write_text(json.dumps(ctl), encoding="utf-8")
    (tmp / "text.json").write_text(json.dumps([s.decode("latin1") for s in strings]), encoding="utf-8")
    meta = {"version": DISC_VERSION, "disc_sha1": repo.pins()["disc"]["sha1"], "block": DBLOCK,
            "max_occ": MAX_OCC, "files": files, "bytes": sum(f[2] for f in files), "whole": whole,
            "extensions": sorted(exts), "periodic_blocks": periodic_blocks, "counts": counts,
            "strings": len(strings),
            "seconds": {"read": round(t_read - t0, 1), "total": round(time.perf_counter() - t0, 1)}}
    (tmp / "meta.json").write_text(json.dumps(meta), encoding="utf-8")
    if out.is_dir() and not (out / "meta.json").exists():
        shutil.rmtree(out, ignore_errors=True)        # a half-built or empty one
    try:
        os.replace(tmp, out)
    except OSError:               # another process built it meanwhile
        shutil.rmtree(tmp, ignore_errors=True)
    log(f"disc index: {len(files)} files, {meta['bytes']:,} bytes, {counts} in {meta['seconds']['total']} s -> {out}")


class DiscIndex:
    """Every file of the disc's FST as 128-byte blocks at stride 128 from each file's start (a shared
    256-byte run always holds one whole block), excluding periodic blocks (period <= 8: fill). Each
    block's key is crc32 << 32 | adler32. Blocks with no control byte (`_CTRL`: text can only share
    these) are the `clean` set, held in memory; the rest `dirty`, sorted on disk and memory-mapped
    only when a file has control bytes. A probe at every offset of a tracked file finds candidate
    blocks; a candidate is confirmed by extending it byte for byte against the disc (or the stored
    control material) to a non-periodic 256-byte run, like DolIndex.find."""

    def __init__(self, root: Path):
        import array
        self.root = root
        self.meta = json.loads((root / "meta.json").read_text(encoding="utf-8"))
        self.files = self.meta["files"]
        self.starts = [f[1] for f in self.files]
        self.paths = {f[0].lower() for f in self.files}
        self.whole = self.meta["whole"]
        self.ckeys = array.array("Q")
        self.ckeys.frombytes((root / "clean.q").read_bytes())
        self.coffs = array.array("I")
        self.coffs.frombytes((root / "clean.i").read_bytes())
        self.cset = {k >> 32 for k in self.ckeys}
        self._dirty = None
        self._text = None
        self._disc = None          # disc.Disc, or False when unavailable
        ctl = json.loads((root / "controls.json").read_text(encoding="utf-8"))
        self.samples = {k: (v["path"], v["iso"], bytes.fromhex(v["hex"])) for k, v in ctl.items()}
        self.reads = 0

    @property
    def text(self) -> dict:
        """shingle -> index of the first game string holding it (strings in self.strings; how many
        shingles each string owns, i.e. holds first, in self.owned). Shingles of fewer than 3
        distinct words or 15 letters are left out: control-code runs read as words
        (`\\xff\\xb0A \\xff\\xaeB ...` -> a b a b a) and `%5d | %5d` table rows matched C sources
        (measured 2026-12-01)."""
        if self._text is None:
            self.strings = [s.encode("latin1") for s in
                            json.loads((self.root / "text.json").read_text(encoding="utf-8"))]
            t, self.owned = {}, []
            for i, s in enumerate(self.strings):
                n = 0
                for sh in shingles(s):
                    if sh not in t and len(set(sh)) >= 3 and sum(map(len, sh)) >= 15:
                        t[sh] = i
                        n += 1
                self.owned.append(n)
            self._text = t
        return self._text

    def dirty(self):
        if self._dirty is None:
            import mmap
            views = []
            for ext, fmt in (("q", "Q"), ("i", "I")):
                f = open(self.root / f"dirty.{ext}", "rb")
                views.append(memoryview(mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)).cast(fmt))
                f.close()
            self._dirty = tuple(views)
        return self._dirty

    def read(self, off: int, n: int) -> bytes | None:
        """Disc bytes at ISO offset `off`: from the control material when it holds them, else the disc."""
        for _p, so, b in self.samples.values():
            if so <= off and off + n <= so + len(b):
                return b[off - so:off - so + n]
        if self._disc is None:
            try:
                import disc
                import disccheck
                self._disc = disc.Disc(str(disccheck.verify()))
            except Exception:      # noqa: BLE001  no disc here: candidates stay unconfirmed
                self._disc = False
        if self._disc is False:
            return None
        self.reads += 1
        return self._disc.rd(off, n)

    def where(self, o: int) -> tuple[str, int, int]:
        """(path, file start, file size) of the disc file holding ISO offset o."""
        p, fo, fs = self.files[bisect.bisect_right(self.starts, o) - 1]
        return p, fo, fs

    def candidates(self, data: bytes) -> list[tuple[int, int]]:
        """(file offset, ISO offset) of every block of `data` whose key is a disc block's."""
        n = len(data)
        last = n - DBLOCK
        if n < WINDOW:
            return []
        m, out = memoryview(data), []
        clean_starts, prev_end = [], 0
        for r in _CLEAN_RUN.finditer(data):
            clean_starts.append((r.start(), r.end() - DBLOCK))
        ck, co = self.ckeys, self.coffs
        for a, b in clean_starts:
            # C all the way (map/compress): ~0.4 us an offset, where a Python-level rolling hash
            # costs more; bytes slices beat memoryview ones by ~13 % (measured 2026-12-01)
            rng = range(a, b + 1)
            hits = compress(rng, map(self.cset.__contains__, map(zlib.crc32, map(
                data.__getitem__, map(slice, rng, range(a + DBLOCK, b + 1 + DBLOCK))))))
            for i in hits:
                key = _key(m[i:i + DBLOCK])
                j = bisect.bisect_left(ck, key)
                while j < len(ck) and ck[j] == key:
                    out.append((i, co[j]))
                    j += 1
        # every other block start holds a control byte: the dirty set
        dirty_ranges = []
        for a, b in clean_starts:
            if a > prev_end:
                dirty_ranges.append((prev_end, a - 1))
            prev_end = b + 1
        if prev_end <= last:
            dirty_ranges.append((prev_end, last))
        if dirty_ranges:
            dk, do = self.dirty()
            nd = len(dk)
            for a, b in dirty_ranges:
                for i in range(a, b + 1):
                    blk = m[i:i + DBLOCK]
                    key = zlib.crc32(blk) << 32 | zlib.adler32(blk)
                    j = bisect.bisect_left(dk, key)
                    while j < nd and dk[j] == key:
                        out.append((i, do[j]))
                        j += 1
        out.sort()
        return out

    def confirm(self, data: bytes, q: int, o: int) -> tuple[int, str, int] | None | bool:
        """(file offset, disc path, offset in that file) of a non-periodic 256-byte run through the
        candidate; None when the run is shorter; False when the disc is unavailable to tell."""
        path, fo, fs = self.where(o)
        lo, hi = max(fo, o - WINDOW), min(fo + fs, o + DBLOCK + WINDOW)
        seg = self.read(lo, hi - lo)
        if seg is None:
            return False
        r = o - lo
        if seg[r:r + DBLOCK] != data[q:q + DBLOCK]:
            return None
        back = 0
        while back < WINDOW and q - back > 0 and r - back > 0 and data[q - back - 1] == seg[r - back - 1]:
            back += 1
        fwd = 0
        while back + DBLOCK + fwd < WINDOW and q + DBLOCK + fwd < len(data) and r + DBLOCK + fwd < len(seg) \
                and data[q + DBLOCK + fwd] == seg[r + DBLOCK + fwd]:
            fwd += 1
        if back + DBLOCK + fwd >= WINDOW and not periodic(data[q - back:q - back + WINDOW]):
            return q - back, path, o - back - fo
        return None

    def find(self, data: bytes, max_reads: int = 256) -> tuple[str, int, str, int] | None:
        """The first 256-byte run of `data` equal to a disc file's: (message, file offset, disc path,
        offset in that disc file); None when there is none."""
        cands = self.candidates(data)
        if not cands:
            return None
        pos = set(cands)
        unconfirmed = 0
        for q, o in cands:
            got = self.confirm(data, q, o) if max_reads > 0 else False
            if got is False:
                # no disc: two consecutive blocks matching consecutive disc blocks are 256 bytes by key
                if (q + DBLOCK, o + DBLOCK) in pos and self.where(o + DBLOCK)[0] == self.where(o)[0]:
                    path, fo, _ = self.where(o)
                    return f"bytes {q:#x}+256 equal {path} at {o - fo:#x} (by block keys)", q, path, o - fo
                unconfirmed += 1
                continue
            max_reads -= 1
            if got:
                return f"bytes {got[0]:#x}+256 equal {got[1]} at {got[2]:#x}", *got
        if unconfirmed:
            q, o = cands[0]
            path, fo, _ = self.where(o)
            return (f"{unconfirmed} 128-byte blocks equal disc blocks (first: bytes {q:#x}+128, {path} at "
                    f"{o - fo:#x}), unconfirmed: set FFCC_ISO to extend them", q, path, o - fo)
        return None

    def text_hits(self, data: bytes) -> list[str]:
        """A text dump: the header, CFA_MIN cfa/cfdt-form lines, or TEXT_MIN game strings."""
        out = []
        h = _DUMP_HEAD.search(data)
        if h:
            line = data.count(b"\n", 0, h.start()) + 1
            out.append(f"line {line} is a P7 dump's header")
        n = sum(1 for _ in _CFA_LINE.finditer(data))
        if n >= CFA_MIN:
            out.append(f"{n} lines in cfa/cfdt form (a script or table dump; limit {CFA_MIN - 1})")
        t = self.text
        common = t.keys() & set(shingles(data))
        if common:
            ids = {}
            for s in common:
                ids[t[s]] = ids.get(t[s], 0) + 1
            # whole: every shingle the string owns (>= 3) is here
            full = [i for i, n in ids.items() if self.owned[i] >= 3 and n >= self.owned[i]]
            if len(full) >= TEXT_FULL_MIN or len(ids) >= TEXT_ANY_MIN:
                first = self.strings[min(full or ids)].decode("latin1")[:60]
                out.append(f"holds {len(full)} whole and {len(ids)} partial game strings (shingles of "
                           f"{SHINGLE} words; limits {TEXT_FULL_MIN - 1} / {TEXT_ANY_MIN - 1}), e.g. {first!r}")
        return out

    def path_hits(self, path: str) -> list[str]:
        low = path.lower()
        out = []
        if low.startswith("mods/"):
            out.append("mods/ at the top is a mod folder (game data)")
        parts = low.split("/")
        for i in range(len(parts) - 1):
            tail = "/".join(parts[i:])
            if tail in self.paths:
                out.append(f"the path ends in the disc's {tail} (a mod folder mirrors the disc)")
                break
        return out

    def hits(self, data: bytes, sha1: str | None = None) -> list[str]:
        import hashlib
        out = []
        w = self.whole.get(sha1 or hashlib.sha1(data).hexdigest())
        if w:
            out.append(f"is the disc's {w}")
        if len(data) <= MAX_BYTES:
            f = self.find(data)
            if f:
                out.append(f[0])
        if is_text(data):
            out += self.text_hits(data)
        return out


def ext_of(path: str) -> str:
    name = path.rsplit("/", 1)[-1]
    return name.rsplit(".", 1)[-1].lower() if "." in name else ""


def ext_hits(path: str) -> list[str]:
    ext = ext_of(path)
    if ext in EXTENSIONS:
        return [f".{ext} is a game-data extension"]
    if ext in DISC_EXTENSIONS:
        return [f".{ext} is a disc file extension"]
    if ext in DUMP_EXTENSIONS:
        return [f".{ext} is a P7 dump of game data"]
    return []


def disc_selftest(ix: DiscIndex, seed: int = 3, say=None) -> list[str]:
    """The disc checks' planted controls, in memory only (material from the index's controls.json,
    taken from the disc at build time; nothing is written): each must be refused, each near miss
    must pass. Returns the failures; `say` gets one line per control."""
    import random
    rng = random.Random(seed)
    bad = []

    def check(what: str, ok: bool, detail) -> None:
        if say:
            say(f"  {'ok  ' if ok else 'FAIL'} {what}: {detail}")
        if not ok:
            bad.append(f"{what}: {detail}")

    # 1. a planted copy of a non-DOL disc file
    p, so, b = ix.samples["whole"]
    h = ix.hits(b)
    check(f"a copy of {p} ({len(b):,} bytes) refused whole and by window",
          any("is the disc's" in x for x in h) and any("+256 equal" in x for x in h), h)
    # 2. 256 bytes of a disc file inside noise (binary noise, or text noise: the in-memory set) found
    # where planted; 255 not
    for kind in ("binary", "text"):
        p, so, reg = ix.samples[kind]
        fo = ix.where(so)[1]

        def noise(k: int) -> bytes:
            return rng.randbytes(k) if kind == "binary" else bytes(rng.choice(b"etaoin shrdlu\n") for _ in range(k))
        for _ in range(4):
            while True:
                x = rng.randrange(1024, len(reg) - 1024 - WINDOW)
                a = x + (-(so + x - fo)) % DBLOCK         # the disc block inside the window
                if not periodic(reg[a:a + DBLOCK]) and not periodic(reg[x:x + WINDOW]):
                    break
            for n, want in ((WINDOW, True), (WINDOW - 1, False)):
                pre = noise(rng.randrange(0, 97))
                blob = pre + bytes([reg[x - 1] ^ 0xFF]) + reg[x:x + n] + bytes([reg[x + n] ^ 0xFF]) + noise(61)
                got = ix.find(blob)
                where = f"{n} bytes of {p} at {so + x - fo:#x} at offset {len(pre) + 1} in {kind} noise"
                if want:
                    check(f"{kind} slice found", got is not None and got[1] == len(pre) + 1, f"{where}: {got and got[0]}")
                else:
                    # without the disc, a block that also sits outside the control material (a .cha
                    # merged into a .mrg) stays unconfirmed: a refusal, not a false confirmation
                    check(f"{kind} near miss passes", got is None or ("unconfirmed" in got[0] and ix._disc is False),
                          f"{where}: {got and got[0]}")
    # 3. dialogue: TEXT_FULL_MIN whole strings refused, as prose and escaped as a dump prints them;
    # one fewer passes
    t = ix.text
    picks = [i for i, n in enumerate(ix.owned) if n >= 3]
    picks = picks[::max(1, len(picks) // 16)][:TEXT_FULL_MIN]
    strs = [ix.strings[i] for i in picks]

    def prose(ss: list[bytes]) -> bytes:
        return b"# notes\n\n" + b"".join(b"- " + bytes(c if c >= 0x20 else 0x20 for c in s) + b"\n" for s in ss)

    def esc(ss: list[bytes]) -> bytes:
        return b"[\n" + b"".join(b'  "' + b"".join(bytes([c]) if 0x20 <= c < 0x7F and c not in b'"\\' else
                                                  b"\\x%02x" % c for c in s) + b'",\n' for s in ss) + b"]\n"
    for what, text, want in (("dialogue as prose", prose(strs), True), ("dialogue escaped", esc(strs), True),
                             ("one string fewer", prose(strs[:-1]), False)):
        h = ix.text_hits(text)
        check(f"{what} ({len(strs) - (not want)} strings) {'refused' if want else 'passes'}",
              bool(h) == want, h or "no hit")
    # 4. a cfa-style script dump and a cfdt table dump; one line under the limit passes; the header
    mn = [b"pushi 1", b"addr 368 0x09", b"st", b"load -3 0x08", b"call 12 0x0002", b"jz L0040", b"pop", b"ret"]
    ins = [b"  %s%s @1,0,%d,0 ; v%d\n" % (b"L%04X: " % (5 * k) if k % 5 == 0 else b" " * 7, mn[k % len(mn)], 100 + k, k)
           for k in range(CFA_MIN)]
    cfa = b'.chunk "CFLT" 0 0 {\n  .chunk "FUNC" 1 0 {\n    .code 120 3\n' + b"".join(ins) + b"    .end\n  }\n}\n"
    cfdt = b'.data "DATA" 72 1 SItemFlatRow   ; DATA 2\n' + b"".join(
        b"  r %d kind=%d model=3 equipFlags=0 value=12 price=%d\n" % (r, r % 4, 50 * r) for r in range(CFA_MIN)) + b".end\n"
    for what, text, want in (("a cfa script dump", cfa, True), ("a cfdt table dump", cfdt, True),
                             (f"{CFA_MIN - 1} cfa lines", b"".join(ins[:CFA_MIN - 1]), False),
                             ("a P7 header", b"; ffcc-pc P7 CFlat assembly v1 (tools/p7/cfa.py) of x.cft: game data, "
                                            b"never commit\n", True)):
        h = ix.text_hits(text)
        check(f"{what} {'refused' if want else 'passes'}", bool(h) == want, h or "no hit")
    # 5. paths: a mod folder, a disc path, the dump extensions; the planned port/mods/ header passes
    for path, want in ((f"mods/fix/{p}", True), (f"work/mymod/{ix.samples['whole'][0]}", True),
                       ("notes/x.cfa", True), ("notes/param.cfdt", True), ("notes/a.mrg", True),
                       ("port/mods/ffcc_mod.h", False), ("docs/MODDING.md", False)):
        h = ix.path_hits(path) + ext_hits(path)
        check(f"path {path} {'refused' if want else 'passes'}", bool(h) == want, h or "no hit")
    # 6. every disc extension but txt is refused
    missing = set(ix.meta["extensions"]) - {"txt"} - EXTENSIONS - DISC_EXTENSIONS
    check("every disc extension but txt is refused", not missing, sorted(missing) or "all")
    return bad


PARALLEL_MIN = 2 << 20     # unvetted bytes above which vet() spreads the blobs over worker processes
_LAST_WORKERS = [0]
_WORKER_INDEX: dict[str, DiscIndex] = {}


def _vet_chunk(root: str, datas: list[bytes]) -> list[list[str]]:
    ix = _WORKER_INDEX.get(root)
    if ix is None:
        ix = _WORKER_INDEX[root] = DiscIndex(Path(root))
    return [ix.hits(d) for d in datas]


def vet(ix: DiscIndex, datas: list[bytes], workers: int | None = None) -> list[list[str]]:
    """ix.hits of each blob; over PARALLEL_MIN bytes in up to 8 processes (the probe at every offset
    costs ~0.4 us a byte in CPython: the whole tree's 15 MB is ~7 s in one process). The processes
    inherit tools/repo.py's below-normal priority."""
    import os
    total = sum(map(len, datas))
    n = workers if workers is not None else \
        min(8, max(1, (os.cpu_count() or 2) // 2), len(datas)) if total > PARALLEL_MIN else 1
    _LAST_WORKERS[0] = n
    if n <= 1:
        return [ix.hits(d) for d in datas]
    groups, loads = [[] for _ in range(n)], [0] * n
    for i in sorted(range(len(datas)), key=lambda i: -len(datas[i])):
        g = loads.index(min(loads))
        groups[g].append(i)
        loads[g] += len(datas[i]) + 4096
    out: list = [None] * len(datas)
    try:
        from concurrent.futures import ProcessPoolExecutor
        with ProcessPoolExecutor(n) as ex:
            futs = [(g, ex.submit(_vet_chunk, str(ix.root), [datas[i] for i in g])) for g in groups if g]
            for g, f in futs:
                for i, h in zip(g, f.result()):
                    out[i] = h
    except Exception as e:      # noqa: BLE001  no worker processes here: one process does it
        print(f"datascan: worker processes failed ({e!r}); vetting in one process", file=sys.stderr)
        _LAST_WORKERS[0] = 1
        return [ix.hits(d) for d in datas]
    return out


def load_disc_index(log=print) -> DiscIndex | None:
    """The cached index, built from the verified disc the first time; None when neither exists."""
    root = disc_index_dir()
    if not (root / "meta.json").exists():
        import disccheck
        try:
            disccheck.verify()
        except disccheck.DiscError:
            return None
        log("datascan: building the disc index (once per disc and DISC_VERSION) ...")
        build_disc_index(root, log)
    return DiscIndex(root)


def blob_sha(data: bytes) -> str:
    import hashlib
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def tree_files(root: Path) -> list[tuple[str, bytes]]:
    return [(p.relative_to(root).as_posix(), p.read_bytes()) for p in sorted(root.rglob("*")) if p.is_file()]


def scan(history: bool = False, dol_path: Path | None = None, controls: bool = True,
         tree: Path | None = None, cache: bool = True) -> dict:
    t0 = time.perf_counter()
    if dol_path is None:
        import disc  # only now: it needs the disc (or the extracted DOL already in artifacts/)
        dol_path = disc.extract_dol()
    dol = Path(dol_path).read_bytes()
    t_dol = time.perf_counter()
    index = DolIndex(dol)
    t_index = time.perf_counter()
    hits = [f"negative control: {b}" for b in selftest(index)] if controls else []
    lit_bad = [f"negative control (literals): {b}" for b in literal_selftest(index)] if controls else []
    hits += lit_bad
    t_controls = time.perf_counter()
    if tree is not None:
        listing = tree_files(Path(tree))
        files = [("", p) for p, _ in listing]
        contents = (d for _, d in listing)
    else:
        files = tracked(history)
        contents = blobs([s for s, _ in files])
    # pinned non-disc data (the GBA BIOS, 2026-12-01): the whole file by SHA-1 always; its 256-byte
    # windows too when the BIOS is present in artifacts (a BIOS pasted inside another file)
    import hashlib
    gba = repo.pins().get("gba_bios", {})
    pinned_sha1 = {gba["sha1"]: "the GBA BIOS"} if gba.get("sha1") else {}
    bios_file = repo.art(gba["path"]) if gba.get("path") else None
    bios_index = DolIndex(bios_file.read_bytes()) if bios_file is not None and bios_file.exists() else None
    gref = gba_reference()
    gba_index = DolIndex(gref[0]) if gref else None
    if gba_index is None and any(p.startswith("game/gba/") for _, p in files):
        hits.append("game/gba/ is tracked but the disc's GBA images are unavailable to scan it against")
    # every disc file: the index, its controls, and the pass cache of blobs already vetted
    t_disc0 = time.perf_counter()
    ix = load_disc_index(log=lambda m: print(m, file=sys.stderr))
    disc_bad: list[str] = []
    passed: set[str] = set()
    new_passes: list[str] = []
    pass_file = None
    t_disc_controls = 0.0
    if ix is None:
        hits.append("the disc index is missing and the disc is unavailable to build it (set FFCC_ISO)")
    else:
        if controls:
            t = time.perf_counter()
            disc_bad = [f"negative control (disc): {b}" for b in disc_selftest(ix)]
            hits += disc_bad
            t_disc_controls = time.perf_counter() - t
            t_disc0 += t_disc_controls      # disc_load: the index only
        if cache:
            pass_file = ix.root / f"passed-v{SCAN_VERSION}.txt"
            try:
                passed = set(pass_file.read_text(encoding="ascii").split())
            except OSError:
                pass
    t_disc_load = time.perf_counter() - t_disc0
    contents = list(contents)
    keys = [blob_sha(d) if tree is not None else s for (s, _), d in zip(files, contents)]
    todo = sorted({k: i for i, k in enumerate(keys) if k not in passed}.values()) if ix is not None else []
    t = time.perf_counter()
    vetted = dict(zip((keys[i] for i in todo), vet(ix, [contents[i] for i in todo]))) if todo else {}
    t_disc = time.perf_counter() - t
    for k, h in vetted.items():
        if not h:
            new_passes.append(k)
    total, text_files, lit_hits, t_lit = 0, 0, [], 0.0
    for (sha, path), data, bsha in zip(files, contents, keys):
        if ix is not None:
            hits += [f"{path}: {h}" for h in ix.path_hits(path)]
            hits += [f"{path}: {h}" for h in vetted.get(bsha, ())]
        what = pinned_sha1.get(hashlib.sha1(data).hexdigest())
        if what:
            hits.append(f"{path}: is {what} (config/pins.toml)")
        if bios_index is not None:
            bfound = bios_index.find(data)
            if bfound:
                hits.append(f"{path}: bytes {bfound[0]:#x}+256 equal the GBA BIOS at {bfound[1]:#x}")
        total += len(data)
        if is_text(data):
            text_files += 1
            t = time.perf_counter()
            lit_hits += literal_hits(index, path, data)
            t_lit += time.perf_counter() - t
        if len(data) > MAX_BYTES:
            hits.append(f"{path}: {len(data):,} bytes, over the 1 MiB limit")
        hits += [f"{path}: {h}" for h in ext_hits(path)]
        found = index.find(data)
        if found:
            hits.append(f"{path}: bytes {found[0]:#x}+256 equal main.dol at {found[1]:#x}")
        # the GBA images are the reference of the vendored GBA sources (game/gba/, or a --tree): the
        # rest of the repo shares standard tables with them (the SDK's OSUtf.c: SJIS<->Unicode, as
        # newlib's in mgr00.bin), which main.dol's scan already vets
        if gba_index is not None and (tree is not None or path.startswith("game/gba/")):
            gfound = gba_index.find(data)
            if gfound:
                hits.append(f"{path}: bytes {gfound[0]:#x}+256 equal the GBA image {gba_where(gref[1], gfound[1])}")
            if is_text(data):
                for name, at, o in literal_find(gba_index, data):
                    line = data.count(b"\n", 0, at) + 1
                    hits.append(f"{path}: {name} literals from line {line} equal 256 bytes of the GBA image "
                                f"{gba_where(gref[1], o)}")
    hits += lit_hits
    # only a run whose disc controls passed vouches for the blobs it vetted
    if pass_file is not None and new_passes and controls and not disc_bad:
        try:
            with open(pass_file, "a", encoding="ascii") as f:
                f.write("".join(s + "\n" for s in new_passes))
        except OSError:
            pass
    t_end = time.perf_counter()
    disc_info = None
    if ix is not None:
        c = ix.meta["counts"]
        disc_info = {"index": str(ix.root), "files": len(ix.files), "bytes": ix.meta["bytes"],
                     "clean_entries": c["clean"]["entries"], "dirty_entries": c["dirty"]["entries"],
                     "strings": ix.meta["strings"], "scanned": len(todo), "cached": len(set(keys)) - len(todo),
                     "workers": _LAST_WORKERS[0], "disc_reads": ix.reads, "hits": disc_bad, "controls": controls}
    return {"ok": not hits, "hits": hits, "files": len(files), "bytes": total, "history": history,
            "tree": str(tree) if tree is not None else None,
            "literals": {"files": text_files, "hits": lit_hits + lit_bad, "controls": controls},
            "disc": disc_info,
            "dol_bytes": len(dol), "dol_windows": len(index.hashes), "controls": controls,
            "seconds": {"load_dol": round(t_dol - t0, 2), "index": round(t_index - t_dol, 2),
                        "controls": round(t_controls - t_index, 2), "literals": round(t_lit, 2),
                        "disc_load": round(t_disc_load, 2), "disc_controls": round(t_disc_controls, 2),
                        "disc": round(t_disc, 2),
                        "scan": round(t_end - t_index, 2), "total": round(t_end - t0, 2)}}


def main(argv: list[str]) -> int:
    tree = Path(argv[argv.index("--tree") + 1]) if "--tree" in argv else None
    if "--rebuild-index" in argv:
        import shutil
        shutil.rmtree(disc_index_dir(), ignore_errors=True)
    if "--selftest" in argv:
        ix = load_disc_index()
        if ix is None:
            print("FAIL: no disc index and no disc to build it (set FFCC_ISO)")
            return 1
        print(f"disc controls (index {ix.root.name}: {len(ix.files)} files, "
              f"{ix.meta['counts']['clean']['entries'] + ix.meta['counts']['dirty']['entries']:,} blocks):")
        bad = disc_selftest(ix, say=print)
        print(f"{'OK' if not bad else 'FAIL'}: {len(bad)} disc control(s) failed; the DOL and literal controls "
              f"and the tree follow")
        if bad:
            return 1
    r = scan(history="--history" in argv, tree=tree, cache="--no-cache" not in argv)
    if "--json" in argv:
        print(json.dumps(r, indent=1))
    else:
        s = r["seconds"]
        what = f"files under {tree}" if tree else "blobs in history" if r["history"] else "tracked files"
        d = r["disc"] or {}
        print(f"{'OK' if r['ok'] else 'FAIL'}: {r['files']} {what}, "
              f"{r['bytes']:,} bytes ({r['literals']['files']} text files literal-scanned); main.dol "
              f"{r['dol_bytes']:,} bytes, {r['dol_windows']:,} distinct "
              f"{BLOCK}-byte windows; disc files {d.get('files', 0):,} ({d.get('scanned', 0)} blobs scanned, "
              f"{d.get('cached', 0)} vetted before); {s['total']} s (index {s['index']} s, scan {s['scan']} s, "
              f"literals {s['literals']} s, disc index {s['disc_load']} s, disc {s['disc']} s)")
        for h in r["hits"]:
            print("  " + h)
    return 0 if r["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
