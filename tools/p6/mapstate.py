"""Rollback: the exe's writable static state, by owner, from lld-link's map.

tools/port/build.py runs it after every build with the Python that started the build: stdlib only.

usage: python -I tools/p6/mapstate.py [--worker NAME | --map PATH [--like WINMAP]] [--top N] [--ranges OUT] [--json OUT]

Reads <artifacts>/port/<worker>/build.json's "map" (or --map) and attributes every symbol of the
writable sections (.data, .bss, the game's .gdata / .gbss; .tls) to its object, its size being the
distance to the next symbol of the same section (the last one: to the section's end). Groups the
objects into owners (game, port/sdk, port/audio, port/runtime, port/gba, Aurora, mGBA, CRT, ...).
The Linux ELF's map (lld -Map): its .data, .bss, gdata and gbss; with --like (the
Windows build's map) every symbol whose (object, variable name) matches one there is written with the
Windows decorated name, so state.cpp's name tokens (the skip list, the std containers, the residue)
select the same statics in both builds (Itanium names carry no type).

--ranges OUT writes the symbol table the exe's rollback probe reads (FFCC_RB_RANGES, port/p6/rb.cpp):
one line per symbol, "rva size owner object symbol key", rva/size in hex, owner a word, key the
build-independent "object stem|variable name" (#n from the second of a kind on) the portable digest
names the symbol by (port/p6/state.cpp).
Output (--json): {"map", "sections": {name: {"rva", "size"}}, "owners": {owner: {"bytes",
"symbols"}}, "objects": [[object, owner, bytes, symbols], ...] largest first}.
Measurement only: reads the map, writes nothing else.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import repo  # noqa: E402

WRITABLE = (".data", ".bss", ".gbss", ".gdata", ".tls")
SEC_RE = re.compile(r"^\s([0-9a-f]{4}):([0-9a-f]{8})\s+([0-9a-f]{8})H\s+(\S+)\s+(\w+)")
SYM_RE = re.compile(r"^\s([0-9a-f]{4}):([0-9a-f]{8})\s+(\S+)\s+([0-9a-f]{16})\s+(?:f\s+)?(?:i\s+)?(\S+)\s*$")


def owner_of(obj: str) -> str:
    o = obj.replace("\\", "/").lower()
    lib = o.split(":", 1)[0] if ":" in o else ""
    o = "/" + o.replace("__", "/")   # the build names objects by path: port__sdk__vi.cpp.obj
    if lib.startswith("aurora") or lib in ("dawn", "webgpu_dawn", "sdl3", "imgui", "fmt", "xxhash", "absl", "spirv", "tint"):
        return "aurora"
    if lib == "mgba":
        return "mgba"
    if lib in ("libcmt", "libcpmt", "msvcrt", "msvcprt", "ucrt", "libucrt", "vcruntime", "libvcruntime", "oldnames",
               "kernel32", "user32", "advapi32", "bcrypt", "ntdll", "clang_rt") or "clang_rt" in lib or lib.startswith("libc"):
        return "crt"
    if lib:
        return "lib:" + lib
    for key, name in (("/port/sdk/", "port_sdk"), ("/port/audio/", "port_audio"), ("/port/runtime/", "port_runtime"),
                      ("/port/gba/native/", "port_gba_native"), ("/port/gba/", "port_gba"), ("/port/debug/", "port_debug"),
                      ("/port/hud/", "port_hud"), ("/port/p5/", "port_p5"), ("/port/p6/", "port_p6"), ("/port/dm/", "port_dm"),
                      ("/port/gekko/", "port_gekko"), ("/port/compat/", "port_compat")):
        if key in o:
            return name
    if "/port/" in o:
        return "port_main"
    if o.startswith("/src/") and any(k in o for k in ("/ax/", "/os/", "/dvd/", "/card/", "/gx/", "/si/", "/pad/", "/ar/", "/dsp/", "/vi/", "/gba/", "/exi/", "/mtx/", "/thp/", "/ai/")):
        return "sdk"
    if "msl" in o or "/runtime/" in o:
        return "msl"
    if o.startswith("/src/"):
        return "game"
    return "other"


def parse(mp: Path):
    secs: dict[str, list[tuple[int, int, str]]] = defaultdict(list)   # segment -> [(off, len, name)]
    syms: list[tuple[str, int, int, str, str]] = []   # (seg, off, rva, name, obj)
    in_syms = False
    for line in mp.read_text(encoding="utf-8", errors="replace").splitlines():
        if not in_syms:
            m = SEC_RE.match(line)
            if m:
                secs[m.group(1)].append((int(m.group(2), 16), int(m.group(3), 16), m.group(4)))
            if "Publics by Value" in line:
                in_syms = True
            continue
        m = SYM_RE.match(line)
        if m and m.group(1) != "0000":
            syms.append((m.group(1), int(m.group(2), 16), int(m.group(4), 16), m.group(3), m.group(5)))
    return secs, syms


# ---- the Linux ELF's map (lld -Map: VMA LMA Size Align, then the output section, its input sections
# indented 8, their symbols indented 16, demangled) -----------------------------------------------------
ELF_LINE = re.compile(r"^\s*([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+(\d+) (.*)$")
ELF_WRITABLE = (".data", ".bss", "gdata", "gbss")   # the game's sections are gdata / gbss there (no dot)
ELF_IN = re.compile(r"^(.*?)(?:\((.+?)\))?:\((.+)\)$")


def is_elf_map(mp: Path) -> bool:
    with open(mp, encoding="utf-8", errors="replace") as f:
        return f.readline().split()[:4] == ["VMA", "LMA", "Size", "Align"]


def elf_obj(path: str) -> str:
    """/var/.../obj/src__game.cpp.o -> src__game.cpp.o; .../libaurora_gx.a(recording.cpp.o) -> aurora_gx:recording.cpp.o
    (the Windows map's spelling: tools/p6/mapstate.py's owners read it)."""
    m = re.match(r"^(.*)\((.+)\)$", path)
    if m:
        lib = Path(m.group(1)).name
        lib = lib[3:] if lib.startswith("lib") else lib
        return f"{lib.rsplit('.', 1)[0]}:{m.group(2)}"
    return Path(path).name


def parse_elf(mp: Path):
    """[(section, vma, size, name, obj)] of the writable sections' symbols (size: to the next symbol of the
    same input section, or its end), and the image base (the first output section's page)."""
    rows, base = [], None
    sec = None
    cur_in = None            # (obj, start, end)
    pend: list = []          # the current input section's symbols: (vma, name)

    def flush():
        for i, (v, n) in enumerate(pend):
            end = pend[i + 1][0] if i + 1 < len(pend) else cur_in[2]
            rows.append((sec, v, max(0, end - v), n, cur_in[0]))
        pend.clear()

    for line in mp.read_text(encoding="utf-8", errors="replace").splitlines()[1:]:
        m = ELF_LINE.match(line)
        if not m:
            continue
        vma, size, rest = int(m.group(1), 16), int(m.group(3), 16), m.group(5)
        indent = len(rest) - len(rest.lstrip(" "))
        rest = rest.strip()
        if indent == 0:   # an output section
            if cur_in:
                flush()
            cur_in = None
            if base is None and vma:
                base = vma & ~0xFFF
            sec = rest if rest in ELF_WRITABLE else None
        elif indent == 8:   # an input section
            if cur_in:
                flush()
            cur_in = None
            if sec:
                obj = rest.rsplit(":(", 1)[0]
                cur_in = (elf_obj(obj), vma, vma + size)
        elif indent >= 16 and cur_in and sec:
            pend.append((vma, rest))
    if cur_in:
        flush()
    return rows, base or 0


def last_ident(name: str) -> str:
    """The variable's own name: MSVC's decorated ?name@... or C's name; Itanium demangled a::b(int)::name[abi:x]."""
    if name.startswith("?"):
        return name[1:].split("@", 1)[0]
    n = re.sub(r"\[abi:[^\]]*\]", "", name)
    n = re.sub(r"\((\.\d+)\)$", r"\1", n)   # a global LLVM split: lld's map says x(.0), lld-link's x.0
    depth, cut = 0, 0
    for i, ch in enumerate(n):   # the last "::" outside parentheses / angle brackets
        if ch in "(<":
            depth += 1
        elif ch in ")>":
            depth -= 1
        elif depth == 0 and n.startswith("::", i):
            cut = i + 2
    return n[cut:]


def obj_stem(obj: str) -> str:
    return re.sub(r"\.(obj|o)$", "", obj.replace(" ", "_"))


def windows_names(winmap: Path) -> dict:
    """(object stem, variable name) -> the Windows map's decorated name, for the keys that are unique there."""
    secs, syms = parse(winmap)
    seen: dict = {}
    for seg, off, rva, name, obj in syms:
        k = (obj_stem(obj), last_ident(name))
        seen.setdefault(k, set()).add(name)
    return {k: next(iter(v)) for k, v in seen.items() if len(v) == 1}


def keys(rows: list, name_at: int = 3, obj_at: int = 4) -> list[str]:
    """Per row the symbol's build-independent key (the ranges' 6th column, the portable digest's name for
    it: port/p6/state.cpp): its object's stem and its variable name, '#n' from the second of a kind on (in
    address order); the same in the Windows exe's table and the Linux ELF's."""
    seen: dict[str, int] = {}
    out = []
    for r in rows:
        k = f"{obj_stem(r[obj_at])}|{last_ident(r[name_at])}".replace(" ", "")
        n = seen.get(k, 0)
        seen[k] = n + 1
        out.append(k if not n else f"{k}#{n + 1}")
    return out


def main_elf(a, mp: Path) -> int:
    """The Linux ELF's table: as the Windows one, every symbol's name the Windows map's decorated one where
    (object, variable name) matches one there (--like), so state.cpp's tokens (kSkip's sym:, the std
    containers' ?$vector@ .., the residue's names) select the same statics; Itanium names say no type."""
    rows, base = parse_elf(mp)
    like = windows_names(Path(a.like)) if a.like else {}
    out_rows, matched = [], 0
    ks = keys([r for r in rows if r[2] > 0])
    for sec, vma, size, name, obj in (r for r in rows if r[2] > 0):
        win = like.get((obj_stem(obj), last_ident(name)))
        matched += win is not None
        out_rows.append((sec, vma - base, size, (win or name).replace(" ", ""), obj))
    owners: dict[str, list[int]] = defaultdict(lambda: [0, 0])
    for sec, rva, size, name, obj in out_rows:
        owners[owner_of(obj)][0] += size
        owners[owner_of(obj)][1] += 1
    if a.ranges:
        with open(a.ranges, "w", encoding="utf-8", newline="\n") as f:
            for (sec, rva, size, name, obj), k in zip(out_rows, ks):
                f.write(f"{rva:x} {size:x} {owner_of(obj)} {obj.replace(' ', '_')} {name} {k}\n")
    res = {"map": str(mp), "elf": True, "base": hex(base), "symbols": len(out_rows), "named_like_windows": matched,
           "owners": {k: {"bytes": v[0], "symbols": v[1]} for k, v in sorted(owners.items(), key=lambda kv: -kv[1][0])}}
    print(json.dumps(res, indent=1))
    if a.json:
        Path(a.json).write_text(json.dumps(res, indent=1), encoding="utf-8")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--worker", default=None)
    ap.add_argument("--map", default=None)
    ap.add_argument("--like", default=None, help="Linux: the Windows build's map (its decorated names)")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--ranges", default=None)
    ap.add_argument("--json", default=None)
    a = ap.parse_args()
    if a.map:
        mp = Path(a.map)
    else:
        w = a.worker or repo.checkout_worker()
        mp = Path(json.loads((repo.art("port", w) / "build.json").read_text(encoding="utf-8"))["map"])
    if is_elf_map(mp):
        return main_elf(a, mp)
    secs, syms = parse(mp)
    base = 0x84000000
    # writable sub-sections: (seg, start, end, name)
    wr = [(seg, off, off + ln, name) for seg, lst in secs.items() for off, ln, name in lst
          if any(name == w or name.startswith(w + "$") for w in WRITABLE)]

    def sub_of(seg: str, off: int):
        for s, a0, a1, n in wr:
            if s == seg and a0 <= off < a1:
                return (s, a0, a1, n)
        return None

    picked = []
    for seg, off, rva, name, obj in syms:
        sub = sub_of(seg, off)
        if sub:
            picked.append((sub, off, rva, name, obj))
    picked.sort(key=lambda t: (t[0][0], t[1]))
    rows = []
    for i, (sub, off, rva, name, obj) in enumerate(picked):
        end = sub[2]
        if i + 1 < len(picked) and picked[i + 1][0] == sub:
            end = min(end, picked[i + 1][1])
        rows.append((sub[3], rva - base, end - off, name, obj))
    owners: dict[str, list[int]] = defaultdict(lambda: [0, 0])
    objs: dict[tuple[str, str], list[int]] = defaultdict(lambda: [0, 0])
    for sec, rva, size, name, obj in rows:
        own = owner_of(obj)
        owners[own][0] += size
        owners[own][1] += 1
        objs[(obj, own)][0] += size
        objs[(obj, own)][1] += 1
    sec_out = {}
    for s, a0, a1, n in wr:
        sec_out.setdefault(n.split("$")[0] + f"@{s}", {"size": 0})["size"] += a1 - a0
    out = {"map": str(mp), "sections": sec_out,
           "owners": {k: {"bytes": v[0], "symbols": v[1]} for k, v in sorted(owners.items(), key=lambda kv: -kv[1][0])},
           "objects": [[o, w, v[0], v[1]] for (o, w), v in sorted(objs.items(), key=lambda kv: -kv[1][0])]}
    if a.ranges:
        live = [r for r in rows if r[2] > 0]
        with open(a.ranges, "w", encoding="utf-8", newline="\n") as f:
            for (sec, rva, size, name, obj), k in zip(live, keys(live)):
                f.write(f"{rva:x} {size:x} {owner_of(obj)} {obj.replace(' ', '_')} {name} {k}\n")
    print(json.dumps({"sections": out["sections"], "owners": out["owners"]}, indent=1))
    for o in out["objects"][: a.top]:
        print(f"{o[2]:>10} {o[3]:>6} {o[1]:<16} {o[0]}")
    if a.json:
        Path(a.json).write_text(json.dumps(out, indent=1), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
