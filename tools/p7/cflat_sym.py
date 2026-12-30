"""names and types of a CFlat script, shared by the decompiler and the compiler.

`Symbols(script)` derives every printed name from the script's declarations alone (VAL records
with their VSTR names, class and function names, vtables), so the compiler, which rebuilds the same
declarations from the source text first, inverts the decompiler's naming exactly:
- variables: consecutive records with the same type, flags and name are one array; a name already
  taken in its scope gets `$<index>` (rare);
- functions: their own name when unique in the script, else `Class::name` (the first class whose
  vtable holds it), else `name$<index>`;
- members reached through an object of unknown class (`obj.m`): the name every class gives that
  slot, else `m$<index>`;
- system values (negative indices, no names in the script): `sys(-N)` and, on objects, `csys(-N)`.
Types ('i' int, 'f' float, 's' string, 'o' object, '?' unknown) choose the default opcode of an
operator: float when either operand is float; the printer marks an operator `+.` (float) or `+:`
(int) only where the default would pick the other opcode.
"""
from __future__ import annotations

import re

from cflat_ast import (ADDR, BINOP, F2I, I2F, LOAD, STORE, SYSREF, UNOP, Assign, Bin, Call, Cast, Cond, Dup,
                       Logic, New, Num, ObjCtx, Push0, Raw, Ref, Str, Un)

IDENT = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
RESERVED = {"if", "else", "while", "for", "do", "switch", "case", "default", "break", "continue", "return",
            "goto", "unless", "new", "this", "sys", "csys", "int", "float", "string", "object", "var", "void",
            "class", "vtable", "builtin", "native", "virtual"}
VTYPE = {0: "var", 1: "int", 2: "float", 3: "string", 4: "object"}
VTYPE_CODE = {v: k for k, v in VTYPE.items()}
ETYPE = {1: "i", 2: "f", 3: "s", 4: "o"}
RTYPE = {0: "void", 1: "int", 2: "float", 3: "string", 4: "object"}
RTYPE_CODE = {v: k for k, v in RTYPE.items()}
KIND = {1: "builtin", 2: "native", 3: "virtual"}
KIND_CODE = {v: k for k, v in KIND.items()}


class VarTab:
    """One scope's VAL records grouped into named variables."""

    def __init__(self, recs, vstrs, default_flags, split=None):
        self.recs = recs
        self.groups = []          # (printed name, base, count, type, flags, vstr index)
        self.at = []              # record index -> group index
        self.by_name = {}
        taken = set()
        i = 0
        while i < len(recs):
            r = recs[i]
            j = i + 1
            while (j < len(recs) and j != split
                   and (recs[j].type, recs[j].flags, recs[j].name) == (r.type, r.flags, r.name)):
                j += 1
            base = vstrs[r.name].decode("latin1") if 0 <= r.name < len(vstrs) else "v"
            if not IDENT.match(base) or base in RESERVED or base.startswith("__"):
                base = "v"
            name = base if base not in taken and base != "v" else "%s$%d" % (base, i)
            taken.add(name)
            g = (name, i, j - i, r.type, r.flags, r.name)
            self.by_name[name] = len(self.groups)
            self.groups.append(g)
            self.at.extend([len(self.groups) - 1] * (j - i))
            i = j

    def group(self, idx):
        if 0 <= idx < len(self.at):
            return self.groups[self.at[idx]]
        return None


class Symbols:
    def __init__(self, s):
        self.s = s
        self.globals = VarTab(s.globals, s.vstrs, 1)
        self.classes = [VarTab(c.members, s.vstrs, 1) for c in s.classes]
        self.class_names = [c.sname if IDENT.match(c.sname) and c.sname not in RESERVED and not c.sname.startswith("__")
                            else "C$%d" % k for k, c in enumerate(s.classes)]
        self.class_by_name = {n: k for k, n in enumerate(self.class_names)}
        self.owner = {}
        for ci, c in enumerate(s.classes):
            for fi in c.vtbl:
                if 0 <= fi < len(s.funcs):
                    self.owner.setdefault(fi, ci)
        count = {}
        for f in s.funcs:
            count[f.sname] = count.get(f.sname, 0) + 1
        self.func_names = []
        used = set()
        for fi, f in enumerate(s.funcs):
            n = f.sname
            if not IDENT.match(n) or n in RESERVED or n.startswith("__"):
                n = "f"
            if count[f.sname] > 1 or n != f.sname:
                if fi in self.owner and n == f.sname:
                    n = "%s::%s" % (self.class_names[self.owner[fi]], n)
                if n in used:
                    n = "%s$%d" % (n.split("::")[-1], fi)
            if n in used:
                n = "%s$%d" % (n, fi)
            used.add(n)
            self.func_names.append(n)
        self.func_by_name = {n: k for k, n in enumerate(self.func_names)}
        # members through objects of unknown class: slot -> name all classes agree on
        slot_names, name_slots = {}, {}
        for vt in self.classes:
            for g in vt.groups:
                for k in range(g[2]):
                    slot_names.setdefault(g[1] + k, set()).add((g[0], g[1]))
        self.member_name = {}
        for slot, names in slot_names.items():
            if len(names) == 1:
                (nm, base), = names
                name_slots.setdefault(nm, set()).add(base)
        for slot, names in slot_names.items():
            if len(names) == 1:
                (nm, base), = names
                if len(name_slots[nm]) == 1:
                    self.member_name[slot] = (nm, base)
        self.member_by_name = {}
        for slot, (nm, base) in self.member_name.items():
            self.member_by_name[nm] = base
        # the other slots: `Class::name`, the name most classes give the slot (ties: the first class)
        self.member_qual = {}
        for slot in slot_names:
            if slot in self.member_name:
                continue
            cands = {}
            for ci, vt in enumerate(self.classes):
                g = vt.group(slot)
                if g:
                    cands.setdefault((g[0], g[1]), []).append(ci)
            (nm, base), cls = max(cands.items(), key=lambda kv: (len(kv[1]), -kv[1][0]))
            self.member_qual[slot] = ("%s::%s" % (self.class_names[cls[0]], nm), base, cls[0])
        self.locals = {}
        self.floats = set()        # engine values (scope, index) typed float (`#floats`)

    def resolve_qual(self, qname):
        """`Class::member` -> ('m', base) or None."""
        cls, _, nm = qname.rpartition("::")
        ci = self.class_by_name.get(cls)
        if ci is None or nm not in self.classes[ci].by_name:
            return None
        vt = self.classes[ci]
        return ("m", vt.groups[vt.by_name[nm]][1])

    def member_group(self, idx):
        """A member slot reached without knowing the class: (name, base, type) or None."""
        mn = self.member_name.get(idx)
        if mn and self.member_by_name.get(mn[0]) == mn[1]:
            for vt in self.classes:
                g = vt.group(idx)
                if g and g[0] == mn[0]:
                    return mn[0], mn[1], g[3]
        q = self.member_qual.get(idx)
        if q:
            g = self.classes[q[2]].group(idx)
            return q[0], q[1], g[3]
        return None

    def local_tab(self, fi):
        t = self.locals.get(fi)
        if t is None:
            f = self.s.funcs[fi]
            t = self.locals[fi] = VarTab(f.locals, self.s.vstrs, 0, split=f.info[0])
        return t

    # ---- what a name in source means (the parser's rules; the printer checks its names with them)
    def resolve_bare(self, fi, name):
        t = self.local_tab(fi)
        if name in t.by_name:
            return ("l", t.groups[t.by_name[name]][1])
        r = self.resolve_this(fi, name, owner_only=True)
        if r:
            return r
        if name in self.globals.by_name:
            return ("g", self.globals.groups[self.globals.by_name[name]][1])
        return None

    def resolve_this(self, fi, name, owner_only=False):
        ci = self.owner.get(fi)
        if ci is not None:
            vt = self.classes[ci]
            if name in vt.by_name:
                return ("m", vt.groups[vt.by_name[name]][1])
            if owner_only:
                return None
        if name in self.member_by_name:
            return ("m", self.member_by_name[name])
        return None

    def resolve_global(self, name):
        if name in self.globals.by_name:
            return ("g", self.globals.groups[self.globals.by_name[name]][1])
        return None

    # ---- variable naming: -> (text, base index, type, flags) or None
    def member_of(self, fi, idx):
        ci = self.owner.get(fi)
        if ci is not None:
            g = self.classes[ci].group(idx)
            if g:
                return g
        mg = self.member_group(idx)
        if mg:
            return (mg[0], mg[1], 1, mg[2], 1, 0)
        return None

    def type_of_ref(self, fi, n):
        """Expression type of a variable reference."""
        if n.idx < 0:
            return "f" if (n.scope, n.idx) in self.floats else "?"

        if n.scope == "l":
            g = self.local_tab(fi).group(n.idx)
        elif n.scope == "g":
            g = self.globals.group(n.idx)
        else:
            g = self.member_of(fi, n.idx)
        return ETYPE.get(g[3], "?") if g else "?"

    def default_mode(self, fi, n):
        if n.scope == "l" and n.idx >= 0:
            g = self.local_tab(fi).group(n.idx)
            if g and g[4] & 4:
                return 4
        return 2

    # ---- types
    def etype(self, fi, n):
        t = type(n)
        if t is Num:
            return "f" if n.float else "i"
        if t is Str:
            return "s"
        if t is Ref:
            return self.type_of_ref(fi, n)
        if t is Call:
            return ETYPE.get(self.s.funcs[n.func].ret.flags, "?")
        if t is New:
            return "o"
        if t is ObjCtx:
            if type(n.inner) is Ref and n.inner.idx >= 0 and n.inner.scope == "m":
                mg = self.member_group(n.inner.idx)
                return ETYPE.get(mg[2], "?") if mg else "?"
            return self.etype(fi, n.inner)
        if t is Bin:
            return "f" if BINOP[n.op][1] else "i"
        if t is Un:
            return "f" if UNOP[n.op][1] else "i"
        if t is Cast:
            return "i" if n.op == F2I else "f"
        if t is Assign:
            return self.etype(fi, n.lhs)
        if t is Cond:
            a = self.etype(fi, n.a)
            return a if a != "?" else self.etype(fi, n.b)
        if t is Logic or t is Push0:
            return "i"
        return "?"

    def default_bin_float(self, fi, lhs, rhs):
        return self.etype(fi, lhs) == "f" or self.etype(fi, rhs) == "f"

    def default_store_float(self, fi, lhs, value):
        lt = self.etype(fi, lhs)
        if lt == "?":
            return self.etype(fi, value) == "f"
        return lt == "f"
