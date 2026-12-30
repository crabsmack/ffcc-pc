"""c: the decomp's GBA programs compiled for the port, by the route.

    uv run python -I tools/p4/gba_build.py [--program cli|mgr] [--worker NAME] [--json OUT]

Per program (with FFCC_ISO exported: the assets come from the disc's image):
1. every C unit of the decomp's USA link (game/gba/, the TARGET_PC edits on) plus the port's
   module-side C (port/gba/native/module/) compiled with the pinned clang for wasm32 (ILP32: the
   GBA's pointer width; -funsigned-char as ARM GCC; -mcpu=mvp: no bulk-memory, every access a
   plain load or store);
2. the asset units (the `.s` files that `.incbin` the decomp's extracted blobs: fonts, backdrops,
   songs, samples) generated as wasm32 assembly from the disc's image: each unit's address range
   (gba/config/GCCE01/<program>/splits.txt at the pin) as one blob, every symbols.txt name inside it
   a label at its offset, so neighbouring symbols keep their layout. The blobs' internal pointers
   stay GBA addresses: the runtime puts the image in EWRAM at 0x02000000 as the BIOS would, so they
   read the same bytes. Generated into <artifacts> only (game data, never in git);
3. linked with wasm-ld (the pinned lld) at --global-base 0x10000000 (the runtime's host region:
   the module's own data and stack, apart from the GBA's memory map), the BIOS calls and the
   runtime's hooks imported from "env" (an allow-list, so a missing symbol fails the link);
4. translated to C by wasm2c (the [wabt] pin) and its memory accessors rerouted to the runtime's
   bus (port/gba/native/w2c_mem.h): every load and store of the program goes through the GBA
   memory map, I/O side effects included.

Outputs in <artifacts>/p4/gba/<worker>/<program>/: obj/, <program>.wasm, <program>.map (wasm-ld:
every symbol's address, for the lockstep's translation), gen/<program>.c|.h (+ glue), build.json
(units, warnings by flag, the pointer-width class listed, seconds).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import repo  # noqa: E402

GBA = repo.ROOT / "game" / "gba"
MODULE = repo.ROOT / "port" / "gba" / "native" / "module"
HOST_BASE = 0x10000000

# The C units of the decomp's USA link (tools/gba_project.py VERSION_COMPLETE GCCE01 at the pin),
# by source path under game/gba; the asset units (`.s` with .incbin) by splits.txt name.
PROGRAMS = {
    "cli": {
        "units": [f"src/cli/main/{u}.c" for u in (
            "tmpartifact", "msg", "msg_sys", "msg_item", "msg_monster", "backdrop", "m4a_tables",
            "sound_data", "letter", "smith", "mode", "equip", "cmdlist", "scouter", "family", "widget",
            "cmake", "item", "gil", "link", "obj", "menu", "radar", "favorite", "artifact", "xfer",
            "radarmap", "main", "session", "textmask", "text", "window", "shop")] +
            ["lib/m4a/m4a.c"] + [f"lib/libc/string/{u}.c" for u in
                                 ("memcpy", "memset", "strcat", "strchr", "strcpy", "strlen")],
        "assets": ["main/backdrop_gfx", "main/font_gfx", "main/sound_assets", "main/sound_assets_2"],
        "module": ["cli_pc.c", "m4a_pc.c"],
        "defines": ["-DM4A_SOUND_FREQ=SOUND_MODE_FREQ_13379"],
        # ARM GCC 2.x's record layout (struct_align4_wrapper: the native layout equals
        # the GBA's, the HUD reads the client's state by symbol): 10 of its 34 record types differ
        "struct_align4": True,
        "image": "dvd/gba/ffcc_cli.bin",
        "image_pin": "orig/GCCE01/gba/ffcc_cli.bin",
        "exports": ["AgbMain", "gba_pc_intr_main", "m4aSongNumStart"],
    },
    # the minigame: the decomp's USA mgr link (VERSION_COMPLETE GCCE01 mgr) minus its ARM
    # assembly (crt0.s, joy_reset.s, m4a_1.s: in C in port/gba/native/module/), libagbsyscall (the
    # runtime's BIOS calls), libgcc (the compiler's own arithmetic on wasm32) and newlib's two ARM
    # syscall units (Angel SWIs in inline asm: module/mgr_pc.c's traps)
    "mgr": {
        "units": [f"src/mgr/{u}.cpp" for u in (
            "main", "MgJoyBus", "obj", "effect", "camera", "field", "route", "text", "sound", "random",
            "sintable", "fixmath", "chunk")] +
            [f"src/mgr/{u}.c" for u in ("m4a_tables", "sound_data")] +
            ["lib/m4a/m4a.c"] +
            [f"lib/libc/{u}.c" for u in (
                "string/memcpy", "string/memchr", "string/memmove", "string/memset", "string/strcmp",
                "string/strlen", "stdio/vsprintf", "stdio/wsetup", "stdio/fflush", "stdio/findfp",
                "stdio/fvwrite", "stdio/fwalk", "stdio/makebuf", "stdio/stdio", "stdio/vfprintf",
                "stdlib/mbtowc_r", "stdlib/mlock", "stdlib/dtoa", "stdlib/mprec", "math/s_isinf",
                "math/s_isnan", "reent/writer", "reent/closer", "reent/fstatr", "reent/lseekr",
                "reent/readr", "reent/sbrkr", "reent/impure", "errno/errno", "locale/locale")] +
            # mallocr.c three times, as the decomp's LIBC_VARIANTS builds it (tools/gba_project.py)
            [("lib/libc/stdlib/mallocr.c", "libc_stdlib_" + n, [f"-DDEFINE_{d}"])
             for n, d in (("mallocr", "MALLOC"), ("freer", "FREE"), ("callocr", "CALLOC"))],
        # the image-dependent data tables (param.cpp, course.c, config.cpp: plain data, equal to mgr00's
        # bytes, the data check) come from the image like the assets, their objects sized for every
        # image the game boots (tools/p4/mgr_variants.py; the runtime copies each image's in at load)
        "assets": ["sound_assets", "menu_gfx", "obj_gfx", "field_gfx", "font_gfx", "param", "course", "config"],
        "variants": True,
        "module": ["mgr_pc.c", "m4a_pc.c"],
        "module_includes": ["src/mgr"],
        "struct_align4": True,
        "defines": ["-DM4A_SOUND_FREQ=SOUND_MODE_FREQ_15768", "-DGBA_PC_NUM_MUSIC_PLAYERS_VAR"],
        "image": "dvd/minigame/mgr/mgr00.bin",
        "image_pin": "orig/GCCE01/gba/mgr00.bin",
        "exports": ["AgbMain", "gba_pc_intr_main", "m4aSongNumStart"],
    },
}
# newlib's preprocessor flags in the decomp's GBA build (tools/gba_project.py LIBC_CPPFLAGS), and the
# one unit it builds with -fshort-enums
LIBC_DEFINES = ["-DABORT_PROVIDED", "-DHAVE_GETTIMEOFDAY", "-DARM_RDI_MONITOR", "-DINTERNAL_NEWLIB",
                "-D__USER_LABEL_PREFIX__=",
                # wasm32's doubles (machine/ieeefp.h knows ARM's word-swapped FPA order by __arm__ only;
                # the minigame formats no floating point, so dtoa's path never runs on either)
                "-D__IEEE_LITTLE_ENDIAN"]
LIBC_EXTRA = {"lib/libc/stdlib/mbtowc_r.c": ["-fshort-enums"]}

WARN = ["-Wall", "-Wno-unused-parameter", "-Wno-unused-variable", "-Wno-unused-function",
        "-Wno-sign-compare", "-Wno-unused-but-set-variable", "-Wno-missing-braces", "-Wno-parentheses",
        "-Wno-pointer-sign", "-Wno-char-subscripts", "-Wno-unused-value", "-Wno-unknown-pragmas",
        "-Wpointer-to-int-cast", "-Wint-to-pointer-cast", "-Wvoid-pointer-to-int-cast",
        "-Wno-error=implicit-function-declaration", "-Wno-error=implicit-int", "-Wno-error=int-conversion",
        "-Wno-error=incompatible-pointer-types", "-Wno-error=return-type", "-ferror-limit=0"]
# Pointer-width warnings with the reason each is harmless (site "unit:line" -> why). Measured
# 2026-12-01: none for the client on wasm32 (the GBA's pointer width), so the list is empty.
POINTER_WIDTH_WHY: dict[str, str] = {}
POINTER_WIDTH = {"pointer-to-int-cast", "int-to-pointer-cast", "void-pointer-to-int-cast",
                 "shorten-64-to-32", "int-conversion"}


def toolchain() -> dict:
    out = repo.art("p4", "gba", "toolchain.json")
    subprocess.run([sys.executable, "-I", str(repo.ROOT / "tools" / "toolchain.py"), "--json", str(out)],
                   check=True, capture_output=True)
    return json.loads(out.read_text())


def pinned_text(rel: str) -> str:
    sys.path.insert(0, str(repo.ROOT / "tools" / "port"))
    import vendor
    commit = repo.pins()["decomp"]["commit"]
    return vendor._git(vendor.decomp_dir(), "show", f"{commit}:{rel}").decode("utf-8")


def disc_image(program: str) -> bytes:
    """The program's image from the disc (verified disc; SHA-1 equal to the decomp's pin)."""
    p = PROGRAMS[program]
    cache = repo.art("disc", "gba", Path(p["image"]).name)   # shared with tools/datascan.py
    want = repo.pins()["decomp"]["inputs"][p["image_pin"]]["sha1"]
    if cache.is_file() and hashlib.sha1(cache.read_bytes()).hexdigest() == want:
        return cache.read_bytes()
    import disccheck
    import disc
    iso = disccheck.require()
    d = disc.Disc(str(iso))
    data = next((d.rd(o, s) for name, o, s in d.files() if name == p["image"]), None)
    if data is None:
        sys.exit(f"gba_build: {p['image']} not on the disc")
    got = hashlib.sha1(data).hexdigest()
    if got != want:
        sys.exit(f"gba_build: {p['image']} sha1 {got}, pinned {want}")
    cache.write_bytes(data)
    return data


def parse_splits(text: str) -> dict:
    units, cur = {}, None
    for line in text.splitlines():
        if not line.strip() or line.lstrip().startswith(("#", "//")):
            continue
        if not line[0].isspace() and line.rstrip().endswith(":"):
            cur = line.strip()[:-1]
            units[cur] = []
            continue
        m = re.match(r"\s+(\.\w+)\s+start:0x([0-9A-Fa-f]+)\s+end:0x([0-9A-Fa-f]+)", line)
        if m and cur:
            units[cur].append((m.group(1), int(m.group(2), 16), int(m.group(3), 16)))
    return units


def parse_symbols(text: str) -> list[tuple[str, str, int]]:
    out = []
    for line in text.splitlines():
        m = re.match(r"(\S+) = (\.\w+):0x([0-9A-Fa-f]+);", line)
        if m:
            out.append((m.group(1), m.group(2), int(m.group(3), 16)))
    return out


def symbol_sizes(text: str) -> dict[str, int]:
    """symbols.txt's `size:0x..` per name (the last one when a name repeats)."""
    out = {}
    for line in text.splitlines():
        m = re.match(r"(\S+) = \.\w+:0x[0-9A-Fa-f]+;.*\bsize:0x([0-9A-Fa-f]+)", line)
        if m:
            out[m.group(1)] = int(m.group(2), 16)
    return out


def gen_assets(program: str, image: bytes, out: Path, pad: dict[str, int] | None = None) -> tuple[Path, dict]:
    """wasm32 assembly for the asset units: bytes from the image, symbols as labels. `pad`: symbols
    whose object is extended with zeros to that many bytes (the minigame's slots, mgr_variants.py:
    the largest any image's copy needs), each then 4-aligned."""
    pad = pad or {}
    p = PROGRAMS[program]
    splits = parse_splits(pinned_text(f"gba/config/GCCE01/{program}/splits.txt"))
    syms = parse_symbols(pinned_text(f"gba/config/GCCE01/{program}/symbols.txt"))
    lines = [f"# generated by tools/p4/gba_build.py from the disc's {Path(p['image']).name}: game data, never in git"]
    info = {}
    for unit in p["assets"]:
        for sec, start, end in splits[unit]:
            blob = image[start - 0x02000000:end - 0x02000000]
            inside = sorted((a, n) for n, s, a in syms if s == sec and start <= a < end)
            if not inside or inside[0][0] != start:
                inside.insert(0, (start, f"__asset_{unit.replace('/', '_')}_{sec[1:]}"))
            seg = f"{'.rodata' if sec == '.rodata' else '.data'}.asset_{unit.replace('/', '_')}"
            lines += [f"\t.section\t{seg},\"\",@", "\t.p2align\t2"]
            for k, (addr, name) in enumerate(inside):
                nxt = inside[k + 1][0] if k + 1 < len(inside) else end
                chunk = blob[addr - start:nxt - start]
                lines += [f"\t.globl\t{name}", f"{name}:"]
                for i in range(0, len(chunk), 32):
                    lines.append('\t.ascii\t"' + "".join(f"\\{b:03o}" for b in chunk[i:i + 32]) + '"')
                size = len(chunk)
                if pad.get(name, 0) > size:
                    lines.append(f"\t.zero\t{pad[name] - size}")
                    size = pad[name]
                lines.append(f"\t.size\t{name}, {size}")
                if name in pad:
                    lines.append("\t.p2align\t2")
            info[f"{unit}{sec}"] = {"start": f"{start:#010x}", "bytes": len(blob), "symbols": len(inside)}
    s = out / f"assets_{program}.s"
    s.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return s, info


def stage_tree(out: Path) -> Path:
    """game/gba + the data-bearing files config/pins.toml [gba_port] excluded keeps out of git (from
    the pinned checkout's objects, with their game/gba/patches/ applied) in <artifacts>, the tree the
    build compiles."""
    import gba_vendor
    stage = out / "tree"
    want = {p: (GBA / p).read_bytes() for p in gba_vendor.tree_files(GBA)}
    if gba_vendor.excluded():
        files, info = gba_vendor.excluded_files(GBA)
        if info["errors"]:
            sys.exit(f"gba_build: game/gba/patches: {info['errors']}")
        want.update(files)
    for p, b in want.items():
        dst = stage / p
        if not dst.is_file() or dst.read_bytes() != b:
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(b)
    return stage


def struct_align4_wrapper(src: Path, wrap: Path) -> Path:
    """ARM GCC 2.x's record layout for a game unit (the decomp builds them with cc1 / cc1plus, whose
    arm target has STRUCTURE_SIZE_BOUNDARY 32: every struct and union at least 4-aligned, its size a
    multiple of 4), which wasm32 clang lays out by its members (a struct of u16s 2-aligned). Measured
    on the minigame (2026-12-01): 17 of its 46 record types differ (RouteSpeed's table stride 2 vs
    the image's 4, PointData's points at +2 vs +4, ...). The unit is compiled through a wrapper
    that gives every record it defines aligned(4), a compiler rule rather than a source edit; the
    header-level effect is the same in every unit. Returns the wrapper's path."""
    # (`#pragma clang attribute` refuses `aligned`; an attribute in every struct/union specifier is
    # taken by a definition and ignored by a mere reference, -Wno-ignored-attributes)
    text = ("/* generated by tools/p4/gba_build.py: ARM GCC 2.x's STRUCTURE_SIZE_BOUNDARY 32 */\n"
            "#pragma clang diagnostic ignored \"-Wignored-attributes\"\n"
            "#define struct struct __attribute__((aligned(4)))\n"
            "#define union union __attribute__((aligned(4)))\n"
            f'#include "{src.as_posix()}"\n')
    wrap.parent.mkdir(parents=True, exist_ok=True)
    if not wrap.is_file() or wrap.read_text(encoding="utf-8") != text:
        wrap.write_text(text, encoding="utf-8")
    return wrap


def compile_unit(tc: dict, src: Path, obj: Path, includes: list[Path], defines: list[str]) -> dict:
    cxx = src.suffix == ".cpp"
    exe = tc["llvm"]["clangxx"] if cxx else tc["llvm"]["clang"]
    cmd = [exe, "--target=wasm32-unknown-unknown", "-mcpu=mvp", "-O2", "-ffreestanding", "-nostdlib",
           "-fno-builtin", "-funsigned-char", "-fno-strict-aliasing", "-fwrapv", "-fno-delete-null-pointer-checks",
           "-std=gnu++98" if cxx else "-std=gnu89", "-DTARGET_PC=1", "-DVERSION_GCCE01",
           "-fdiagnostics-format=clang", "-fno-color-diagnostics", "-c", str(src), "-o", str(obj),
           *defines, *WARN]
    for i in includes:
        cmd += ["-I", str(i)]
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    diags = []
    for line in p.stderr.splitlines():
        m = re.match(r"^(.*?):(\d+):\d+: (error|warning): (.*?)(?: \[-W([\w=-]+)[^\]]*\])?$", line)
        if m:
            diags.append({"file": Path(m.group(1)).name, "line": int(m.group(2)), "kind": m.group(3),
                          "msg": m.group(4), "flag": m.group(5) or ""})
    return {"ok": p.returncode == 0 and obj.is_file(), "diags": diags, "stderr": p.stderr if p.returncode else ""}


# wasm2c's memory accessors -> the runtime's bus (port/gba/native/w2c_mem.h defines the new ones).
W2C_PATCHES = [
    ("#define DEFINE_LOAD(name, t1, t2, t3, force_read)", "#define W2C_ORIG_DEFINE_LOAD(name, t1, t2, t3, force_read)"),
    ("#define DEFINE_STORE(name, t1, t2)", "#define W2C_ORIG_DEFINE_STORE(name, t1, t2)"),
    ("#define LOAD_DATA(m, o, i, s)", "#define W2C_ORIG_LOAD_DATA(m, o, i, s)"),
]


def image_digest(image: bytes) -> int:
    """FNV-1a 64 of the image with bytes 0-3 (the entry branch the BIOS rewrites) and the header bytes 0xA0-0xFF skipped (the game writes the game code,
    the complement, the boot tick and the channel there): port/gba/native/runtime.cpp identify()."""
    h = 0xCBF29CE484222325
    for i, b in enumerate(image):
        if i < 4 or 0xA0 <= i < 0x100 or 0x2504 <= i < 0x251C:   # the entry word the BIOS rewrites to
            # `b 0xE0`; the header; the race fix's 24 bytes
            continue
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def symbol_map(program: str, map_path: Path) -> list[tuple[int, int, int, str]]:
    """(GBA address, size, native address, name) of every RAM object (EWRAM/IWRAM .data/.bss) that
    symbols.txt names and the native link holds under the same unique name: the observation reads
    of GBA addresses (the trace's, tests', the lockstep's) translate through it. The size is the
    native object's (wasm-ld's map), the layout being the GBA's on wasm32."""
    syms = parse_symbols(pinned_text(f"gba/config/GCCE01/{program}/symbols.txt"))
    gba: dict[str, int] = {}
    dup = set()
    for n, s, a in syms:
        if s in (".data", ".bss", ".sbss", ".common") and (a >> 24) in (2, 3):
            if n in gba:
                dup.add(n)
            gba[n] = a
    native: dict[str, tuple[int, int]] = {}
    for line in map_path.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^([0-9a-f]{8})\s+[0-9a-f]+\s+([0-9a-f]+)\s+([A-Za-z_]\w*)$", line.strip())
        if m:
            n = m.group(3)
            if n in native:
                dup.add(n)
            native[n] = (int(m.group(1), 16), int(m.group(2), 16))
    out = [(gba[n], native[n][1], native[n][0], n) for n in gba if n in native and n not in dup and native[n][1]]
    return sorted(out)


def map_objects(map_path: Path) -> dict[str, tuple[int, int]]:
    """wasm-ld's map: name -> (native address, size) of every data object named once."""
    out: dict[str, tuple[int, int]] = {}
    dup = set()
    for line in map_path.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^([0-9a-f]{8})\s+[0-9a-f]+\s+([0-9a-f]+)\s+([A-Za-z_]\w*)$", line.strip())
        if m:
            if m.group(3) in out:
                dup.add(m.group(3))
            out[m.group(3)] = (int(m.group(1), 16), int(m.group(2), 16))
    return {k: v for k, v in out.items() if k not in dup}


def variant_tables(mv: dict, map_path: Path, program: str = "mgr") -> dict:
    """Per minigame image (tools/p4/mgr_variants.py): its digest, size, music players and the copies
    the runtime makes at load: {native address of the symbol's object, its GBA address in the image,
    bytes}. Every object must hold the largest copy (gen_assets' slots; sound_data.c's gSongTable is
    the same size in every image)."""
    objs = map_objects(map_path)
    out: dict = {"variants": {}, "problems": []}
    players = objs.get("gba_pc_num_music_players")
    if not players:
        out["problems"].append("no gba_pc_num_music_players in the module")
    out["players_addr"] = players[0] if players else 0
    for name, v in mv["variants"].items():
        copies = []
        for sym, (gba, size) in sorted(v["symbols"].items(), key=lambda kv: kv[1][0]):
            if sym not in objs:
                out["problems"].append(f"{name}: {sym} not in the module")
                continue
            na, ns = objs[sym]
            if size > ns:
                out["problems"].append(f"{name}: {sym} needs {size} bytes, its object has {ns}")
            copies.append((na, gba, size))
        # gba_to_native's table for this image: the program's RAM objects at this image's addresses
        # (those its code names; the others as mgr00 has them)
        ram = v.get("ram", {})
        symmap = sorted((ram.get(n, g), s, na) for g, s, na, n in symbol_map(program, map_path))
        out["variants"][name] = {"digest": v["digest"], "size": v["bytes"], "players": v["players"], "copies": copies,
                                 "bytes": sum(c[2] for c in copies), "symmap": symmap}
    return out


def variant_glue(program: str, vt: dict | None) -> str:
    """The images of the program the runtime takes (port/gba/native/runtime.cpp GbaVariant): none
    for the client; the minigame's 18 (addresses and sizes only: no game data)."""
    s = ["/* the program's images (tools/p4/mgr_variants.py): digest, size, music players, copies at load */\n"
         "struct gba_variant { unsigned long long digest; unsigned int size; unsigned short players; const char* name;\n"
         "                     unsigned int ncopies; const unsigned int (*copies)[3];\n"
         "                     unsigned int nsym; const unsigned int (*symmap)[3]; };\n"]
    if not vt:
        s.append(f"const struct gba_variant* gba_{program}_variants(size_t* n) {{ *n = 0; return NULL; }}\n"
                 f"unsigned int gba_{program}_players_addr(void) {{ return 0; }}\n")
        return "".join(s)
    rows = []
    for k, (name, v) in enumerate(vt["variants"].items()):
        s.append(f"static const unsigned int k_copies_{k}[][3] = {{\n"
                 + "".join(f"    {{0x{na:08X}u, 0x{ga:08X}u, {sz}u}},\n" for na, ga, sz in v["copies"]) + "};\n")
        s.append(f"static const unsigned int k_symmap_{k}[][3] = {{\n"
                 + "".join(f"    {{0x{g:08X}u, 0x{sz:X}u, 0x{na:08X}u}},\n" for g, sz, na in v["symmap"]) + "};\n")
        rows.append(f"    {{0x{v['digest']}ull, {v['size']}u, {v['players']}, \"{name}\", {len(v['copies'])}u, k_copies_{k}, "
                    f"{len(v['symmap'])}u, k_symmap_{k}}},\n")
    s.append("static const struct gba_variant k_variants[] = {\n" + "".join(rows) + "};\n")
    s.append(f"const struct gba_variant* gba_{program}_variants(size_t* n) {{ *n = {len(rows)}; return k_variants; }}\n"
             f"unsigned int gba_{program}_players_addr(void) {{ return 0x{vt['players_addr']:08X}u; }}\n")
    return "".join(s)


def wasm2c(wabt: dict, wasm: Path, gen: Path, program: str, image: bytes, vt: dict | None = None) -> dict:
    gen.mkdir(parents=True, exist_ok=True)
    c, h = gen / f"{program}.c", gen / f"{program}.h"
    tmp = gen / "tmp"
    tmp.mkdir(exist_ok=True)
    tc_, th_ = tmp / f"{program}.c", tmp / f"{program}.h"
    subprocess.run([wabt["wasm2c"], str(wasm), "-o", str(tc_), "-n", program], check=True)
    text = tc_.read_text(encoding="utf-8")
    for old, new in W2C_PATCHES:
        if text.count(old) != 1:
            sys.exit(f"gba_build: wasm2c output changed: {old!r} found {text.count(old)} times (pin {wabt['version']})")
        text = text.replace(old, new)
    anchor = "DEFINE_LOAD(i32_load, u32, u32, u32, FORCE_READ_INT)"
    if text.count(anchor) != 1:
        sys.exit("gba_build: wasm2c output changed: no i32_load definition")
    text = text.replace(anchor, '#include "w2c_mem.h"\n' + anchor)
    # integer division by zero: the GBA's libgcc (lib1thumb.asm Ldiv0: __udivsi3, __umodsi3, __divsi3,
    # __modsi3 call __div0, a no-op, and return 0) where wasm traps; measured: the minigame's
    # race divides by zero (the native program trapped back to "no program" mid-race)
    if text.count("TRAP(DIV_BY_ZERO)") != 3:
        sys.exit(f"gba_build: wasm2c output changed: TRAP(DIV_BY_ZERO) found {text.count('TRAP(DIV_BY_ZERO)')} times")
    text = text.replace("TRAP(DIV_BY_ZERO)", "0")
    # bulk memory never appears (-mcpu=mvp); fail loudly if it does
    for op in ("memory_fill(", "memory_copy(", "memory_init("):
        if re.search(rf"\b{re.escape(op)}&instance", text):
            sys.exit(f"gba_build: the module uses {op}: bulk memory is not routed through the bus")
    hdr = th_.read_text(encoding="utf-8")
    # the tail-call handlers of the imports (never used: no tail calls) are named by the import alone,
    # and MSVC-style /alternatename pragmas of two programs' handlers then conflict at the port's link
    text = text.replace("wasm_tailcall_w2c_env_", f"wasm_tailcall_{program}_w2c_env_")
    hdr = hdr.replace("wasm_tailcall_w2c_env_", f"wasm_tailcall_{program}_w2c_env_")
    m = re.search(r"u32 (w2c_0x5F_stack_pointer);", hdr)
    if not m:
        sys.exit("gba_build: no __stack_pointer global in the module")

    def put(path: Path, s: str) -> None:   # only when changed: the port's ninja rebuilds on mtime
        if not path.is_file() or path.read_text(encoding="utf-8") != s:
            path.write_text(s, encoding="utf-8")
    put(c, text)
    put(h, hdr)
    syms = symbol_map(program, wasm.with_suffix(".map"))
    sizes = symbol_sizes(pinned_text(f"gba/config/GCCE01/{program}/symbols.txt"))
    race = image[0x2504:0x251C] if program == "cli" else b""
    glue = gen / f"{program}_glue.c"
    put(glue,
        f"/* generated by tools/p4/gba_build.py: the runtime's view of the {program} module */\n"
        f'#include "{program}.h"\n'
        f"#include <stddef.h>\n"
        f"size_t gba_{program}_instance_size(void) {{ return sizeof(w2c_{program}); }}\n"
        f"size_t gba_{program}_memory_offset(void) {{ return offsetof(w2c_{program}, w2c_memory); }}\n"
        f"void gba_{program}_instantiate(void* m, struct w2c_env* env) {{ wasm2c_{program}_instantiate((w2c_{program}*)m, env); }}\n"
        f"void gba_{program}_free(void* m) {{ wasm2c_{program}_free((w2c_{program}*)m); }}\n"
        f"void gba_{program}_set_sp(void* m, u32 sp) {{ ((w2c_{program}*)m)->{m.group(1)} = sp; }}\n"
        f"u32 gba_{program}_get_sp(void* m) {{ return ((w2c_{program}*)m)->{m.group(1)}; }}\n"
        f"void gba_{program}_main(void* m) {{ w2c_{program}_AgbMain((w2c_{program}*)m); }}\n"
        f"void gba_{program}_intr(void* m) {{ w2c_{program}_gba_pc_intr_main((w2c_{program}*)m); }}\n"
        f"/* m4aSongNumStart(n): the A6 song oracle's start (port/gba/native/tests/song_test.cpp) */\n"
        f"void gba_{program}_song(void* m, u32 n) {{ w2c_{program}_m4aSongNumStart((w2c_{program}*)m, n); }}\n"
        f"/* a call of the program's function pointer `idx` (its table index) with argc arguments, a void\n"
        f" * function (the BIOS's calls into the program: MPlayMainHead, CgbSound; port/gba/native/mp2k.h) */\n"
        f"void gba_native_trap(int code);\n"
        f"void gba_{program}_call(void* m, u32 idx, int argc, u32 a0, u32 a1, u32 a2) {{\n"
        f"    w2c_{program}* in = (w2c_{program}*)m;\n"
        f"    const wasm_rt_funcref_t* f;\n"
        f"    if (idx >= in->w2c_T0.size || !in->w2c_T0.data[idx].func) {{ gba_native_trap(6); return; }}\n"
        f"    f = &in->w2c_T0.data[idx];\n"
        f"    switch (argc) {{\n"
        f"    case 0: ((void (*)(void*))f->func)(f->module_instance); return;\n"
        f"    case 1: ((void (*)(void*, u32))f->func)(f->module_instance, a0); return;\n"
        f"    case 2: ((void (*)(void*, u32, u32))f->func)(f->module_instance, a0, a1); return;\n"
        f"    default: ((void (*)(void*, u32, u32, u32))f->func)(f->module_instance, a0, a1, a2); return;\n"
        f"    }}\n"
        f"}}\n"
        f"unsigned long long gba_{program}_image_digest(void) {{ return 0x{image_digest(image):016X}ull; }}\n"
        f"unsigned long long gba_{program}_image_size(void) {{ return {len(image)}ull; }}\n"
        f"/* GBA address, size, native address of the RAM objects both symbol tables name (symbol_map) */\n"
        f"static const unsigned int k_symmap[][3] = {{\n"
        + "".join(f"    {{0x{g:08X}u, 0x{s:X}u, 0x{n:08X}u}},   /* {name} */\n" for g, s, n, name in syms)
        + f"    {{0, 0, 0}}\n}};\n"
        f"const unsigned int* gba_{program}_symmap(size_t* n) {{ *n = {len(syms)}; return &k_symmap[0][0]; }}\n"
        f"/* the lockstep's table: GBA address, GBA size (symbols.txt), native address, native size */\n"
        f"static const unsigned int k_symtab[][4] = {{\n"
        + "".join(f"    {{0x{g:08X}u, 0x{sizes.get(name, s):X}u, 0x{n:08X}u, 0x{s:X}u}},   /* {name} */\n"
                  for g, s, n, name in syms)
        + f"    {{0, 0, 0, 0}}\n}};\n"
        f"const unsigned int* gba_{program}_symtab(size_t* n) {{ *n = {len(syms)}; return &k_symtab[0][0]; }}\n"
        f"/* the disc image's bytes at the connection-race fix's site (0x2504, 24 bytes) */\n"
        f"static const unsigned char k_race[24] = {{{', '.join(str(b) for b in race) or '0'}}};\n"
        f"const unsigned char* gba_{program}_race_bytes(void) {{ return {'k_race' if race else 'NULL'}; }}\n"
        + variant_glue(program, vt))
    return {"c": str(c), "h": str(h), "glue": str(glue), "c_bytes": len(text), "symmap": len(syms)}


def build(program: str, worker: str) -> dict:
    """One build of a worker's program at a time (2026-12-06: the checklist's steps run at once, and
    build.py, gba_hw_tests, gba_snapshot_tests and m4a_tests each build the worker's "cli")."""
    with repo.dir_lock(repo.art("p4", "gba", worker, program, "x").parent, f"the GBA build of {worker}/{program}",
                       lambda m: print(m, file=sys.stderr, flush=True)):
        return _build(program, worker)


def _build(program: str, worker: str) -> dict:
    import presence   # wasm2c and the compile wait while a timing run on this machine asks for quiet
    presence.compile_turn(f"p4/gba_build.py {worker}/{program}", lambda m: print(m, file=sys.stderr, flush=True))
    t0 = time.perf_counter()
    p = PROGRAMS[program]
    tc = toolchain()
    import wabt as wabt_mod
    wb = wabt_mod.ensure()
    out = repo.art("p4", "gba", worker, program, "x").parent
    obj_dir = out / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    image = disc_image(program)
    # absolute link-time symbols (m4a's gNumMusicPlayers / gMaxLines: their address is the value)
    absv = {n: a for n, s, a in parse_symbols(pinned_text(f"gba/config/GCCE01/{program}/symbols.txt")) if s == ".abs"}
    defines = [*p["defines"], f"-DGBA_PC_NUM_MUSIC_PLAYERS={absv['gNumMusicPlayers']}",
               f"-DGBA_PC_MAX_LINES={absv['gMaxLines']}"]
    p = {**p, "defines": defines}
    units, objs = {}, []
    SRC = stage_tree(out)
    includes_common = [SRC / "include", SRC / "lib" / "m4a" / "include", MODULE]
    for entry in p["units"]:
        rel, oname, extra = (entry, None, []) if isinstance(entry, str) else entry
        src = SRC / rel
        incs = [src.parent, *includes_common]
        defs = [*p["defines"], *extra]
        if rel.startswith("lib/libc/"):
            incs = [src.parent, SRC / "lib" / "libc" / "include", SRC / "lib" / "ginclude"]
            defs = [*defs, *LIBC_DEFINES, *LIBC_EXTRA.get(rel, [])]
        key = oname or rel
        oname = oname or rel.replace("/", "_").rsplit(".", 1)[0]
        o = obj_dir / (oname + ".o")
        if p.get("struct_align4") and rel.startswith("src/"):
            src = struct_align4_wrapper(src, out / "wrap" / src.name)
        units[key] = compile_unit(tc, src, o, incs, defs)
        objs.append(o)
    for name in p["module"]:
        src = MODULE / name
        o = obj_dir / f"module_{Path(name).stem}.o"
        units[f"port/gba/native/module/{name}"] = compile_unit(
            tc, src, o, [MODULE, *[SRC / d for d in p.get("module_includes", ["src/cli/main"])], *includes_common],
            p["defines"])
        objs.append(o)
    failed = [u for u, r in units.items() if not r["ok"]]
    mv = None
    if p.get("variants"):
        import mgr_variants
        mv = mgr_variants.analyze()
        if mv["problems"]:
            sys.exit(f"gba_build: the minigame images: {mv['problems'][:6]}")
    asm, asset_info = gen_assets(program, image, out, mv["slots"] if mv else None)
    aobj = obj_dir / f"assets_{program}.o"
    r = subprocess.run([tc["llvm"]["clang"], "--target=wasm32-unknown-unknown", "-c", str(asm), "-o", str(aobj)],
                       capture_output=True, text=True)
    if r.returncode:
        failed.append(f"assets: {r.stderr[:2000]}")
    res = {"program": program, "worker": worker, "units": len(units), "failed": failed, "assets": asset_info}
    flags: dict[str, int] = {}
    pw = []
    for u, rr in units.items():
        for d in rr["diags"]:
            if d["kind"] == "warning":
                flags[d["flag"] or "other"] = flags.get(d["flag"] or "other", 0) + 1
                if d["flag"] in POINTER_WIDTH:
                    pw.append(f"{u}:{d['line']}: {d['msg']}")
    res["warnings"] = dict(sorted(flags.items(), key=lambda kv: -kv[1]))
    # every warning but K&R style, by site (each read once: none may change what the code means)
    res["warning_sites"] = [f"{u}:{d['line']} [{d['flag'] or 'other'}] {d['msg']}" for u, rr in units.items()
                            for d in rr["diags"] if d["kind"] == "warning" and d["flag"] not in
                            ("deprecated-non-prototype", "knr-promoted-parameter")]
    res["pointer_width_warnings"] = pw
    if failed:
        for u in failed:
            print("FAILED", u, (units.get(u, {}).get("stderr") or "")[:3000])
        res["ok"] = False
        (out / "build.json").write_text(json.dumps(res, indent=1), encoding="utf-8")
        return res
    allow = out / "imports.txt"
    imports = (MODULE / "imports.txt").read_text(encoding="utf-8").split()
    allow.write_text("\n".join(imports) + "\n", encoding="utf-8")
    wasm = out / f"{program}.wasm"
    lld = str(Path(tc["llvm"]["bin"]) / "lld-link.exe")
    cmd = [lld, "-flavor", "wasm", *map(str, objs), str(aobj), "-o", str(wasm), "--no-entry",
           f"--global-base={HOST_BASE}", f"--allow-undefined-file={allow}", f"-Map={out / (program + '.map.new')}",
           "--no-gc-sections"]
    for e in p["exports"]:
        cmd.append(f"--export={e}")
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[:5000])
        res["ok"] = False
        res["link_error"] = r.stderr[:5000]
        (out / "build.json").write_text(json.dumps(res, indent=1), encoding="utf-8")
        return res
    new, map_ = out / f"{program}.map.new", out / f"{program}.map"   # other tests read the map with no lock: never half written
    if map_.is_file() and map_.read_bytes() == new.read_bytes():
        new.unlink()
    else:
        os.replace(new, map_)
    res["wasm_bytes"] = wasm.stat().st_size
    # the module's data must leave the runtime's shadow stack room in the host region
    # (port/gba/native/runtime.cpp kHostSize 0x40000, the stack growing down from its top)
    ends = [int(a, 16) + int(s, 16) for a, s in re.findall(r"^([0-9a-f]{8})\s+[0-9a-f]+\s+([0-9a-f]+) \.(?:rodata|data|bss)\s*$",
                                                          (out / f"{program}.map").read_text(encoding="utf-8"), re.M)]
    res["data_end"] = f"{max(ends):#x}" if ends else None
    if not ends or max(ends) > HOST_BASE + 0x30000:
        res["ok"] = False
        res["error"] = f"module data ends at {res['data_end']}: over the host region's 0x30000 data limit"
        (out / "build.json").write_text(json.dumps(res, indent=1), encoding="utf-8")
        return res
    vt = variant_tables(mv, out / f"{program}.map", program) if mv else None
    if vt and vt["problems"]:
        res["ok"] = False
        res["error"] = f"variant slots: {vt['problems'][:6]}"
        (out / "build.json").write_text(json.dumps(res, indent=1), encoding="utf-8")
        return res
    if vt:
        res["variants"] = {k: {"players": v["players"], "copies": len(v["copies"]), "bytes": v["bytes"]} for k, v in vt["variants"].items()}
    res["gen"] = wasm2c(wb, wasm, out / "gen", program, image, vt)
    res["ok"] = True
    res["seconds"] = round(time.perf_counter() - t0, 1)
    (out / "build.json").write_text(json.dumps(res, indent=1), encoding="utf-8")
    return res


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--program", default="cli", choices=sorted(PROGRAMS))
    ap.add_argument("--worker", default=os.environ.get("FFCC_WORKER") or repo.checkout_worker())
    ap.add_argument("--json")
    a = ap.parse_args()
    r = build(a.program, a.worker)
    print(json.dumps({k: v for k, v in r.items() if k not in ("assets",)}, indent=1)[:4000])
    if a.json:
        Path(a.json).write_text(json.dumps(r, indent=1), encoding="utf-8")
    return 0 if r.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
