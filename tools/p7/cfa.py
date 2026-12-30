"""CFlat scripts as assembly text and back (`.cft` + `.cft.dbg` <-> `.cfa`): the modding tool.

    python -I tools/p7/cfa.py dis   SCRIPT.cft [OUT.cfa]       text (stdout without OUT)
    python -I tools/p7/cfa.py asm   IN.cfa OUTDIR              writes NAME.cft and NAME.cft.dbg[.N]
    python -I tools/p7/cfa.py roundtrip [DIR] [--keep DIR] [--json OUT]
                                                               dis -> asm on every script, byte compare,
                                                               the edit check and its planted control

DIR defaults to <artifacts>/p7/disc/dvd/cft (tools/p7/p7disc.py extracts it on first use, FFCC_ISO
set: the disc check runs first). This tool writes only where it is told (artifacts/), never into
the repo: a `.cfa` holds the script's whole content (game data; its first line says so).

roundtrip's JSON: {"ok", "scripts",
"cft_identical", "dbg_files", "dbg_identical", "functions", "with_code", "instructions",
"edit_check": {"ok", "script", "function", "jumps", "instructions", "mismatched"}, "control":
{"wrong_jump": {"caught", "planted": {"pc", "op", "target", "planted_target"}, "first_mismatch"},
"fails"}, "failures", "seconds"}. The edit check inserts two instructions at the top of cave_0's
function with the most jumps and requires every jump to reach the same instruction after assembly;
the control is the same edit with one jump's relocation undone after assembly.

The format (the interpreter's semantics: src/cflat_runtime.cpp `CFlatRuntime::Create`/`calc`; the
decomp's reader tools/cflat/cflat.py, whose naming this follows):
- the chunk tree as directives, in file order: `.chunk TAG a0 a1 {` ... `}` for containers,
  `.raw TAG a0 a1 "bytes"`, `.strs` (string tables; one `s "..."` per entry), `.vals` (4-byte
  variable records `v type flags name-index ; name`), `.words` (s32 records), `.vtbl`
  (slot:function, -1 elsewhere), `.code` (bytecode as instructions);
- `.code`: one instruction a line, `[Lxxxx:] mnemonic [operand] [@b,h,line,file] [; comment]`.
  Jumps name labels, so code can be edited and the assembler recomputes every offset; `@...` is
  the instruction's `.cft.dbg` record (kept with the instruction it describes); comments are names
  from the script's own tables (VSTR variable names, function and class names, strings) and are
  ignored by the assembler;
- the `.cft.dbg` files (`.cft.dbg`, then `.cft.dbg.1`... when the game split them, miya_0) follow
  as `.file dbg SUFFIX` sections whose CODE chunks are `.dbgcode a0 a1 F` (records of function F,
  taken from F's instructions).
"""
from __future__ import annotations

import argparse
import json
import math
import os
import struct
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))         # tools/p7
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))     # tools
import repo  # noqa: E402
from chunks import Chunk, join_strtab, lit, parse, strtab, unlit, write  # noqa: E402

ARG_OPS = ["load", "addr", "sysref", "pushi", "pushf", "pushs", "objcall", "jmp", "jz", "jnz", "call", "new"]
NOARG = {
    0x0C: "pop", 0x0D: "st", 0x0E: "stadd", 0x0F: "stsub", 0x10: "stf", 0x11: "stfadd", 0x12: "stfsub",
    0x13: "setsys", 0x14: "setsysadd", 0x15: "setsyssub", 0x16: "setsysf", 0x17: "setsysfadd",
    0x18: "setsysfsub", 0x19: "add", 0x1A: "sub", 0x1B: "mul", 0x1C: "div", 0x1D: "mod", 0x1E: "or",
    0x1F: "and", 0x20: "neg", 0x21: "shr", 0x22: "shl", 0x23: "not", 0x24: "xor", 0x25: "bnot",
    0x26: "fadd", 0x27: "fsub", 0x28: "fmul", 0x29: "fdiv", 0x2A: "fmod", 0x2B: "fneg",
    0x2C: "eq", 0x2D: "ne", 0x2E: "lt", 0x2F: "le", 0x30: "gt", 0x31: "ge",
    0x32: "feq", 0x33: "fne", 0x34: "flt", 0x35: "fle", 0x36: "fgt", 0x37: "fge",
    0x39: "retobj", 0x3A: "dup", 0x3C: "ret", 0x3D: "f2i", 0x3E: "i2f", 0x3F: "push0",
}
OPCODE = {m: i for i, m in enumerate(ARG_OPS)} | {m: op for op, m in NOARG.items()}


def s32(v: int) -> int:
    return v - (1 << 32) if v & 0x80000000 else v


def insns(code: bytes):
    pc = 0
    while pc < len(code):
        op = code[pc]
        if op < 0x0C:
            if pc + 5 > len(code):
                raise ValueError("truncated instruction")
            yield pc, op, struct.unpack(">I", code[pc + 1:pc + 5])[0]
            pc += 5
        else:
            yield pc, op, None
            pc += 1


# --------------------------------------------------------------------------- disassembly

class Names:
    """Names for comments from the script's own tables (none of it is needed to assemble)."""

    def __init__(self, cflt: Chunk):
        def tab(tag):
            c = cflt.find(tag)
            return strtab(c.body, c.a0)[0] if c else []
        self.strs, self.vstrs = tab("STR "), tab("VSTR")
        self.globals = self._vals(cflt.find("VAL "))
        self.funcs, self.fvals, self.classes, self.cvals = [], [], [], []
        for blk in (cflt.find("FUNC").kids if cflt.find("FUNC") else []):
            self.funcs.append(self._name(blk))
            self.fvals.append(self._vals(blk.find("VAL ")))
        for blk in (cflt.find("CLAS").kids if cflt.find("CLAS") else []):
            self.classes.append(self._name(blk))
            self.cvals.append(self._vals(blk.find("VAL ")))

    @staticmethod
    def _name(blk):
        n = blk.find("NAME")
        return n.body.split(b"\0")[0].decode("latin1") if n else "?"

    def _vals(self, c):
        if c is None or len(c.body) % 4:
            return []
        return [struct.unpack(">BBH", c.body[i:i + 4]) for i in range(0, len(c.body), 4)]

    def vname(self, idx):
        return self.vstrs[idx].decode("cp1252", "replace") if 0 <= idx < len(self.vstrs) else None

    def var(self, func, arg):
        idx, flags = s32(arg) >> 8, arg & 0xFF
        if idx < 0:
            return "sys[%d]" % idx
        if flags & 8:
            tab = None if flags & 0x10 else self.globals   # members: the owning class is not known here
            pre = "this.m" if flags & 0x10 else "G"
        else:
            tab, pre = self.fvals[func] if func < len(self.fvals) else [], "l"
        if tab is not None and idx < len(tab):
            n = self.vname(tab[idx][2])
            if n:
                return n
        return "%s%d" % (pre, idx)


def fmt_float(bits: int) -> str:
    v = struct.unpack(">f", struct.pack(">I", bits))[0]
    if math.isfinite(v):
        t = repr(v)
        if struct.pack(">f", float(t)) == struct.pack(">I", bits):
            return t
    return "0x%08x" % bits


def dis_code(code: bytes, recs: list[bytes] | None, names: Names, fidx: int) -> list[str]:
    ins = list(insns(code))
    pcs = {pc for pc, _, _ in ins} | {len(code)}
    labels = {arg & 0xFFFFFF for _, op, arg in ins if op in (7, 8, 9)} & pcs
    out = []
    for n, (pc, op, arg) in enumerate(ins):
        lab = "L%04X: " % pc if pc in labels else "       "
        com = ""
        if arg is None:
            text = NOARG.get(op, "op%02X" % op)
        else:
            m = ARG_OPS[op]
            if op in (0, 1, 2):
                text = "%s %d 0x%02x" % (m, s32(arg) >> 8, arg & 0xFF)
                com = names.var(fidx, arg)
            elif op == 3:
                text = "pushi %d" % s32(arg)
            elif op == 4:
                text = "pushf %s" % fmt_float(arg)
            elif op == 5:
                text = "pushs %d" % arg
                if arg < len(names.strs):
                    com = names.strs[arg].decode("cp1252", "replace")[:60]
            elif op in (7, 8, 9):
                t = arg & 0xFFFFFF
                text = "%s %s" % (m, ("L%04X" % t) if t in labels else ("=0x%06x" % t))
                if arg >> 24:
                    text += " keep=%d" % (arg >> 24)
            elif op == 10:
                text = "call %d 0x%04x" % (arg & 0xFFFF, arg >> 16)
                if (arg & 0xFFFF) < len(names.funcs):
                    com = names.funcs[arg & 0xFFFF]
            elif op == 11:
                text = "new %d" % arg
                if arg < len(names.classes):
                    com = names.classes[arg]
            else:
                text = "%s 0x%08x" % (m, arg)
        if recs is not None:
            r = recs[n]
            if r[0] != op:
                raise ValueError("dbg record's opcode differs")   # never seen; would need its own field
            b1, h, line, fid = struct.unpack(">BHHH", r[1:])
            text += " @%d,%d,%d,%d" % (b1, h, line, fid)
        if com:
            text += " ; " + com.replace("\n", " ")
        out.append("  " + lab + text)
    if len(code) in labels:
        out.append("  L%04X:" % len(code))
    return out


def dis_tree(chunks: list[Chunk], names: Names, recs_of: dict, path: tuple, out: list, depth: int,
             dbg: bool = False, base: int = 0):
    ind = "  " * depth
    for i, c in enumerate(chunks):
        tag = c.tag.replace("\0", "0")
        head = "%s %d %d" % (lit(c.tag.encode("latin1")), c.a0, c.a1)
        here = path + (c.tag,)
        if c.kids is not None:
            out.append("%s.chunk %s {" % (ind, head))
            for k, kid in enumerate(c.kids):
                if c.tag == "FUNC" and kid.tag == "BLCK" and not dbg:
                    out.append("%s  ; F%d %s" % (ind, k, names.funcs[k]))
                dis_tree([kid], names, recs_of, here, out, depth + 1, dbg, k if c.tag == "FUNC" else base)
            out.append(ind + "}")
            continue
        if c.tag == "CODE" and not dbg and here[-3:] == ("FUNC", "BLCK", "CODE"):
            out.append("%s.code %d %d" % (ind, c.a0, c.a1))
            out.extend(dis_code(c.body, recs_of.get(base), names, base))
            out.append(ind + ".end")
        elif c.tag in ("STR ", "FSTR", "VSTR"):
            parts, tail = strtab(c.body, c.a0)
            out.append("%s.strs %s" % (ind, head))
            out.extend("%s  s %s" % (ind, lit(p)) for p in parts)
            if tail:
                out.append("%s  tail %s" % (ind, lit(tail)))
            out.append(ind + ".end")
        elif c.tag in ("VAL ", "RET ") and len(c.body) % 4 == 0:
            out.append("%s.vals %s" % (ind, head))
            for o in range(0, len(c.body), 4):
                t, f, idx = struct.unpack(">BBH", c.body[o:o + 4])
                n = names.vname(idx) if c.tag == "VAL " else None
                out.append("%s  v %d 0x%02x %d%s" % (ind, t, f, idx, (" ; " + n) if n else ""))
            out.append(ind + ".end")
        elif c.tag == "VTBL" and len(c.body) == 512:
            w = struct.unpack(">128i", c.body)
            ent = " ".join("%d:%d" % (k, v) for k, v in enumerate(w) if v != -1)
            out.append("%s.vtbl %s %s" % (ind, head, ent))
        elif c.tag == "INFO" and len(c.body) % 4 == 0:
            w = struct.unpack(">%di" % (len(c.body) // 4), c.body)
            out.append("%s.words %s %s" % (ind, head, " ".join(map(str, w))))
        else:
            out.append("%s.raw %s %s" % (ind, head, lit(c.body)))


def dis_dbg_func(func: Chunk, names: Names, recs_of: dict, out: list, depth: int):
    ind = "  " * depth
    for k, blk in enumerate(func.kids):
        f = func.a1 + k
        if blk.kids is None or blk.tag != "BLCK":
            dis_tree([blk], names, recs_of, ("FUNC",), out, depth, True)
            continue
        out.append("%s.chunk %s %d %d {   ; F%d %s" % (ind, lit(b"BLCK"), blk.a0, blk.a1, f,
                                                      names.funcs[f] if f < len(names.funcs) else "?"))
        for kid in blk.kids:
            if kid.tag == "CODE" and recs_of.get(("taken", f)) is kid:
                out.append("%s  .dbgcode %d %d %d" % (ind, kid.a0, kid.a1, f))
            else:
                dis_tree([kid], names, recs_of, ("FUNC", "BLCK"), out, depth + 1, True)
        out.append(ind + "}")


def dbg_parts(cft_path: Path) -> list[tuple[str, Path]]:
    parts, k = [], 0
    while True:
        p = Path(str(cft_path) + ".dbg" + (".%d" % k if k else ""))
        if not p.exists():
            return parts
        parts.append(("" if k == 0 else ".%d" % k, p))
        k += 1


def disassemble(cft_path: Path) -> str:
    return disassemble_bytes(cft_path.name, cft_path.read_bytes(),
                             [(sfx, p.read_bytes()) for sfx, p in dbg_parts(cft_path)])


def disassemble_bytes(name: str, cft: bytes, dbg_files: list[tuple[str, bytes]]) -> str:
    tree = parse(cft)
    cflt = next(c for c in tree if c.tag == "CFLT")
    names = Names(cflt)
    func = cflt.find("FUNC")
    codes = [blk.find("CODE") for blk in func.kids] if func else []
    dbgs = [(sfx, parse(b)) for sfx, b in dbg_files]
    recs_of = {}
    for _, dt in dbgs:   # attach each dbg CODE whose record count equals its function's instruction count
        for top in dt:
            for fc in (k for k in (top.kids or []) if k.tag == "FUNC"):
                for k, blk in enumerate(fc.kids):
                    f = fc.a1 + k
                    dc = blk.find("CODE") if blk.kids is not None else None
                    if dc is None or f >= len(codes) or codes[f] is None or len(dc.body) % 8:
                        continue
                    if len(dc.body) // 8 != sum(1 for _ in insns(codes[f].body)):
                        continue
                    if any(dc.body[8 * n] != op for n, (_, op, _) in enumerate(insns(codes[f].body))):
                        continue
                    recs_of[f] = [dc.body[o:o + 8] for o in range(0, len(dc.body), 8)]
                    recs_of[("taken", f)] = dc
    out = ["; ffcc-pc P7 CFlat assembly v1 (tools/p7/cfa.py) of %s: game data, never commit" % name,
           ".file cft"]
    dis_tree(tree, names, recs_of, (), out, 0)
    for sfx, dt in dbgs:
        out.append(".file dbg %s" % lit(sfx.encode()))
        dis_tree_dbg(dt, names, recs_of, out)
    return "\n".join(out) + "\n"


def dis_tree_dbg(tree, names, recs_of, out):
    for c in tree:
        if c.kids is None:
            dis_tree([c], names, recs_of, (), out, 0, True)
            continue
        out.append(".chunk %s %d %d {" % (lit(c.tag.encode("latin1")), c.a0, c.a1))
        for kid in c.kids:
            if kid.tag == "FUNC" and kid.kids is not None:
                out.append("  .chunk %s %d %d {" % (lit(b"FUNC"), kid.a0, kid.a1))
                dis_dbg_func(kid, names, recs_of, out, 2)
                out.append("  }")
            else:
                dis_tree([kid], names, recs_of, (), out, 1, True)
        out.append("}")


# --------------------------------------------------------------------------- assembly

def _strip(line: str) -> str:
    """Drop a trailing comment (outside string literals)."""
    q = False
    i = 0
    while i < len(line):
        ch = line[i]
        if ch == "\\" and q:
            i += 2
            continue
        if ch == '"':
            q = not q
        elif ch == ";" and not q:
            return line[:i].rstrip()
        i += 1
    return line.rstrip()


def asm_code(lines: list[str]) -> tuple[bytes, list[bytes | None]]:
    items, labels, pc = [], {}, 0
    for ln in lines:
        while ln and ln.split()[0].endswith(":") and ln.split()[0][0] == "L":
            lab, _, ln = ln.partition(":")
            labels[lab.strip()] = pc
            ln = ln.strip()
        if not ln:
            continue
        rec = None
        if "@" in ln:
            ln, _, r = ln.partition("@")
            rec = [int(x) for x in r.split(",")]
            ln = ln.strip()
        toks = ln.split()
        op = OPCODE[toks[0]] if toks[0] in OPCODE else int(toks[0][2:], 16)
        items.append((op, toks[1:], rec))
        pc += 5 if op < 0x0C else 1
    code, recs = bytearray(), []
    for op, a, rec in items:
        code.append(op)
        if op < 0x0C:
            if op in (0, 1, 2):
                arg = ((int(a[0]) << 8) | int(a[1], 16)) & 0xFFFFFFFF
            elif op == 4:
                arg = int(a[0], 16) if a[0].startswith("0x") else struct.unpack(">I", struct.pack(">f", float(a[0])))[0]
            elif op in (7, 8, 9):
                t = int(a[0][1:], 16) if a[0].startswith("=") else labels[a[0]]
                keep = int(a[1].split("=")[1]) if len(a) > 1 else 0
                arg = (keep << 24) | t
            elif op == 10:
                arg = (int(a[1], 16) << 16) | int(a[0])
            else:
                arg = int(a[0], 0) & 0xFFFFFFFF
            code += struct.pack(">I", arg)
        recs.append(None if rec is None else struct.pack(">BBHHH", op, *rec))
    return bytes(code), recs


def assemble(text: str) -> dict[str, bytes]:
    """-> {"cft": bytes, "dbg<sfx>": bytes}"""
    lines = [_strip(l).strip() for l in text.splitlines()]
    lines = [l for l in lines if l]
    files, cur = {}, None
    recs_of: dict[int, list] = {}
    pending_dbg = []   # (chunk, function) filled once every function's code is assembled
    stack: list[list[Chunk]] = []
    func_counter = [0]
    i = 0
    while i < len(lines):
        l = lines[i]
        if l.startswith(".file"):
            kind = l.split()[1]
            key = "cft" if kind == "cft" else "dbg" + unlit(l.split(None, 2)[2])[0].decode()
            cur = files[key] = []
            stack = [cur]
            i += 1
            continue
        if l == "}":
            stack.pop()
            i += 1
            continue
        d, rest = l.split(None, 1) if " " in l else (l, "")
        if d in (".code", ".dbgcode"):
            tag = "CODE"
        else:
            tagb, rest = unlit(rest)
            tag = tagb.decode("latin1")
        parts = rest.split()
        a0, a1 = int(parts[0]), int(parts[1])
        if d == ".chunk":
            c = Chunk(tag, a0, a1, kids=[])
            stack[-1].append(c)
            stack.append(c.kids)
        elif d == ".raw":
            stack[-1].append(Chunk(tag, a0, a1, unlit(rest.split(None, 2)[2])[0]))
        elif d == ".words":
            stack[-1].append(Chunk(tag, a0, a1, struct.pack(">%di" % len(parts[2:]), *map(int, parts[2:]))))
        elif d == ".vtbl":
            w = [-1] * 128
            for e in parts[2:]:
                k, v = e.split(":")
                w[int(k)] = int(v)
            stack[-1].append(Chunk(tag, a0, a1, struct.pack(">128i", *w)))
        elif d in (".strs", ".vals", ".code"):
            j = i + 1
            while lines[j] != ".end":
                j += 1
            body_lines = lines[i + 1:j]
            if d == ".strs":
                ps, tail = [], b""
                for b in body_lines:
                    k, s = b.split(None, 1)
                    if k == "s":
                        ps.append(unlit(s)[0])
                    else:
                        tail = unlit(s)[0]
                body = join_strtab(ps, tail)
            elif d == ".vals":
                body = b"".join(struct.pack(">BBH", int(b.split()[1]), int(b.split()[2], 16), int(b.split()[3]))
                                for b in body_lines)
            else:
                body, recs = asm_code(body_lines)
                recs_of[func_counter[0]] = recs
                func_counter[0] += 1
            stack[-1].append(Chunk(tag, a0, a1, body))
            i = j
        elif d == ".dbgcode":
            c = Chunk(tag, a0, a1, b"")
            pending_dbg.append((c, int(parts[2])))
            stack[-1].append(c)
        else:
            raise ValueError("unknown directive %r" % d)
        i += 1
    for c, f in pending_dbg:
        c.body = b"".join(recs_of[f])
    return {k: write(v) for k, v in files.items()}


# --------------------------------------------------------------------------- round trip

def roundtrip(directory: Path, keep: Path | None) -> dict:
    res = {"scripts": 0, "cft_identical": 0, "dbg_files": 0, "dbg_identical": 0, "failures": [],
           "functions": 0, "with_code": 0, "instructions": 0, "dbg_attached": 0, "cfa_bytes": 0,
           "cft_bytes": 0}
    t0 = time.time()
    for p in sorted(directory.glob("*.cft")):
        res["scripts"] += 1
        res["cft_bytes"] += p.stat().st_size
        try:
            text = disassemble(p)
            res["cfa_bytes"] += len(text)
            if keep:
                (keep / (p.stem + ".cfa")).write_text(text, encoding="utf-8", newline="\n")
            files = assemble(text)
        except Exception as e:  # noqa: BLE001 (reported per script)
            res["failures"].append({"script": p.name, "error": repr(e)})
            continue
        if files.get("cft") == p.read_bytes():
            res["cft_identical"] += 1
        else:
            res["failures"].append({"script": p.name, "error": "cft differs"})
        for sfx, dp in dbg_parts(p):
            res["dbg_files"] += 1
            if files.get("dbg" + sfx) == dp.read_bytes():
                res["dbg_identical"] += 1
            else:
                res["failures"].append({"script": dp.name, "error": "dbg differs"})
        res["dbg_attached"] += text.count(".dbgcode")
        cflt = next(c for c in parse(p.read_bytes()) if c.tag == "CFLT")
        for blk in cflt.find("FUNC").kids:
            res["functions"] += 1
            code = blk.find("CODE").body
            if code:
                res["with_code"] += 1
                res["instructions"] += sum(1 for _ in insns(code))
    res["seconds"] = round(time.time() - t0, 1)
    res["edit_check"] = edit_check(directory / "cave_0.cft")
    try:
        ctl = edit_check(directory / "cave_0.cft", plant=True)
        ctl["caught"] = not ctl["ok"]
    except Exception as e:  # noqa: BLE001 (a disassembly that breaks on the planted target is caught too)
        ctl = {"caught": True, "error": repr(e)}
    res["control"] = {"wrong_jump": ctl, "fails": bool(ctl["caught"])}
    res["ok"] = (not res["failures"] and res["scripts"] > 0 and res["edit_check"]["ok"]
                 and res["cft_identical"] == res["scripts"] and res["dbg_identical"] == res["dbg_files"]
                 and res["control"]["fails"])
    return res


def _norm(text: str, f: int) -> list[str]:
    """Function F's instructions with labels replaced by instruction indices (offsets dropped)."""
    lines = text.splitlines()
    k = next(i for i, l in enumerate(lines) if l.strip().startswith("; F%d " % f))
    while not lines[k].strip().startswith(".code"):
        k += 1
    body = []
    k += 1
    while lines[k].strip() != ".end":
        body.append(_strip(lines[k]).strip())
        k += 1
    idx, n = {}, 0
    for b in body:
        if b.startswith("L") and ":" in b.split()[0]:
            idx[b.split(":")[0]] = n
            b = b.split(":", 1)[1].strip()
        if b:
            n += 1
    out = []
    for b in body:
        if b.startswith("L") and ":" in b.split()[0]:
            b = b.split(":", 1)[1].strip()
        if not b:
            continue
        toks = b.split()
        out.append(" ".join("#%d" % idx[t] if t in idx else t for t in toks))
    return out


def edit_check(cft: Path, plant: bool = False) -> dict:
    """Insert `pushi 0` + `pop` (no effect) at the top of the function with the most jumps, assemble,
    disassemble again: every jump must still reach the same instruction (offsets recomputed), the
    code 6 bytes longer, and the function's dbg record count 2 more.

    plant: the negative control: after assembling, the function's first jump keeps its old target
    (its operand 6 bytes short: a relocation the assembler missed); the check must fail."""
    text = disassemble(cft)
    lines = text.splitlines()
    best, f, cur = (-1, None), -1, None
    for i, l in enumerate(lines):
        s = l.strip()
        if s.startswith("; F") and len(s.split()) >= 3 and s.split()[1][1:].isdigit():
            f = int(s.split()[1][1:])
        elif s.startswith(".code"):
            cur = (f, i, 0)
        elif cur and s == ".end":
            if cur[2] > best[0]:
                best = (cur[2], cur[0], cur[1])
            cur = None
        elif cur and s.split(":")[-1].strip().split(" ")[0] in ("jmp", "jz", "jnz"):
            cur = (cur[0], cur[1], cur[2] + 1)
    jumps, fidx, at = best
    edited = lines[:at + 1] + ["  pushi 0 @0,0,0,0", "  pop @0,0,0,0"] + lines[at + 1:]
    files = assemble("\n".join(edited) + "\n")   # in memory only
    planted = None
    if plant:
        tree = parse(files["cft"])
        code = next(c for c in tree if c.tag == "CFLT").find("FUNC").kids[fidx].find("CODE")
        pc, op, arg = next((pc, op, arg) for pc, op, arg in insns(code.body) if op in (7, 8, 9))
        b = bytearray(code.body)
        b[pc + 1:pc + 5] = struct.pack(">I", (arg & 0xFF000000) | ((arg & 0xFFFFFF) - 6))
        code.body = bytes(b)
        files["cft"] = write(tree)
        planted = {"pc": pc, "op": ARG_OPS[op], "target": arg & 0xFFFFFF, "planted_target": (arg & 0xFFFFFF) - 6}
    blk = next(c for c in parse(files["cft"]) if c.tag == "CFLT").find("FUNC").kids[fidx]
    orig_blk = next(c for c in parse(cft.read_bytes()) if c.tag == "CFLT").find("FUNC").kids[fidx]
    again = disassemble_bytes(cft.name, files["cft"], [(k[3:], v) for k, v in files.items() if k != "cft"])
    before, after = _norm(text, fidx), _norm(again, fidx)
    shifted = [" ".join(("#%d" % (int(t[1:]) - 2)) if t.startswith("#") else t for t in a.split())
               for a in after[2:]]
    ok = (len(blk.find("CODE").body) == len(orig_blk.find("CODE").body) + 6 and after[:2] == ["pushi 0 @0,0,0,0", "pop @0,0,0,0"]
          and [b for b in before] == shifted)
    wrong = [i for i, (x, y) in enumerate(zip(before, shifted)) if x != y]
    out = {"ok": ok, "script": cft.name, "function": fidx, "jumps": jumps, "instructions": len(before),
           "mismatched": len(wrong) + abs(len(before) - len(shifted)),
           "first_mismatch": ({"index": wrong[0], "want": before[wrong[0]], "got": shifted[wrong[0]]} if wrong else None)}
    if planted:
        out["planted"] = planted
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("dis")
    p.add_argument("script")
    p.add_argument("out", nargs="?")
    p = sub.add_parser("asm")
    p.add_argument("cfa")
    p.add_argument("outdir")
    p = sub.add_parser("roundtrip")
    p.add_argument("dir", nargs="?")
    p.add_argument("--json")
    p.add_argument("--keep", help="also write each .cfa here (artifacts only)")
    a = ap.parse_args()
    if a.cmd == "dis":
        text = disassemble(Path(a.script))
        if a.out:
            Path(a.out).write_text(text, encoding="utf-8", newline="\n")
        else:
            sys.stdout.buffer.write(text.encode("utf-8"))
    elif a.cmd == "asm":
        text = Path(a.cfa).read_text(encoding="utf-8")
        stem = Path(a.cfa).stem
        out = Path(a.outdir)
        out.mkdir(parents=True, exist_ok=True)
        for k, b in assemble(text).items():
            (out / (stem + (".cft" if k == "cft" else ".cft.dbg" + k[3:]))).write_bytes(b)
    else:
        if a.dir:
            d = Path(a.dir)
        else:
            import p7disc
            d = p7disc.cft_dir()
        keep = Path(a.keep) if a.keep else None
        if keep:
            keep.mkdir(parents=True, exist_ok=True)
        r = roundtrip(d, keep)
        print(json.dumps({k: v for k, v in r.items() if k != "failures"}, indent=1))
        for f in r["failures"][:20]:
            print("FAIL", f)
        if a.json:
            Path(a.json).write_text(json.dumps(r, indent=1))
        return 0 if r["ok"] else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
