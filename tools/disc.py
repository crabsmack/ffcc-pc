"""GameCube disc triage for FFCC (stdlib only).

    python tools/disc.py info  [ISO]          header, SHA-1, file system summary, DOL sections, signals
    python tools/disc.py ls    [ISO] REGEX    list files whose path matches REGEX (path, offset, size)
    python tools/disc.py extract [ISO] OUT PATH...   copy files out (PATH may end in * for a prefix)
    python tools/disc.py mapfit [ISO] MAP     how much of a CodeWarrior link map fits the retail DOL
    python tools/disc.py dol   [ISO] [OUT]    write sys/main.dol (default <artifacts>/disc/main.dol), SHA-1 checked

ISO defaults to $FFCC_ISO. Every command first runs the shared disc check (tools/disccheck.py):
anything but the pinned USA dump is refused. Nothing here writes into the repo: extracted
files go to OUT, which must be outside git (artifacts/ is gitignored). The disc and anything taken
from it are game data and are never committed. Run with `python -I`.
"""
import collections
import hashlib
import os
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # tools/ (python -I leaves it off sys.path)
import disccheck  # noqa: E402
import repo  # noqa: E402

USA_SHA1 = repo.pins()["disc"]["sha1"]  # GCCE01, 1,459,978,240 bytes (redump-style full image)
BLR = 0x4E800020


def u32(b, o=0):
    return struct.unpack_from(">I", b, o)[0]


class Disc:
    def __init__(self, path):
        self.path = path
        self.f = open(path, "rb")
        self.hdr = self.rd(0, 0x440)
        self.dol_off = u32(self.hdr, 0x420)
        self.fst_off = u32(self.hdr, 0x424)
        self.fst_size = u32(self.hdr, 0x428)

    def rd(self, off, n):
        self.f.seek(off)
        return self.f.read(n)

    @property
    def game_id(self):
        return self.hdr[0:6].decode("ascii", "replace")

    def files(self):
        """Yield (path, offset, size) for every file in the FST."""
        fst = self.rd(self.fst_off, self.fst_size)
        n = u32(fst, 8)
        strtab = fst[n * 12:]
        stack = []
        for i in range(1, n):
            while stack and i >= stack[-1][0]:
                stack.pop()
            base = stack[-1][1] if stack else ""
            e = fst[i * 12:(i + 1) * 12]
            o = u32(e, 0) & 0xFFFFFF
            name = strtab[o:strtab.index(b"\0", o)].decode("shift_jis", "replace")
            if e[0]:
                stack.append((u32(e, 8), base + name + "/"))
            else:
                yield base + name, u32(e, 4), u32(e, 8)

    def dol_sections(self):
        """List of (kind, index, file_offset, address, size) for the main DOL."""
        dh = self.rd(self.dol_off, 0x100)
        out = []
        for k in range(18):
            off, addr, size = u32(dh, k * 4), u32(dh, 0x48 + k * 4), u32(dh, 0x90 + k * 4)
            if size:
                out.append(("text" if k < 7 else "data", k if k < 7 else k - 7, off, addr, size))
        self.bss = (u32(dh, 0xD8), u32(dh, 0xDC))
        self.entry = u32(dh, 0xE0)
        return out

    def section_bytes(self, sec):
        return self.rd(self.dol_off + sec[2], sec[4])

    def sha1(self):
        h = hashlib.sha1()
        self.f.seek(0)
        size = 0
        for chunk in iter(lambda: self.f.read(1 << 24), b""):
            size += len(chunk)
            h.update(chunk)
        return h.hexdigest(), size


def is_gc_disc(path):
    try:
        with open(path, "rb") as f:
            f.seek(0x1C)
            return f.read(4) == b"\xc2\x33\x9f\x3d"
    except OSError:
        return False


def iso_arg(args):
    if args and is_gc_disc(args[0]):
        return args[0], args[1:]
    iso = os.environ.get("FFCC_ISO")
    if not iso:
        sys.exit("no ISO: pass it first or set FFCC_ISO")
    return iso, args


def cmd_info(d, args):
    # main() already verified the image (disccheck, cached): no second 1.46 GB read here
    sha, size = USA_SHA1, os.path.getsize(d.path)
    print(f"game id  {d.game_id}  name {d.hdr[0x20:0x60].split(b'\\0')[0].decode('ascii', 'replace')}")
    print(f"image    {size} bytes  sha1 {sha}  {'(known USA dump)' if sha == USA_SHA1 else '(NOT the known USA dump)'}")
    print(f"apploader date {d.rd(0x2440, 16).split(b'\\0')[0].decode('ascii', 'replace')}")
    files = list(d.files())
    ext, extb = collections.Counter(), collections.Counter()
    for p, _, s in files:
        leaf = p.rsplit("/", 1)[-1]
        x = leaf.rsplit(".", 1)[-1].lower() if "." in leaf else "(none)"
        ext[x] += 1
        extb[x] += s
    print(f"files    {len(files)}, {sum(s for _, _, s in files)} bytes")
    for x, c in ext.most_common(25):
        print(f"  .{x:9s} {c:6d} files {extb[x] / 1e6:9.2f} MB")
    secs = d.dol_sections()
    print("DOL")
    text = b""
    for kind, k, off, addr, size in secs:
        print(f"  {kind}{k}  {addr:#010x}  {size:#9x}")
        if kind == "text":
            text += d.section_bytes((kind, k, off, addr, size))
    print(f"  bss {d.bss[0]:#010x} {d.bss[1]:#x}  entry {d.entry:#010x}")
    words = struct.unpack(f">{len(text) // 4}I", text)
    c = collections.Counter()
    for w in words:
        op = w >> 26
        if w == BLR:
            c["blr"] += 1
        elif w & 0xFFFF0000 == 0x94210000:
            c["stwu r1 (frames)"] += 1
        elif op == 4:
            c["paired-single ALU"] += 1
        elif op in (56, 57, 60, 61):
            c["psq_l/psq_st"] += 1
        elif w & 0xFC000003 == 0x48000001:
            c["bl"] += 1
        elif w in (0x4E800420, 0x4E800421):
            c["bctr/bctrl"] += 1
    print(f"  instructions {len(words)}  " + "  ".join(f"{k} {v}" for k, v in c.items()))
    dol_end = max(off + size for _, _, off, _, size in secs)
    strings = re.findall(rb"[\x20-\x7e]{6,}", d.rd(d.dol_off, dol_end))
    blob = b"\n".join(strings)
    for lib, date in re.findall(rb"<< Dolphin SDK - (\w+)\s*\n?\s*\w* ?build: ([A-Za-z]{3} +\d+ \d{4})", blob):
        print(f"  SDK {lib.decode():5s} {date.decode()}")
    srcs = sorted({m.decode() for s in strings for m in re.findall(rb"[\w-]+\.(?:cpp|c)\b", s)})
    print(f"  source names in strings: {len(srcs)}")


def cmd_ls(d, args):
    rx = re.compile(args[0] if args else ".")
    for p, o, s in d.files():
        if rx.search(p):
            print(f"{p}\t{o:#x}\t{s}")


def cmd_extract(d, args):
    out, wanted = args[0], args[1:]
    for p, o, s in d.files():
        if any(p == w or (w.endswith("*") and p.startswith(w[:-1])) for w in wanted):
            dst = os.path.join(out, p)
            os.makedirs(os.path.dirname(dst) or out, exist_ok=True)
            with open(dst, "wb") as g:
                g.write(d.rd(o, s))
            print(p, s)


def parse_map_text(map_path):
    """Objects of a CodeWarrior map's .text layout: {source: [(vaddr, size, name)]} in link order."""
    lines = open(map_path, encoding="latin-1").read().splitlines()
    start = next(i for i, l in enumerate(lines) if l.startswith(".text section layout"))
    end = next(i for i in range(start + 1, len(lines)) if lines[i].endswith("section layout"))
    rx = re.compile(r"^\s+([0-9a-f]{8}) ([0-9a-f]{6}) ([0-9a-f]{8})\s+(\d+) (\S+)\s+(.*)$")
    objs = collections.OrderedDict()
    for l in lines[start + 4:end]:
        m = rx.match(l)
        if m and m.group(5) != ".text":
            objs.setdefault(m.group(6).strip(), []).append((int(m.group(3), 16), int(m.group(2), 16), m.group(5)))
    return objs


def cmd_mapfit(d, args):
    """For each map object with >= 3 functions, find retail places where every function end lands
    on blr or an unconditional branch at the same relative offsets. A unique fit means the object
    was compiled identically in both builds."""
    objs = parse_map_text(args[0])
    text_sec = max((s for s in d.dol_sections() if s[0] == "text"), key=lambda s: s[4])
    text = d.section_bytes(text_sec)
    W = struct.unpack(f">{len(text) // 4}I", text)
    n = len(W)

    def is_end(i):
        return 0 <= i < n and (W[i] == BLR or ((W[i] >> 26) == 18 and not (W[i] & 3)))

    starts = [0] + [i + 1 for i in range(n) if is_end(i)]
    tot, fit = collections.Counter(), collections.Counter()
    nfun = sum(len(v) for v in objs.values())
    for src, fs in objs.items():
        lib = src.split()[0] if src.split()[0].endswith(".a") else "(game)"
        size = sum(s for _, s, _ in fs)
        tot[lib] += size
        if len(fs) < 3:
            continue
        base = fs[0][0]
        ends = [(va - base + sz) // 4 - 1 for va, sz, _ in fs]
        hits = [s for s in starts if all(is_end(s + e) for e in ends)]
        if len(hits) == 1:
            fit[lib] += size
    print(f"map: {nfun} functions in {len(objs)} objects; retail main text {text_sec[4]:#x} at {text_sec[3]:#x}")
    print(f"{'library':26s} {'unique-fit bytes':>16s} / {'map bytes':>9s}")
    for lib, t in tot.most_common():
        print(f"{lib:26s} {fit[lib]:16d} / {t:9d}")


def dol_bytes(d):
    """sys/main.dol exactly as dtk's `vfs cp <iso>:sys/main.dol` writes it: header to the end of
    the last section (2,227,488 bytes, SHA-1 ba57add3…, the decomp's orig/GCCE01 input)."""
    end = max(0x100, max(off + size for _, _, off, _, size in d.dol_sections()))
    return d.rd(d.dol_off, end)


def extract_dol(iso=None, out=None):
    """Write the verified main.dol to OUT (default <artifacts>/disc/main.dol) and return its path;
    a no-op when OUT already holds it. Used by the S1 scan and the decomp gate."""
    out = Path(out) if out else repo.art("disc", "main.dol")
    want = repo.pins()["dol"]["sha1"]
    if out.is_file() and disccheck.sha1_file(out) == want:
        return out
    d = Disc(disccheck.require(iso))
    data = dol_bytes(d)
    got = hashlib.sha1(data).hexdigest()
    if got != want:
        sys.exit(f"main.dol from the disc has SHA-1 {got}, not the pinned {want}")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(data)
    return out


def cmd_dol(d, args):
    out = extract_dol(d.path, args[0] if args else None)
    print(f"{out} {out.stat().st_size} bytes sha1 {repo.pins()['dol']['sha1']}")


def main():
    cmds = {"info": cmd_info, "ls": cmd_ls, "extract": cmd_extract, "mapfit": cmd_mapfit, "dol": cmd_dol}
    if len(sys.argv) < 2 or sys.argv[1] not in cmds:
        sys.exit(__doc__)
    iso, rest = iso_arg(sys.argv[2:])
    d = Disc(disccheck.require(iso))
    cmds[sys.argv[1]](d, rest)


if __name__ == "__main__":
    main()
