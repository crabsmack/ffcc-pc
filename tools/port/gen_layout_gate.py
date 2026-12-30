"""Generate the GameCube layout gate from the pinned decomp's STATIC_ASSERTs.

    python -I tools/port/gen_layout_gate.py [--check] [--json OUT]

The decomp states the GameCube layout of its structs as `STATIC_ASSERT(expr == value);` lines, which
compile to nothing outside CodeWarrior. For the types whose layout is load-bearing on x64 (read
 in place from a file, placed at `.pdt`-given offsets, the
`.cfd` row overlays, the `.pdt` parameter blocks, the memory-card image) this writes them out as

    GC_LAYOUT_ASSERT(Type, expr, expected);   ->  static_assert((expr) == (expected), "GC_LAYOUT:Type")

(the macro is port/dm/gc_layout.h), so the native build fails, with `GC_LAYOUT:` in the message, when
one of those types stops having its GameCube layout. Every other STATIC_ASSERT (runtime types, which
may grow) stays GameCube-only.

Where each assert goes:
  port/dm/layout_gate.cpp   asserts on types a game header defines: the file #includes the headers;
  port/dm/gate/<unit>.inc   asserts on types only a .cpp defines (file-local structs and typedefs): the
                            unit includes its .inc at its end, under `#if TARGET_PC` (one guarded line).
Asserts are read from the pin (git objects, as tools/port/vendor.py does), so excluded files
(src/memorycard.cpp) count too; `offsetof` is emitted as `__builtin_offsetof` (the decomp's macro is
a null-pointer expression, not a constant one for clang).

--check  regenerates in memory and exits 1 if the committed files differ (stale gate).
--json   {"ok", "types", "asserts", "by_category": {cat: [types, asserts]}, "files": [..], "units": [..],
          "stale": [..]}
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/
sys.path.insert(0, str(Path(__file__).resolve().parent))       # tools/port/
import repo  # noqa: E402
import vendor  # noqa: E402

PORT_DM = repo.ROOT / "port" / "dm"

# K3's gate (artifacts/p1/datamodel/q2q5/gate_types.tsv): 62 names, 390 asserts. Names are the ones the
# assert lines use (a typedef alias counts under its own name, as K3 counted).
GATE = {
    "CCaravanWork::CLetterWork": "card", "Mc::CharaDat": "card", "Mc::SaveDat": "card",
    "_pppCtrlTable": "disc", "_pppDataHead": "disc", "_pppProgSetDef": "disc", "pppShapeGroupRaw": "disc",
    "CCombi2": "cfd", "CCombi2Set": "cfd", "CGame::CBossArtifactStage": "cfd", "CMonAiAction": "cfd",
    "CRomData": "cfd", "CRomLetterWork": "cfd", "CRomWork": "cfd", "SAtkRec": "cfd", "SCharaItemRow": "cfd",
    "SChargeRec": "cfd", "SItemFlatRow": "cfd", "SPartyAnimRow": "cfd",
    "PDrawMdl": "pdt-param", "PDrawMdlTs": "pdt-param", "PRyjMegaBirthModel": "pdt-param",
    "PppLightStep": "pdt-param", "pppLerpPosStep": "pdt-param", "pppVertexAttendStep": "pdt-param",
    "pppYmDrawMdlTexAnmStep": "pdt-param",
    "ChangeTexWork": "work", "EmissionState": "work", "LocationTitle2Work": "work", "LocationTitleWork": "work",
    "VCharaBreak": "work", "VMana2": "work", "VRain": "work", "VScreenBreak": "work", "VYmMana": "work",
    "VYmMegaBirthShpTail2": "work", "VYmMegaBirthShpTail3": "work", "YmMeltWork": "work",
    "YmTracer2Work": "work", "YmTracerWork": "work", "_pppPObject": "work", "pppBlurCharaWork": "work",
    "pppColumFrameWork": "work", "pppKeShpTail2X": "work", "pppKeShpTail3X": "work",
    "pppParMatrixWork": "work", "pppYmChangeTexState": "work",
    "struct pppKeShpTail2X": "work", "struct pppKeShpTail3X": "work",
    "CharaBreakWork": "work", "CoronaVecWork": "work", "CoronaWork": "work", "KeShpTail3XWork": "work",
    "KeShpTailWork": "work", "LensFlareWork": "work", "MiasmaFrameWork": "work", "MiasmaRadiusWork": "work",
    "PppLightWork": "work", "VColor": "work", "pppColumPositionWork": "work", "pppIVECTOR4": "work",
    "pppYmDrawMdlTexAnmWork": "work",
}
# Grown past K3's 390 (the gated set may grow, never shrink; W7, 2026-11-27), each checked at its uses:
#  - `.pdt` step parameters read in place (`static_cast<pppMana2Step*>(step)`, `pppFrameX(obj, PX* step,
#    ...)`), which K3's name list missed: they are the same kind as its 7 pdt-param types;
#  - `_pppFieldParticleData`, read in place after the `.pdt` head (src/partMng.cpp:3340-3341), and
#    `pppShapeAnimData`, the shape file's animation block (`(pppShapeAnimData*)shapeSt->m_animData`,
#    src/pppDrawShape.cpp:33);
#  - the three program typedefs of `_pppPObject` whose assert is its work-area offset (0x80).
# Not gated: K3's "disc?" types. RedSound's `Red*DATA` are driver state (arrays sized
# `REDSOUND_*_COUNT`, src/RedSound/RedDriver.cpp:810-817; RedVoiceDATA holds pointers) and the `.pdt`
# programs' `*_DATA` are pppMemAlloc'd particle arrays (src/pppRain.cpp:204, src/pppBreathModel.cpp:508).
GROWN = {
    "PScreenBreak": "pdt-param", "PYmMegaBirthShpTail2": "pdt-param", "PYmMegaBirthShpTail3": "pdt-param",
    "PYmMelt": "pdt-param", "pppMana2Step": "pdt-param", "pppYmManaStep": "pdt-param",
    "_pppFieldParticleData": "disc", "pppShapeAnimData": "disc",
    "pppLaser": "work", "pppYmLaser": "work", "pppConstrainCameraDir": "work",
}
ALL = {**GATE, **GROWN}
# Asserts the port adds where the pin states none (the gate may grow, never shrink): aliases of the
# GC-layout types, each found at a boot crash. (type, category, defining header, lhs, rhs, why)
PORT_ASSERTS = [
    # `u8 _pad0[0xC]; s32* m_serializedDataOffsets;` views of _pppCtrlTable (row 70:
    # pppRyjMegaBirthCon read the pointer at 0x10 on x64)
    ("PRyjMegaBirthOffsets", "disc", "include/ffcc/pppRyjMegaBirth.h",
     "__builtin_offsetof(PRyjMegaBirthOffsets, m_serializedDataOffsets)", "0xC", "alias of _pppCtrlTable"),
    ("PRyjMegaBirthOffsets", "disc", "include/ffcc/pppRyjMegaBirth.h",
     "sizeof(PRyjMegaBirthOffsets)", "0x10", "alias of _pppCtrlTable"),
    ("PRyjMegaBirthModelOffsets", "disc", "include/ffcc/pppRyjMegaBirthModel.h",
     "__builtin_offsetof(PRyjMegaBirthModelOffsets, m_serializedDataOffsets)", "0xC", "alias of _pppCtrlTable"),
    ("PRyjMegaBirthModelOffsets", "disc", "include/ffcc/pppRyjMegaBirthModel.h",
     "sizeof(PRyjMegaBirthModelOffsets)", "0x10", "alias of _pppCtrlTable"),
    # work blocks at .pdt-given offsets in _pppPObject::m_workArea, followed by the step slots
    # (row 70: VRyjMegaBirth was 0x60 on x64 and its constructor zeroed the slots)
    ("VRyjMegaBirth", "work", "include/ffcc/pppRyjMegaBirth.h",
     "__builtin_offsetof(VRyjMegaBirth, m_particleBlock)", "0x3C", "pdt work block"),
    ("VRyjMegaBirth", "work", "include/ffcc/pppRyjMegaBirth.h",
     "__builtin_offsetof(VRyjMegaBirth, m_numParticles)", "0x48", "pdt work block"),
    ("VRyjMegaBirth", "work", "include/ffcc/pppRyjMegaBirth.h",
     "sizeof(VRyjMegaBirth)", "0x50", "pdt work block"),
    ("VRyjMegaBirthModel", "work", "include/ffcc/pppRyjMegaBirthModel.h",
     "__builtin_offsetof(VRyjMegaBirthModel, m_particleBlock)", "0xC", "pdt work block"),
    ("VRyjMegaBirthModel", "work", "include/ffcc/pppRyjMegaBirthModel.h",
     "__builtin_offsetof(VRyjMegaBirthModel, m_previousPosition)", "0x20", "pdt work block"),
    ("VRyjMegaBirthModel", "work", "include/ffcc/pppRyjMegaBirthModel.h",
     "sizeof(VRyjMegaBirthModel)", "0x38", "pdt work block"),
]
# W16's size-literal sweep (tools/port/size_literals.py, kind "work"): every other struct placed at
# `m_workArea + m_serializedDataOffsets[n]` whose x64 size differed (no STATIC_ASSERT in the pin, so
# K3's list missed them); GC values from the sweep's 32-bit layout. CrystalWork/Crystal2Work assert
# inline in their units (src/pppCrystal*.cpp, the struct block). And VtMimeCtrl, a view of _pppCtrlTable.
_W16 = "pdt work block, size_literals"
for _t, _hdr, _fields, _size in [
    ("VBreathModel", "include/ffcc/pppBreathModel.h",
     [("m_particleData", "0x30"), ("m_groups", "0x3C"), ("m_particleCount", "0x40"), ("m_direction", "0x48")], "0x5C"),
    ("VYmBreath", "src/pppYmBreath.cpp",
     [("m_particleData", "0x30"), ("m_groups", "0x3C"), ("m_particleCount", "0x40"), ("m_direction", "0x48")], "0x5C"),
    ("VYmDeformationShp", "include/ffcc/pppYmDeformationShp.h", [("m_pad0", "0x4"), ("m_scale", "0x10")], "0x28"),
    ("VYmMiasma", "include/ffcc/pppYmMiasma.h", [("m_speedDecay", "0x4"), ("m_impulse", "0x10")], "0x38"),
    ("VtMimeState", "src/pppVtMime.cpp", [("vertexBuffer", "0xC")], "0x10"),
    ("pppConstrainCameraForLocWork", "src/pppConstrainCameraForLoc.cpp", [("m_owner", "0x40")], "0x44"),
    ("pppPObjPointWork", "src/pppPObjPoint.cpp", [("m_source", "0x10")], "0x14"),
]:
    for _f, _v in _fields:
        PORT_ASSERTS.append((_t, "work", _hdr, f"__builtin_offsetof({_t}, {_f})", _v, _W16))
    PORT_ASSERTS.append((_t, "work", _hdr, f"sizeof({_t})", _size, _W16))
# the laser work blocks, typedef'd in their units (pppYmLaserWork), which the
# W16 sweep could not resolve; pppLaserWorkBase's Vec* overran pppYmLaser's step slots (kinoko's crash)
_CR24 = "pdt work block, size_literals (typedef)"
for _t, _fields, _size in [
    ("pppLaserWorkBase", [("m_points", "0x1C"), ("m_origin", "0x20"), ("m_shapeReady", "0x2C"),
                          ("m_shapeArg0", "0x30"), ("m_shapeRotation", "0x38")], "0x3C"),
    ("pppLaserWork", [("m_maxLength", "0x3C"), ("m_targetPosition", "0x40"), ("m_spawnEnabled", "0x4C")], "0x50"),
]:
    for _f, _v in _fields:
        PORT_ASSERTS.append((_t, "work", "include/ffcc/pppLaserCommon.h", f"__builtin_offsetof({_t}, {_f})", _v, _CR24))
    PORT_ASSERTS.append((_t, "work", "include/ffcc/pppLaserCommon.h", f"sizeof({_t})", _size, _CR24))
PORT_ASSERTS += [
    ("VtMimeCtrl", "disc", "src/pppVtMime.cpp", "__builtin_offsetof(VtMimeCtrl, stateOffset)", "0xC",
     "alias of _pppCtrlTable, size_literals (mirror)"),
    ("VtMimeCtrl", "disc", "src/pppVtMime.cpp", "sizeof(VtMimeCtrl)", "0x10",
     "alias of _pppCtrlTable, size_literals (mirror)"),
]
# Heap budgets and literal strides ("heap"): types the code lays out by GameCube size in a
# work buffer, or that fill a fixed-size stage, kept at GameCube size with GCPtr slots.
#  - CMapMeshDrawEntry: CMapMesh::ReadOtmMesh steps its table by 0x10 and puts the display lists
#    right behind it (the GX display-list class);
#  - CTexScroll, CMaterial, CMaterialSet's table: MaterialMan's fixed 0x20000-byte stage (new_game's
#    row 691); CMaterial keeps the vtable's extra 4 bytes, so its gated size is the 0x40-rounded block
#    CStage::alloc takes (0xC0, as the GameCube's 0xA8), and the table's element is a 4-byte slot.
_W5 = "heap budget / literal stride"
PORT_ASSERTS += [
    ("CMapMeshDrawEntry", "heap", "include/ffcc/mapmesh.h",
     "__builtin_offsetof(CMapMeshDrawEntry, m_displayList)", "0x4", _W5),
    ("CMapMeshDrawEntry", "heap", "include/ffcc/mapmesh.h",
     "__builtin_offsetof(CMapMeshDrawEntry, m_materialIdx)", "0x8", _W5),
    ("CMapMeshDrawEntry", "heap", "include/ffcc/mapmesh.h",
     "__builtin_offsetof(CMapMeshDrawEntry, m_displayListOffset)", "0xC", _W5),
    ("CMapMeshDrawEntry", "heap", "include/ffcc/mapmesh.h", "sizeof(CMapMeshDrawEntry)", "0x10", _W5),
    ("CTexScroll", "heap", "include/ffcc/materialman.h", "__builtin_offsetof(CTexScroll, m_u0)", "0x4", _W5),
    ("CTexScroll", "heap", "include/ffcc/materialman.h", "__builtin_offsetof(CTexScroll, m_v0)", "0x8", _W5),
    ("CTexScroll", "heap", "include/ffcc/materialman.h", "__builtin_offsetof(CTexScroll, m_u1)", "0xC", _W5),
    ("CTexScroll", "heap", "include/ffcc/materialman.h", "__builtin_offsetof(CTexScroll, m_v1)", "0x10", _W5),
    ("CTexScroll", "heap", "include/ffcc/materialman.h", "sizeof(CTexScroll)", "0x14", _W5),
    ("CMaterial", "heap", "include/ffcc/materialman.h", "((sizeof(CMaterial) + 0x3F) & ~0x3F)", "0xC0", _W5),
    ("CMaterialPtrArray", "heap", "include/ffcc/materialman.h",
     "sizeof(decltype(((CMaterialPtrArray*)0)->GetAt(0)))", "0x4", _W5),
]
# the same class: COctNode pools fill the map stage (0x540000; map (1,1) ran out at
# COctTree::ReadOtmOctTree), CChara::CNode arrays the "CCharaPcs LoadModel" stage (0x177000;
# fort_0 / swamp_1 ran out in CModel::Duplicate); both kept at GameCube size with GCPtr slots.
_W7 = "heap budget"
PORT_ASSERTS += [
    ("COctNode", "heap", "include/ffcc/mapocttree.h", "__builtin_offsetof(COctNode, m_children)", "0x1C", _W7),
    ("COctNode", "heap", "include/ffcc/mapocttree.h", "__builtin_offsetof(COctNode, m_meshCount)", "0x3C", _W7),
    ("COctNode", "heap", "include/ffcc/mapocttree.h", "__builtin_offsetof(COctNode, m_drawFlags)", "0x40", _W7),
    ("COctNode", "heap", "include/ffcc/mapocttree.h", "sizeof(COctNode)", "0x4C", _W7),
    ("CChara::CNode", "heap", "include/ffcc/chara.h", "__builtin_offsetof(CChara::CNode, m_scale)", "0x8", _W7),
    ("CChara::CNode", "heap", "include/ffcc/chara.h", "__builtin_offsetof(CChara::CNode, m_mtx)", "0x6C", _W7),
    ("CChara::CNode", "heap", "include/ffcc/chara.h", "__builtin_offsetof(CChara::CNode, m_animNodes)", "0x9C", _W7),
    ("CChara::CNode", "heap", "include/ffcc/chara.h", "__builtin_offsetof(CChara::CNode, m_dynPosition)", "0xA4", _W7),
    ("CChara::CNode", "heap", "include/ffcc/chara.h", "sizeof(CChara::CNode)", "0xC0", _W7),
]
# the same class: the CFlat script's CFunc array (0xD9) and the .cfd string-pointer tables
# (TABL 0x65, DATA 0x4C) fill the 1 MiB 'Game' stage (miya_0 ran out in CFlatRuntime::Create, row 0);
# both kept at GameCube size with GCPtr slots.
_W12 = "heap budget"
PORT_ASSERTS += [
    ("CFlatRuntime::CFunc", "heap", "include/ffcc/cflat_runtime.h",
     "__builtin_offsetof(CFlatRuntime::CFunc, m_debugCode)", "0x3C", _W12),
    ("CFlatData::TableEntry", "heap", "include/ffcc/cflat_data.h",
     "sizeof(*((CFlatData::TableEntry*)0)->m_strings)", "0x4", _W12),
    ("CFlatData::DataEntry", "heap", "include/ffcc/cflat_data.h",
     "sizeof(*((CFlatData::DataEntry*)0)->m_strings)", "0x4", _W12),
]
# and the pin's own CFunc asserts (sizeof 0x50, m_code 0x34, ..., all GameCube values) join the gate
ALL["CFlatRuntime::CFunc"] = "heap"
# asserts whose expression needs a unit's own declarations even though the type is in a header
FORCE_UNIT: set[str] = set()

SA = re.compile(r"STATIC_ASSERT\s*\((.*)\)\s*;")
SZ = re.compile(r"sizeof\s*\(\s*([A-Za-z_][\w:<>, ]*?)\s*\)")
OF = re.compile(r"offsetof\s*\(\s*([A-Za-z_][\w:<>, ]*?)\s*,")


def type_of(expr: str) -> str | None:
    m = OF.search(expr) or SZ.search(expr)
    return m.group(1).strip() if m else None


def split_eq(expr: str) -> tuple[str, str]:
    """`lhs == rhs` at paren depth 0 (the last one); no `==` -> (expr, "true")."""
    depth, at = 0, -1
    for i, c in enumerate(expr):
        if c in "([":
            depth += 1
        elif c in ")]":
            depth -= 1
        elif c == "=" and depth == 0 and expr[i:i + 2] == "==" and (i == 0 or expr[i - 1] not in "!<>="):
            at = i
    if at < 0:
        return expr.strip(), "true"
    return expr[:at].strip(), expr[at + 2:].strip()


def defining_header(files: dict[str, str], name: str) -> str | None:
    """The game header (include/ffcc/...) that defines `name` (last component), or None."""
    s = name.replace("struct ", "").split("::")[0 if "::" in name else -1]
    rx = re.compile(r"^\s*(?:typedef\s+)?(?:struct|class|union)\s+" + re.escape(s) + r"\b(?!\s*;)"
                    r"|^\s*\}\s*" + re.escape(s) + r"\s*;|^\s*typedef\s+[\w:\s]+\b" + re.escape(s) + r"\s*;"
                    r"|^\s*namespace\s+" + re.escape(s) + r"\b", re.M)
    for p, text in files.items():
        if p.startswith("include/ffcc/") and p.endswith(".h") and rx.search(text):
            return p
    return None


def collect(files: dict[str, str]):
    """[(type, category, file, line, lhs, rhs)] for every gated assert in the pin."""
    out = []
    for p in sorted(files):
        if not p.endswith((".c", ".cpp", ".h", ".hpp", ".inc")):
            continue
        for i, line in enumerate(files[p].splitlines(), 1):
            if "STATIC_ASSERT" not in line or "#define" in line:
                continue
            m = SA.search(line)
            if not m:
                continue
            t = type_of(m.group(1))
            if t in ALL:
                lhs, rhs = split_eq(m.group(1))
                lhs = re.sub(r"\boffsetof\s*\(", "__builtin_offsetof(", lhs)
                rhs = re.sub(r"\boffsetof\s*\(", "__builtin_offsetof(", rhs)
                out.append((t, ALL[t], p, i, lhs, rhs))
    return out


def generate(files: dict[str, str], commit: str) -> tuple[dict[str, str], dict]:
    asserts = collect(files) + [(t, cat, hdr, why, lhs, rhs) for t, cat, hdr, lhs, rhs, why in PORT_ASSERTS]
    gate_lines, includes, units = [], [], defaultdict(list)
    hdr_cache: dict[str, str | None] = {}
    for t, cat, p, i, lhs, rhs in asserts:
        if p.startswith("include/"):
            hdr = p
        else:
            if t not in hdr_cache:
                hdr_cache[t] = defining_header(files, t)
            hdr = None if f"{p}:{i}" in FORCE_UNIT else hdr_cache[t]
        line = f"GC_LAYOUT_ASSERT({t}, {lhs}, {rhs});  // {p}:{i}"
        if isinstance(i, str):   # a PORT_ASSERTS entry: i is its reason
            line = f"GC_LAYOUT_ASSERT({t}, {lhs}, {rhs});  // port: {i}"
        if hdr:
            inc = hdr[len("include/"):]
            if inc not in includes:
                includes.append(inc)
            gate_lines.append(line)
        else:
            units[p].append(line)
    head = (f"// GENERATED by tools/port/gen_layout_gate.py from FFCC-Decomp {commit[:12]}: do not edit.\n"
            "// The GameCube layout gate.\n")
    out = {}
    body = [head, "#include \"gc_layout.h\"\n"]
    body += [f"#include \"{h}\"\n" for h in includes]
    body.append("\n")
    body += [ln + "\n" for ln in gate_lines]
    out["port/dm/layout_gate.cpp"] = "".join(body)
    for p, lines in sorted(units.items()):
        stem = Path(p).stem
        text = head + f"// Included at the end of game/{p} under `#if TARGET_PC`.\n#include \"../gc_layout.h\"\n\n"
        out[f"port/dm/gate/{stem}.inc"] = text + "".join(ln + "\n" for ln in lines)
    types = sorted({a[0].replace("struct ", "") for a in asserts})
    bycat: dict[str, list] = {}
    seen = set()
    for t, cat, *_ in asserts:
        c = bycat.setdefault(cat, [0, 0])
        c[1] += 1
        k = t.replace("struct ", "")
        if k not in seen:
            seen.add(k)
            c[0] += 1
    k3 = [a for a in asserts if a[0] in GATE]
    summary = {"types": len(types), "asserts": len(asserts),
               "k3": {"types": len({a[0].replace('struct ', '') for a in k3}), "asserts": len(k3)},
               "by_category": bycat, "type_names": types,
               "units": sorted(f"game/{p}" for p in units), "files": sorted(out)}
    return out, summary


def unit_hook(stem: str) -> str:
    return f'#if TARGET_PC\n#include "../../port/dm/gate/{stem}.inc"\n#endif\n'


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--check", action="store_true", help="exit 1 if the committed gate is stale")
    ap.add_argument("--json", type=Path)
    a = ap.parse_args(argv)
    commit = repo.pins()["decomp"]["commit"]
    files = {p: b.decode("utf-8", errors="replace") for p, b in vendor.pinned_files(commit=commit).items()}
    out, summary = generate(files, commit)
    stale, missing_hook = [], []
    for rel, text in out.items():
        p = repo.ROOT / rel
        cur = p.read_text(encoding="utf-8") if p.exists() else None
        if cur != text:
            stale.append(rel)
            if not a.check:
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(text.encode("utf-8"))
    gate_dir = PORT_DM / "gate"
    if gate_dir.is_dir():
        for p in gate_dir.glob("*.inc"):
            rel = p.relative_to(repo.ROOT).as_posix()
            if rel not in out:
                stale.append(rel)
                if not a.check:
                    p.unlink()
    for u in summary["units"]:
        src = repo.ROOT / u
        if not src.exists() or unit_hook(Path(u).stem) not in src.read_text(encoding="utf-8", errors="replace"):
            missing_hook.append(u)
    summary.update(ok=not missing_hook and (not a.check or not stale), stale=stale, missing_hook=missing_hook)
    print(f"layout gate: {summary['types']} types, {summary['asserts']} asserts "
          f"(K3's set: {summary['k3']['types']} types, {summary['k3']['asserts']} asserts); "
          f"{len(out) - 1} unit fragments; {'stale: ' + ', '.join(stale) if stale else 'up to date'}")
    for u in missing_hook:
        print(f"  {u} lacks its hook at the end:\n{unit_hook(Path(u).stem)}")
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        a.json.write_text(json.dumps(summary, indent=1), encoding="utf-8")
    return 0 if summary["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
