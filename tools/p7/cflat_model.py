"""a CFlat script (`.cft` + `.cft.dbg[.N]`) as records, and back to bytes (stdlib only).

The decompiler (cflat_dec.py) reads a Script from the game's files; the compiler (cflat_cc.py)
builds one from source text; `Script.cft_bytes()` / `Script.dbg_files()` write the canonical
layout, which `selfcheck` proves byte-identical to every extracted script (so the source format
need not carry chunk headers, sizes or padding).

Layout (CFlatRuntime::Create, src/cflat_runtime.cpp; tools/p7/cfa.py has the chunk-level view):
CFLT{NAME, VAL (globals), CLAS{BLCK{NAME, INFO, VTBL, VAL}}, FUNC{BLCK{NAME, INFO, VAL, RET, CODE}},
STR, FSTR, VSTR, [a zero chunk]}. A `.cft.dbg` is CFLT{NAME, FUNC{BLCK{NAME, CODE}}} with one 8-byte
record per instruction: opcode, file, macro file, 0, line, macro line (FSTR indices; the macro
pair is 255/65535 outside a macro expansion), split over `.cft.dbg.N` files in miya_0.
"""
from __future__ import annotations

import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from chunks import Chunk, join_strtab, parse, strtab, write  # noqa: E402

NO_MACRO = (255, 65535)


def s32(v: int) -> int:
    return v - (1 << 32) if v & 0x80000000 else v


def insns(code: bytes):
    """(pc, op, arg) per instruction; arg is the raw u32 or None."""
    pc, n = 0, len(code)
    while pc < n:
        op = code[pc]
        if op < 0x0C:
            yield pc, op, int.from_bytes(code[pc + 1:pc + 5], "big")
            pc += 5
        else:
            yield pc, op, None
            pc += 1


@dataclass
class Var:
    type: int
    flags: int
    name: int          # VSTR index

    def pack(self) -> bytes:
        return struct.pack(">BBH", self.type, self.flags, self.name)


def unpack_vars(body: bytes) -> list[Var]:
    return [Var(*struct.unpack(">BBH", body[o:o + 4])) for o in range(0, len(body), 4)]


@dataclass
class Func:
    name: bytes                    # NAME body (with its NUL)
    info: list[int]                # INFO: argc, kind, sysidx, reqflag, usecaller, 0, 0, 0
    locals: list[Var]
    ret: Var
    code: bytes = b""
    dbg: list[tuple] | None = None   # per instruction (file, mfile, line, mline), or None
    dbg_part: int = 0                # which .cft.dbg file holds the record block

    @property
    def sname(self) -> str:
        return self.name.split(b"\0")[0].decode("latin1")


@dataclass
class Cls:
    name: bytes
    info: list[int]
    vtbl: list[int]
    members: list[Var]

    @property
    def sname(self) -> str:
        return self.name.split(b"\0")[0].decode("latin1")


@dataclass
class Script:
    name: bytes = b""
    globals: list[Var] = field(default_factory=list)
    classes: list[Cls] = field(default_factory=list)
    funcs: list[Func] = field(default_factory=list)
    strs: list[bytes] = field(default_factory=list)
    fstrs: list[bytes] = field(default_factory=list)
    vstrs: list[bytes] = field(default_factory=list)
    pad_chunk: bool = False
    dbg_name: bytes | None = None      # the .cft.dbg's NAME body (None: no .dbg)
    dbg_splits: list[int] = field(default_factory=list)   # first function index of each .dbg file
    dbg_pads: list[bool] = field(default_factory=list)    # each .dbg file ends in a zero chunk
    dbg_total: int = 0                                     # the dbg FUNC chunks' arg0

    # ------------------------------------------------------------------ reading
    @classmethod
    def from_bytes(cls, cft: bytes, dbgs: list[bytes] = (), check: bool = True) -> "Script":
        s = cls()
        top = parse(cft)
        tags = [c.tag for c in top]
        if tags != ["CFLT"]:
            raise ValueError("top level %r" % tags)
        cflt = top[0]
        order = [c.tag for c in cflt.kids]
        want = ["NAME", "VAL ", "CLAS", "FUNC", "STR ", "FSTR", "VSTR"]
        if order[:7] != want or order[7:] not in ([], ["\0\0\0\0"]):
            raise ValueError("CFLT layout %r" % order)
        s.pad_chunk = len(order) == 8
        k = {c.tag: c for c in cflt.kids}
        s.name = k["NAME"].body
        s.globals = unpack_vars(k["VAL "].body)
        for b in k["CLAS"].kids:
            bk = {c.tag: c for c in b.kids}
            s.classes.append(Cls(bk["NAME"].body, list(struct.unpack(">%di" % (len(bk["INFO"].body) // 4), bk["INFO"].body)),
                                 list(struct.unpack(">128i", bk["VTBL"].body)), unpack_vars(bk["VAL "].body)))
        for b in k["FUNC"].kids:
            bk = {c.tag: c for c in b.kids}
            s.funcs.append(Func(bk["NAME"].body, list(struct.unpack(">8i", bk["INFO"].body)),
                                unpack_vars(bk["VAL "].body), unpack_vars(bk["RET "].body)[0], bk["CODE"].body))
        s.strs, t1 = strtab(k["STR "].body, k["STR "].a0)
        s.fstrs, t2 = strtab(k["FSTR"].body, k["FSTR"].a0)
        s.vstrs, t3 = strtab(k["VSTR"].body, k["VSTR"].a0)
        if t1 or t2 or t3:
            raise ValueError("string table tails")
        for n, d in enumerate(dbgs):
            dt = parse(d)
            dc = dt[0]
            dk = {c.tag: c for c in dc.kids}
            if n == 0:
                s.dbg_name = dk["NAME"].body
            fc = dk["FUNC"]
            first = fc.a1
            s.dbg_splits.append(first)
            s.dbg_pads.append([c.tag for c in dc.kids][2:] == ["\0\0\0\0"])
            s.dbg_total = fc.a0
            for j, b in enumerate(fc.kids):
                f = s.funcs[first + j]
                body = b.find("CODE").body
                f.dbg_part = n
                f.dbg = [struct.unpack(">xBBxHH", body[o:o + 8]) for o in range(0, len(body), 8)]
                if b.find("NAME").body != f.name or len(f.dbg) != sum(1 for _ in insns(f.code)):
                    raise ValueError("dbg block %d does not match its function" % (first + j))
        if check and s.cft_bytes() != cft:
            raise ValueError("canonical .cft differs")
        if check and dbgs and s.dbg_files() != list(dbgs):
            raise ValueError("canonical .cft.dbg differs")
        return s

    @classmethod
    def load(cls, cft_path: Path) -> "Script":
        parts, k = [], 0
        while True:
            p = Path(str(cft_path) + ".dbg" + (".%d" % k if k else ""))
            if not p.exists():
                break
            parts.append(p.read_bytes())
            k += 1
        return cls.from_bytes(cft_path.read_bytes(), parts)

    # ------------------------------------------------------------------ writing
    def cft_bytes(self) -> bytes:
        def vals(vs, a0=None):
            return Chunk("VAL ", len(vs) if a0 is None else a0, 0, b"".join(v.pack() for v in vs))
        kids = [Chunk("NAME", 0, 0, self.name), vals(self.globals)]
        cl = []
        for c in self.classes:
            cl.append(Chunk("BLCK", 0, 0, kids=[
                Chunk("NAME", 0, 0, c.name), Chunk("INFO", 0, 0, struct.pack(">%di" % len(c.info), *c.info)),
                Chunk("VTBL", 128, 0, struct.pack(">128i", *c.vtbl)), vals(c.members)]))
        kids.append(Chunk("CLAS", len(cl), 0, kids=cl))
        fl = []
        for f in self.funcs:
            fl.append(Chunk("BLCK", 0, 0, kids=[
                Chunk("NAME", 0, 0, f.name), Chunk("INFO", 0, 0, struct.pack(">8i", *f.info)),
                vals(f.locals), Chunk("RET ", 0, 0, f.ret.pack()), Chunk("CODE", 0, 0, f.code)]))
        kids.append(Chunk("FUNC", len(fl), 0, kids=fl))
        for tag, tab in (("STR ", self.strs), ("FSTR", self.fstrs), ("VSTR", self.vstrs)):
            kids.append(Chunk(tag, len(tab), 0, join_strtab(tab, b"")))
        if self.pad_chunk:
            kids.append(Chunk("\0\0\0\0", 0, 0, b""))
        return write([Chunk("CFLT", 0, 0, kids=kids)])

    def dbg_files(self) -> list[bytes]:
        if self.dbg_name is None:
            return []
        out = []
        bounds = self.dbg_splits + [len(self.funcs)]
        for n in range(len(self.dbg_splits)):
            lo, hi = bounds[n], bounds[n + 1]
            bl = []
            for f in self.funcs[lo:hi]:
                recs = b""
                if f.code:
                    ops = [op for _, op, _ in insns(f.code)]
                    recs = b"".join(struct.pack(">BBBxHH", op, *r) for op, r in zip(ops, f.dbg))
                bl.append(Chunk("BLCK", 0, 0, kids=[Chunk("NAME", 0, 0, f.name), Chunk("CODE", 0, 0, recs)]))
            kids = [Chunk("NAME", 0, 0, self.dbg_name), Chunk("FUNC", self.dbg_total, lo, kids=bl)]
            if self.dbg_pads[n]:
                kids.append(Chunk("\0\0\0\0", 0, 0, b""))
            out.append(write([Chunk("CFLT", 0, 0, kids=kids)]))
        return out
