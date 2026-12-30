"""Generate the `.pdt` parameter swap schemas: port/dm/pdt_schema.{h,cpp}.

    python -I tools/port/gen_pdt_schema.py [--worker NAME] [--check] [--json OUT]

A `.pdt` part blob holds, per program stage, a run of parameter records that the program reads in
place every frame (`_pppCtrlTable::m_unk8` -> the per-stage slot, advanced by `m_workOffset` bytes
whenever the next record's leading s32 frame id is reached: src/pppPart.cpp `_pppDeadPart`). This
tool derives, for every one of the 159 program slots, which struct those records are and how to swap
it from GameCube to host byte order:

  1. the slot table: `pppSysProgTbl` in game/include/ffcc/pppfunctbl.h (source, never DOL bytes):
     each slot's frame (operation) and render functions;
  2. each function's second parameter type, from its definition in game/src/*.cpp (or a declaration
     in game/include) -- the struct the record is read as;
  3. that struct's layout: clang's record-layout dump (`-fdump-record-layouts-complete -canonical`)
     of the defining unit, compiled with the port's flags (the worker's build/game.rsp, so
     tools/port/build.py must have run for --worker): field offsets and canonical types, nested
     structs, bases and arrays expanded to leaves;
  4. a byte map per slot: the frame and render views merged (a named field beats a pad/unk field;
     two named fields of different widths at one offset are reported as conflicts), then runs of
     2-, 4- or 8-byte swaps. Bytes (u8/char) and pad arrays are left as they are.

Self-checks (exit 1 on failure, listed in the JSON): every slot has a schema, is graph-id only (no
parameter struct: the 4-byte frame id every record starts with is still swapped), or is unused (no
function); every schema's struct has no pointer member (a pointer would make the x64 layout differ
from the GameCube one); every schema's size equals the decomp's own `STATIC_ASSERT(sizeof(T) == N)`
where one exists, and every asserted `offsetof` matches. A few fixed `.pdt` structs
(`_pppFieldParticleData`) are generated the same way.

--check  regenerate in memory, exit 1 if the committed files differ.
--json   {"ok", "slots": {"total", "schema", "graph_id_only", "unused"}, "schemas", "types": [..],
          "conflicts": [..], "pointer_types": [..], "asserts": {"checked", "failed": [..]},
          "unresolved": [..], "stale": bool}
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/
import repo  # noqa: E402

ROOT = repo.ROOT
GAME = ROOT / "game"
OUT_H = ROOT / "port" / "dm" / "pdt_schema.h"
OUT_CPP = ROOT / "port" / "dm" / "pdt_schema.cpp"
CLANG_REL = Path("toolchain") / "llvm-23.1.5" / "bin" / "clang++.exe"
NSLOTS = 159
# fixed .pdt structs read in place (besides the program parameters), with the unit that defines them
FIXED = {"_pppFieldParticleData": "src/partMng.cpp"}
WEAK_NAME = re.compile(r"(pad|unk|reserved|dummy)", re.I)
FRAME_ID = "__frame_id"

LEAF = {
    "float": 4, "int": 4, "unsigned int": 4, "long": 4, "unsigned long": 4,
    "short": 2, "unsigned short": 2, "char": 1, "signed char": 1, "unsigned char": 1, "bool": 1,
    "long long": 8, "unsigned long long": 8, "double": 8,
}


# --- 1. the slot table ------------------------------------------------------------------------------
def slot_table() -> list[dict]:
    src = (GAME / "include/ffcc/pppfunctbl.h").read_text(encoding="utf-8", errors="replace")
    body = src[src.index("pppProg pppSysProgTbl[159] = {"):]
    entries = re.findall(r"\{\s*\(char\s*\*\)\"(\w+)\"\s*,(.*?)\}", body, re.S)
    if len(entries) != NSLOTS:
        raise SystemExit(f"pppSysProgTbl: {len(entries)} entries, expected {NSLOTS}")
    out = []
    for i, (name, rest) in enumerate(entries):
        f = [x.strip() for x in rest.split(",")]
        fn = [(re.search(r"PPP_\w+\((\w+)\)", x) or [None, None])[1] for x in f]
        # fields after the name: unkPtr, op, render, init, unk14, unk18, con, con2, con3, des
        out.append({"slot": i, "name": name, "op": fn[1], "render": fn[2]})
    return out


# --- 2. parameter types -----------------------------------------------------------------------------
def sources() -> dict[str, str]:
    out = {}
    for p in sorted((GAME / "src").glob("*.cpp")) + sorted((GAME / "include").rglob("*.h")):
        if p.is_file():
            out[p.relative_to(GAME).as_posix()] = p.read_text(encoding="utf-8", errors="replace")
    return out


def param_type(fn: str, srcs: dict[str, str]) -> tuple[str | None, str | None]:
    """(2nd parameter's type name or None, the .cpp defining fn)."""
    pat = re.compile(r"\bvoid\s+" + re.escape(fn) + r"\s*\(([^)]*)\)\s*(\{|;)")
    defn = decl = None
    for rel, text in srcs.items():
        for m in pat.finditer(text):
            if m.group(2) == "{" and rel.startswith("src/"):
                defn = defn or (rel, m.group(1))
            else:
                decl = decl or (rel, m.group(1))
    hit = defn or decl
    if hit is None:
        raise SystemExit(f"no declaration of {fn}")
    params = [p.strip() for p in hit[1].split(",")]
    unit = defn[0] if defn else None
    if len(params) < 2:
        return None, unit
    t = re.sub(r"\b(struct|class|const)\b", "", params[1])
    t = re.sub(r"\*.*$", "", t).strip()
    return (t or None), unit


def typedef_target(t: str, srcs: dict[str, str]) -> str:
    """`typedef [struct] X T;` -> X (the layout dump prints canonical names)."""
    for text in srcs.values():
        m = re.search(r"typedef\s+(?:struct\s+|class\s+)?(\w+)\s+" + re.escape(t) + r"\s*;", text)
        if m:
            return m.group(1)
    return t


def cast_types(fn: str, unit: str, srcs: dict[str, str]) -> list[str]:
    """Types the function's body casts its second parameter to (`(T*)data`, `reinterpret_cast<T*>(data)`,
    `static_cast<T*>(data)`): the struct really read when the signature's type is opaque."""
    text = srcs[unit]
    m = re.search(r"\bvoid\s+" + re.escape(fn) + r"\s*\(([^)]*)\)\s*\{", text)
    if not m:
        return []
    params = [p.strip() for p in m.group(1).split(",")]
    if len(params) < 2:
        return []
    name = re.search(r"\*\s*(\w+)\s*$", params[1])   # an unnamed parameter can't be cast
    if not name:
        return []
    pname = name.group(1)
    body_end = text.find("\n}", m.end())
    body = text[m.end():body_end if body_end > 0 else len(text)]
    out = []
    for cm in re.finditer(r"\(\s*(?:struct\s+|const\s+)*(\w+)\s*\*\s*\)\s*" + re.escape(pname) + r"\b", body):
        out.append(cm.group(1))
    for cm in re.finditer(r"_cast<\s*(?:struct\s+|const\s+)*(\w+)\s*\*\s*>\s*\(\s*" + re.escape(pname) + r"\s*\)", body):
        out.append(cm.group(1))
    return [t for t in dict.fromkeys(out) if t not in ("u8", "char", "void", "s32", "u32", "int", "float", "f32")]


# --- 3. layouts -------------------------------------------------------------------------------------
LINE = re.compile(r"^\s*(\d+)(?::(\d+)-(\d+))?\s*\|(\s*)(.*?)\s*$")


def dump_layouts(unit: str, rsp: Path, clang: Path) -> dict[str, dict]:
    cmd = [str(clang), f"@{rsp}", "-fsyntax-only", "-w", "-Xclang", "-fdump-record-layouts-complete",
           "-Xclang", "-fdump-record-layouts-canonical", str(GAME / unit)]
    r = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    recs: dict[str, dict] = {}
    for block in r.stdout.split("*** Dumping AST Record Layout")[1:]:
        lines = [ln.rstrip("\r") for ln in block.strip("\r\n").splitlines()]
        m = LINE.match(lines[0])
        if not m:
            continue
        head = m.group(5)
        size = re.search(r"sizeof=(\d+)", block)
        rows = []
        for ln in lines[1:]:
            mm = LINE.match(ln)
            if not mm:
                continue
            rows.append((int(mm.group(1)), mm.group(2) is not None, len(mm.group(4)) // 2, mm.group(5)))
        name = re.sub(r"^(struct|class|union)\s+", "", head)
        recs.setdefault(name, {"size": int(size.group(1)) if size else None, "rows": rows,
                               "union": head.startswith("union")})
    if not recs:
        raise SystemExit(f"no layouts from {unit} (rc {r.returncode}): {r.stderr[-800:]}")
    return recs


def split_decl(text: str) -> tuple[str, list[int], str]:
    """'unsigned char[4][2] m_x' -> ('unsigned char', [4, 2], 'm_x')."""
    m = re.match(r"^(.*?)((?:\[\d+\])*)\s+(\S+)$", text)
    if not m:
        return text, [], ""
    dims = [int(x) for x in re.findall(r"\[(\d+)\]", m.group(2))]
    return m.group(1).strip(), dims, m.group(3)


def leaves(recs: dict, name: str, base: int, prefix: str, out: list, problems: list, depth=0):
    """Flatten a record into (offset, width, name) leaves; width 1 = no swap."""
    rec = recs.get(name)
    if rec is None:
        problems.append(f"{prefix or name}: no layout for {name}")
        return
    rows = rec["rows"]
    for i, (off, bitf, ind, text) in enumerate(rows):
        nxt = rows[i + 1][2] if i + 1 < len(rows) else 0
        if nxt > ind:
            continue   # a nested record or base the dump expands in place: its members follow
        typ, dims, fname = split_decl(text)
        if fname == "(base)" or "(unnamed" in text or "(anonymous" in text:
            continue   # an empty base or member record: no bytes to swap
        if bitf:
            # a bitfield: its storage unit's width from the type; reversal is the header's business
            w = LEAF.get(typ, 4)
            if w > 1:
                problems.append(f"{prefix}{fname}: multi-byte bitfield ({typ})")
            out.append((base + off, 1, prefix + fname))
            continue
        count = 1
        for d in dims:
            count *= d
        if "*" in typ or "(" in typ:
            problems.append(f"POINTER {prefix}{fname}: {typ}")
            out.append((base + off, 8, prefix + fname))
            continue
        if typ.startswith("enum "):
            w = 4
        elif typ in LEAF:
            w = LEAF[typ]
        else:
            sub = re.sub(r"^(struct|class|union)\s+", "", typ)
            if sub in recs and recs[sub]["size"]:
                esz = recs[sub]["size"]
                for k in range(count):
                    leaves(recs, sub, base + off + k * esz, f"{prefix}{fname}.", out, problems, depth + 1)
                continue
            problems.append(f"{prefix}{fname}: unknown type {typ}")
            continue
        for k in range(count):
            out.append((base + off + k * w, w, prefix + fname + ("[]" if count > 1 and w == 1 else "")
                        + ("#f" if typ in ("float", "double") else "")))


def byte_map(fields: list, size: int, used: set[str] | None = None) -> tuple[list, list]:
    """Merge leaves (several views: frame and render types, union members) into one swap per byte.

    Each leaf gets a strength: 2 if the programs' own units access it (`->name` / `.name`), 1 if it is
    a named field, 0 for pad/unk names and byte arrays. Where leaves overlap with different shapes, the
    stronger wins, then the wider; two accessed leaves of different shapes are reported."""
    used = used or set()

    def strength(name, w):
        leaf = name.split(".")[-1].removesuffix("#f").removesuffix("[]")
        if leaf == FRAME_ID:
            return 3
        if leaf in used:
            return 2
        if WEAK_NAME.search(leaf) or (w == 1 and name.endswith("[]")):
            return 0
        return 1

    conflicts = []
    chosen: dict[int, tuple[int, str, int]] = {}   # start -> (width, name, strength)
    owner = [None] * (size + 8)

    def take(off, w, name, st):
        chosen[off] = (w, name, st)
        for b in range(off, min(off + w, len(owner))):
            owner[b] = off

    for off, w, name in sorted(fields, key=lambda f: (f[0], -f[1])):
        st = strength(name, w)
        hits = {owner[b] for b in range(off, min(off + w, len(owner))) if owner[b] is not None}
        if not hits:
            take(off, w, name, st)
            continue
        if len(hits) == 1 and next(iter(hits)) == off and chosen[off][0] == w:
            if st > chosen[off][2]:
                chosen[off] = (w, name, st)
            continue
        old = [(h, chosen[h]) for h in hits]
        old_st = max(c[2] for _, c in old)
        replace = st > old_st or (st == old_st and w > max(c[0] for _, c in old))
        if st == 2 and old_st == 2:
            conflicts.append(f"{name}:{w} vs " + ", ".join(f"{c[1]}:{c[0]}" for _, c in old)
                             + (" (kept the wider)" if replace else " (kept the first)"))
        if replace:
            for h, _ in old:
                del chosen[h]
            for b in range(len(owner)):
                if owner[b] in hits:
                    owner[b] = None
            take(off, w, name, st)
    runs = []
    for off in sorted(chosen):
        w = chosen[off][0]
        flt = int(chosen[off][1].endswith("#f"))
        if w == 1:
            continue
        if runs and runs[-1][1] == w and runs[-1][3] == flt and runs[-1][0] + runs[-1][1] * runs[-1][2] == off:
            runs[-1][2] += 1
        else:
            runs.append([off, w, 1, flt])
    return runs, list(dict.fromkeys(conflicts))


def accessed_names(texts) -> set[str]:
    """Every identifier a unit reaches through `->` or `.` (the members its code reads or writes)."""
    out = set()
    for t in texts:
        out.update(re.findall(r"(?:->|\.)\s*([A-Za-z_]\w*)", t))
    return out


# --- asserts ----------------------------------------------------------------------------------------
def decomp_asserts(srcs: dict[str, str]) -> dict[str, dict]:
    out: dict[str, dict] = {}
    for rel, text in srcs.items():
        for m in re.finditer(r"STATIC_ASSERT\(\s*sizeof\(\s*(\w+)\s*\)\s*==\s*(0x[0-9A-Fa-f]+|\d+)\s*\)", text):
            out.setdefault(m.group(1), {"size": None, "offsets": {}})["size"] = int(m.group(2), 0)
        for m in re.finditer(r"\(\s*sizeof\(\s*(\w+)\s*\)\s*==\s*(0x[0-9A-Fa-f]+|\d+)\s*\)\s*\?\s*1\s*:\s*-1", text):
            out.setdefault(m.group(1), {"size": None, "offsets": {}})["size"] = int(m.group(2), 0)
        for m in re.finditer(r"offsetof\(\s*(\w+)\s*,\s*([\w.\[\]]+)\s*\)\s*==\s*(0x[0-9A-Fa-f]+|\d+)", text):
            out.setdefault(m.group(1), {"size": None, "offsets": {}})["offsets"][m.group(2)] = int(m.group(3), 0)
    return out


def direct_offset(rec: dict, field: str):
    for off, _bf, ind, text in rec["rows"]:
        if ind == 1 and split_decl(text)[2] == field:
            return off
    return None


# --- emit -------------------------------------------------------------------------------------------
HDR = """// GENERATED by tools/port/gen_pdt_schema.py from game/ (pppSysProgTbl, the program functions'
// parameter types, clang's record layouts): do not edit. The `.pdt` parameter swap
// schemas; the swap itself is port/dm/pdt_schema_swap.cpp.
"""


def emit(slots, schemas, fixed) -> tuple[str, str]:
    h = [HDR, "#ifndef FFCC_PORT_DM_PDT_SCHEMA_H", "#define FFCC_PORT_DM_PDT_SCHEMA_H", "",
         "#ifdef __cplusplus", 'extern "C" {', "#endif", "",
         "// one run of `count` big-endian elements of `width` bytes (2, 4 or 8) at byte `off` of a record;\n"
         "// flt: the elements are floats (the test's plausibility check)",
         "typedef struct PdtRun { unsigned short off; unsigned char width; unsigned char flt; unsigned short count; } PdtRun;",
         "typedef struct PdtSchema { const char* name; unsigned short size; unsigned short nruns; const PdtRun* runs; } PdtSchema;",
         "// kind: 0 unused slot (no function), 1 graph id only (no parameter struct), 2 schema",
         "typedef struct PdtSlot { const char* prog; short schema; unsigned char kind; unsigned char pad; } PdtSlot;",
         "", f"#define PDT_PROG_SLOTS {NSLOTS}",
         f"#define PDT_SCHEMA_COUNT {len(schemas)}", "",
         "extern const PdtSchema pdt_schemas[PDT_SCHEMA_COUNT];",
         "extern const PdtSlot pdt_slots[PDT_PROG_SLOTS];"]
    for fname in fixed:
        h.append(f"extern const PdtSchema pdt_fixed_{fname.strip('_')};")
    h += ["",
          "// Swap a whole PDTS chunk (the _pppDataHead, its field particles, cache-chunk offset table, shape",
          "// groups and their vertex indices, and every part blob) from GameCube to host order, in place.",
          "// Run once, at load, before pppInitData relocates it. Returns 0, or a negative error (bounds).",
          "typedef struct PdtSwapStats {",
          "    unsigned parts, sets, stages, records, bytes_swapped, unknown_records, schema_mismatch;",
          "    unsigned bad_slot, bad_bounds;",
          "    unsigned unmarked_nonzero;   // nonzero bytes outside every known region (left as they are)",
          "    unsigned record_bytes_kept;  // nonzero record bytes no schema run swaps (u8 fields, pads, tails)",
          "    unsigned stride_vs_schema[PDT_PROG_SLOTS];   // per slot: 0 unseen, else stride seen (last)",
          "} PdtSwapStats;",
          "// test hook (tools/port/pdt_tests.py's second control): 1 = swap the structure, leave the records",
          "extern int pdt_swap_test_skip_records;",
          "int pdt_swap_pdts(void* pdts, unsigned size, PdtSwapStats* stats);",
          "// one part blob (a cache chunk: header, program lists, set chain, stage tables, parameters)",
          "int pdt_swap_part(void* blob, unsigned size, PdtSwapStats* stats);",
          "// a `.pan`/SSET ANIM block (pppShapeAnimData, its frames and tagOAN3_SHAPE tables), in place",
          "int pdt_swap_shape_anim(void* anim, unsigned size);",
          "", "#ifdef __cplusplus", "}", "#endif", "#endif  // FFCC_PORT_DM_PDT_SCHEMA_H", ""]
    c = [HDR, '#include "pdt_schema.h"', ""]
    for i, s in enumerate(schemas):
        runs = ", ".join(f"{{{o}, {w}, {f}, {n}}}" for o, w, n, f in s["runs"]) or "{0, 0, 0, 0}"
        c.append(f"static const PdtRun r{i}[] = {{{runs}}};  // {s['name']} ({', '.join(s['types'])})")
    c.append("")
    c.append("const PdtSchema pdt_schemas[PDT_SCHEMA_COUNT] = {")
    for i, s in enumerate(schemas):
        c.append(f'    {{"{s["name"]}", {s["size"]}, {len(s["runs"])}, r{i}}},')
    c.append("};")
    c.append("")
    c.append("const PdtSlot pdt_slots[PDT_PROG_SLOTS] = {")
    for s in slots:
        c.append(f'    {{"{s["name"]}", {s["schema"]}, {s["kind"]}, 0}},  // {s["slot"]}')
    c.append("};")
    for fname, s in fixed.items():
        runs = ", ".join(f"{{{o}, {w}, {f}, {n}}}" for o, w, n, f in s["runs"])
        c.append("")
        c.append(f"static const PdtRun fixed_{fname.strip('_')}[] = {{{runs}}};")
        c.append(f'const PdtSchema pdt_fixed_{fname.strip("_")} = {{"{fname}", {s["size"]}, {len(s["runs"])}, fixed_{fname.strip("_")}}};')
    c.append("")
    return "\n".join(h), "\n".join(c)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--worker", default=repo.checkout_worker())
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--json", type=Path)
    a = ap.parse_args(argv)
    rsp = repo.artifacts() / "port" / a.worker / "build" / "game.rsp"
    clang = repo.artifacts() / CLANG_REL
    if not rsp.is_file():
        raise SystemExit(f"missing {rsp}: run tools/port/build.py --worker {a.worker} first")
    srcs = sources()
    asserts = decomp_asserts(srcs)
    slots = slot_table()
    layout_cache: dict[str, dict] = {}

    def layouts(unit):
        if unit not in layout_cache:
            layout_cache[unit] = dump_layouts(unit, rsp, clang)
        return layout_cache[unit]

    schemas: list[dict] = []
    by_key: dict[tuple, int] = {}
    conflicts, pointer_types, unresolved, failed_asserts, problems_all = [], [], [], [], []
    checked = 0
    types_seen: dict[str, dict] = {}

    def type_leaves(tname, unit):
        recs = layouts(unit)
        out, problems = [], []
        leaves(recs, tname, 0, "", out, problems)
        rec = recs.get(tname)
        return out, problems, rec

    # the layout dumps, 8 units at a time (one clang run each)
    units = set(FIXED.values())
    for s in slots:
        for role in ("op", "render"):
            if s[role]:
                u = param_type(s[role], srcs)[1]
                if u:
                    units.add(u)
    with ThreadPoolExecutor(8) as ex:
        for u, recs in zip(sorted(units), ex.map(lambda u: dump_layouts(u, rsp, clang), sorted(units))):
            layout_cache[u] = recs

    for s in slots:
        views = []
        for role in ("op", "render"):
            fn = s[role]
            if not fn:
                continue
            t, unit = param_type(fn, srcs)
            s[role + "_type"] = t
            if t is None:
                continue
            if unit is None:
                unresolved.append(f"{s['name']}: {fn} has no definition in game/src")
                continue
            recs = layouts(unit)
            casts = [c for c in cast_types(fn, unit, srcs) if c in recs]
            views += [(c, unit) for c in casts]
            t = typedef_target(t, srcs)
            if t not in recs:
                if casts or t in ("pppNoStep",) or not re.search(r"(struct|class)\s+" + re.escape(t) + r"\s*(:[^{;]*)?\{",
                                                                 "".join(srcs.values())):
                    continue   # an opaque type (pppNoStep, or one the body casts away): the casts' views
                unresolved.append(f"{s['name']}: {t} has no layout in {unit}")
                continue
            views.append((t, unit))
        if not s["op"] and not s["render"]:
            s["kind"], s["schema"] = 0, -1
            continue
        if not views:
            s["kind"], s["schema"] = 1, -1
            continue
        fields, size = [], 0
        for t, unit in views:
            out, problems, rec = type_leaves(t, unit)
            fields += out
            size = max(size, rec["size"])
            ptr = [p for p in problems if p.startswith("POINTER")]
            if ptr:
                pointer_types.append(f"{t}: {ptr}")
            problems_all += [f"{t}: {p}" for p in problems if not p.startswith("POINTER")]
            info = types_seen.setdefault(t, {"type": t, "unit": unit, "size": rec["size"], "slots": []})
            info["slots"].append(s["slot"])
            if t in asserts and "checked" not in info:
                info["checked"] = True
                want = asserts[t]
                if want["size"] is not None:
                    checked += 1
                    if want["size"] != rec["size"]:
                        failed_asserts.append(f"sizeof({t}) = {rec['size']}, decomp asserts {want['size']}")
                for f, v in want["offsets"].items():
                    got = direct_offset(rec, f)
                    if got is None:
                        continue
                    checked += 1
                    if got != v:
                        failed_asserts.append(f"offsetof({t}, {f}) = {got}, decomp asserts {v}")
        # every record starts with the s32 frame id the framework itself reads (pppPart.cpp)
        fields.append((0, 4, FRAME_ID))
        units = {u for _, u in views}
        runs, conf = byte_map(fields, size, accessed_names(srcs[u] for u in units))
        conflicts += [f"slot {s['slot']} {s['name']}: {c}" for c in conf]
        key = (size, tuple(map(tuple, runs)))
        name = "+".join(dict.fromkeys(t for t, _ in views))
        if key not in by_key:
            by_key[key] = len(schemas)
            schemas.append({"name": name, "size": size, "runs": runs, "types": [name]})
        elif name not in schemas[by_key[key]]["types"]:
            schemas[by_key[key]]["types"].append(name)
        s["kind"], s["schema"] = 2, by_key[key]

    fixed = {}
    for fname, unit in FIXED.items():
        out, problems, rec = type_leaves(fname, unit)
        runs, conf = byte_map(out, rec["size"], accessed_names(srcs[u] for u in ("src/partMng.cpp", "src/pppPart.cpp")))
        fixed[fname] = {"size": rec["size"], "runs": runs}
        conflicts += [f"{fname}: {c}" for c in conf]
        if [p for p in problems if p.startswith("POINTER")]:
            pointer_types.append(fname)
        want = asserts.get(fname)
        if want:
            for f, v in want["offsets"].items():
                got = direct_offset(rec, f)
                if got is not None:
                    checked += 1
                    if got != v:
                        failed_asserts.append(f"offsetof({fname}, {f}) = {got}, decomp asserts {v}")
        if rec["size"] != 0x60:
            failed_asserts.append(f"sizeof({fname}) = {rec['size']}, GameCube 0x60")

    h_text, c_text = emit(slots, schemas, fixed)
    stale = False
    if a.check:
        def lf(p):
            return p.read_bytes().decode("utf-8").replace("\r\n", "\n") if p.is_file() else None
        stale = lf(OUT_H) != h_text or lf(OUT_CPP) != c_text
    else:
        OUT_H.write_text(h_text, encoding="utf-8", newline="\n")
        OUT_CPP.write_text(c_text, encoding="utf-8", newline="\n")
    counts = {"total": len(slots), "schema": sum(s["kind"] == 2 for s in slots),
              "graph_id_only": sum(s["kind"] == 1 for s in slots), "unused": sum(s["kind"] == 0 for s in slots)}
    ok = (counts["schema"] + counts["graph_id_only"] + counts["unused"] == NSLOTS and not unresolved
          and not pointer_types and not failed_asserts and not stale)
    res = {"ok": ok, "slots": counts, "schemas": len(schemas), "param_types": len(types_seen),
           "types": sorted(types_seen.values(), key=lambda t: t["type"]),
           "slot_table": [{k: s.get(k) for k in ("slot", "name", "op", "render", "op_type", "render_type",
                                                 "kind", "schema")} for s in slots],
           "conflicts": conflicts, "pointer_types": pointer_types, "problems": problems_all,
           "asserts": {"checked": checked, "failed": failed_asserts}, "unresolved": unresolved,
           "fixed": {k: v["size"] for k, v in fixed.items()}, "stale": stale}
    print(f"gen_pdt_schema: {'OK' if ok else 'FAIL'}: slots {counts}, {len(schemas)} schemas from "
          f"{len(types_seen)} parameter types, {len(conflicts)} view conflicts, {len(pointer_types)} with "
          f"pointers, asserts {checked} checked / {len(failed_asserts)} failed, {len(unresolved)} unresolved"
          + (", STALE" if stale else ""))
    for x in unresolved + pointer_types + failed_asserts:
        print("  " + x)
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        a.json.write_text(json.dumps(res, indent=1), encoding="utf-8")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
