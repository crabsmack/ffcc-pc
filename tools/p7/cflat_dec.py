"""the CFlat decompiler: `.cft` + `.cft.dbg[.N]` -> pseudo-C (`.cfc`) with the scripts' names.

    python -I tools/p7/cflat_dec.py SCRIPT.cft [OUT.cfc]

A `.cfc` is the whole script as source: the declarations (globals, classes with members and
vtables, every function's prototype in table order) and every function with code as pseudo-C, plus
the `.dbg` locations as marks. Its text is game data: write it under <artifacts>/ only, never into
the repo. `cflat_cc.py` compiles it back; `cflat_roundtrip.py` checks the round trip on all scripts.

Source syntax beyond C (all of it read back by cflat_cc.py):
- `@L` before a statement or expression: the `.dbg` location of the code from there on, `@29:54`
  (file index 29 of `#files`, line 54), `@29:54/0:838` (inside a macro expanded at file 0, line
  838), `@57` (the line alone; file and macro unchanged). `X@{slot=L,...}` after a node: the
  location of one of its own instructions (a jump, a pop) where it differs from the code before.
- `sys(-N)` / `csys(-N)`: the engine's system values (CFlatRuntime2::onSystemVal /
  onClassSystemVal; the scripts carry no names for them).
- `+.` `==.` `=.` ... force the float opcode, `+:` ... the int one, where the operand types would
  pick the other; `(int)` / `(float)` are the f2i / i2f instructions.
- `builtin` / `native` / `virtual` = the function kinds 1 / 2 / 3, `= N` their system index or
  vtable slot, `...` a variadic function (the caller pushes the count), `__req(N)` its flag index.
- `unless (c) goto L;`, `__asm(op, arg);`, `__dup`, `__push0`, `__elem(a, k)`: escapes for code
  that fits no source form (counted in the round trip report; none are wanted).
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cflat_ast import (ADDR, BINOP, DUP, F2I, JMP, JNZ, JZ, LOAD, STORE, SYSREF, UNOP, Assign, Bin, Break, Call,  # noqa: E402
                       Case, Cast, CodegenError, Cond, Continue, Default, DoWhile, Dup, ExprStmt, For, Goto, If,
                       IfGoto, Label, Logic, New, Num, ObjCtx, Push0, Raw, Ref, Return, Str, Switch, Un, While,
                       apply_marks, gen_function, place_marks)
from cflat_lift import Lifter, LiftError  # noqa: E402
from cflat_model import NO_MACRO, Script, insns  # noqa: E402
from cflat_sym import IDENT, KIND, RTYPE, VTYPE, Symbols  # noqa: E402
from chunks import lit  # noqa: E402

MODES = ("struct", "goto", "asm")
OPNAME = {0: "load", 1: "addr", 2: "sysref", 3: "pushi", 4: "pushf", 5: "pushs", 6: "objcall", 7: "jmp",
          8: "jz", 9: "jnz", 10: "call", 11: "new"}
from cfa import NOARG  # noqa: E402

OPNAME.update(NOARG)


class FuncCtx:
    """The code generator's view of a script (cflat_ast.Gen's ctx)."""

    def __init__(self, s, str_index=None):
        self.s = s
        self.marks = None
        self._str = str_index

    def call_arg(self, fi):
        g = self.s.funcs[fi]
        hi = -1 if g.info[1] in (0, 1) else g.info[2]
        return ((hi & 0xFFFF) << 16) | fi

    def argc(self, fi):
        return self.s.funcs[fi].info[0]

    def variadic(self, fi):
        return bool(self.s.funcs[fi].info[4])

    def new_arg(self, c):
        return c

    def ctor_argc(self, c):
        f0 = self.s.classes[c].vtbl[0]
        return self.s.funcs[f0].info[0] if 0 <= f0 < len(self.s.funcs) else 0

    def str_index(self, n):
        return self._str(n) if self._str else n.index

    def mark(self, slot, loc):
        if self.marks is None:
            self.marks = {}
        self.marks[slot] = loc


def _var_of(e):
    if type(e) is Assign and type(e.lhs) is Ref and e.lhs.mode == 1 and e.lhs.op == ADDR:
        return (e.lhs.scope, e.lhs.idx)
    return None


def merge_for_inits(stmts):
    """`x = a; for (; c; x += 1)` -> `for (x = a; c; x += 1)`: the same code (the init statement is
    emitted first either way). The marks keep their instructions: the init's first mark becomes the
    loop's, the loop's first mark (its condition's first instruction) moves onto the condition."""
    for k, st in enumerate(stmts):
        for a in ("then", "els", "body"):
            v = getattr(st, a, None)
            if isinstance(v, list):
                merge_for_inits(v)
        if type(st) is Switch:
            for _, b in st.sections:
                merge_for_inits(b)
    k = 1
    while k < len(stmts):
        st, prev = stmts[k], stmts[k - 1]
        if (type(st) is For and not st.init and st.steps and type(prev) is ExprStmt
                and _var_of(prev.expr) is not None and _var_of(st.steps[0].expr) == _var_of(prev.expr)
                and not (st.cond.marks and "pre" in st.cond.marks)):
            if st.marks and "pre" in st.marks:
                st.cond.mark("pre", st.marks.pop("pre"))
            if prev.marks and "pre" in prev.marks:
                st.mark("pre", prev.marks.pop("pre"))
            st.init = [prev]
            del stmts[k - 1]
            continue
        k += 1


def decompile_function(s, fi):
    """-> (mode, body, implicit, ctx); body round-trips through the code generator, with the
    function's `.dbg` locations attached as marks."""
    f = s.funcs[fi]
    errors = []
    for mode in MODES:
        try:
            body, implicit = Lifter(s, fi, mode).lift()
            ctx = FuncCtx(s)
            g = gen_function(ctx, body, implicit)
        except (LiftError, CodegenError) as e:
            errors.append("%s: %s" % (mode, e))
            continue
        if g.bytes != f.code:
            errors.append("%s: code differs" % mode)
            continue
        if f.dbg is not None:
            place_marks(g, f.dbg)
        merge_for_inits(body)
        g2 = gen_function(ctx, body, implicit)
        if g2.bytes != f.code:
            raise AssertionError("for-init merge changed the code of %s" % f.sname)
        if f.dbg is not None:
            if apply_marks(g2) != f.dbg:
                raise AssertionError("marks do not reproduce the dbg records")
        return mode, body, implicit, ctx
    raise AssertionError("no mode lifted %s: %s" % (f.sname, errors))


# ------------------------------------------------------------------------------------- printing
def fmt_float(bits):
    """The shortest decimal that rounds to the same f32 (so `0.9`, not 0.8999999761581421)."""
    want = struct.pack(">I", bits)
    v = struct.unpack(">f", want)[0]
    if v == v and v not in (float("inf"), float("-inf")):
        for p in range(1, 18):
            t = "%.*g" % (p, v)
            if struct.pack(">f", float(t)) == want:
                t = repr(float(t))         # 90.0, not 9e+01 (the same double)
                if struct.pack(">f", float(t)) == want:
                    return t
    return "__f32(0x%08x)" % bits


def fmt_mark(m):
    if m[0] is None:
        return "%d" % m[1]
    f, mf, line, ml = m
    if (mf, ml) == NO_MACRO:
        return "%d:%d" % (f, line)
    return "%d:%d/%d:%d" % (f, line, mf, ml)


def fmt_slot(slot):
    return "%s%d" % slot if isinstance(slot, tuple) else slot


PREC = {"||": 3, "&&": 4, "|": 5, "^": 6, "&": 7, "==": 8, "!=": 8, "<": 9, "<=": 9, ">": 9, ">=": 9,
        "<<": 10, ">>": 10, "+": 11, "-": 11, "*": 12, "/": 12, "%": 12}
P_ASSIGN, P_COND, P_UNARY, P_POSTFIX, P_PRIMARY = 1, 2, 13, 14, 15


class Printer:
    def __init__(self, s, sym):
        self.s, self.sym = s, sym
        self.stats = {"placeholders": 0, "sysvals": 0, "explicit_ops": 0, "escapes": 0, "slot_marks": 0}
        self.fi = None

    # ---- names
    def local_names(self):
        return {g[0] for g in self.sym.local_tab(self.fi).groups}

    def var_text(self, n, via_obj=False):
        """Text of a reference's variable part (no index). Every name is checked against the
        parser's resolution rules (cflat_sym.resolve_*); one that would resolve elsewhere is
        qualified (`this.x`, `::x`) or, failing that, printed by index (`l$3`, a placeholder)."""
        sym = self.sym
        fi = self.fi
        if n.idx < 0:
            self.stats["sysvals"] += 1
            if n.scope == "g":
                return "sys(%d)" % n.idx
            if n.scope == "m":
                return "csys(%d)" % n.idx
            self.stats["placeholders"] += 1
            return "__lsys(%d)" % n.idx
        text = None
        if n.scope == "l":
            g = sym.local_tab(fi).group(n.idx)
            if g and sym.resolve_bare(fi, g[0]) == ("l", g[1]):
                text = g[0]
        elif n.scope == "g":
            g = sym.globals.group(n.idx)
            if g:
                text = g[0] if sym.resolve_bare(fi, g[0]) == ("g", g[1]) else "::" + g[0]
        elif via_obj:
            g = sym.member_group(n.idx)
            if g and ((("::" in g[0]) and sym.resolve_qual(g[0]) == ("m", g[1]))
                      or sym.member_by_name.get(g[0]) == g[1]):
                text = g[0]
        else:
            g = sym.member_of(fi, n.idx)
            if g:
                if "::" in g[0]:
                    if sym.resolve_qual(g[0]) == ("m", g[1]):
                        text = g[0]
                elif sym.resolve_bare(fi, g[0]) == ("m", g[1]):
                    text = g[0]
                elif sym.resolve_this(fi, g[0]) == ("m", g[1]):
                    text = "this." + g[0]
        if text is None:
            self.stats["placeholders"] += 1
            return {"l": "l$%d", "g": "g$%d", "m": "m$%d"}[n.scope] % n.idx
        if n.idx != g[1]:
            self.stats["escapes"] += 1
            return "__elem(%s, %d)" % (text, n.idx - g[1])
        return text

    def ref(self, n, via_obj=False):
        base = self.var_text(n, via_obj)
        if n.mode == 1:
            return base
        idx = self.expr(n.index, 0)
        default = 2 if via_obj or n.scope != "l" else self.sym.default_mode(self.fi, n)
        if n.mode != default:
            self.stats["escapes"] += 1
            return "__idx%d(%s, %s)" % (n.mode, base, idx)
        return "%s[%s]" % (base, idx)

    def func_name(self, fi):
        return self.sym.func_names[fi]

    # ---- expressions
    def obj_short(self, n):
        """ObjCtx printed as obj.f(args) / obj.member: -> the inner node, else None."""
        inner = n.inner
        if type(inner) is Call:
            pushed = len(inner.args) + (1 if self.s.funcs[inner.func].info[4] else 0)
            if n.nargs == pushed or (not n.nargs and not pushed):
                return inner
        if type(inner) is Ref and inner.scope == "m" and not n.nargs and (inner.mode != 4):
            return inner
        return None

    def expr(self, n, prec):
        text, p = self._expr(n)
        marks = n.marks
        if type(n) is ObjCtx:
            inner = self.obj_short(n)
            if inner is not None and inner.marks:
                marks = dict(marks or {})
                marks.update({k: v for k, v in inner.marks.items() if k != "pre"})
        if marks:
            slots = {k: v for k, v in marks.items() if k != "pre"}
            if slots:
                if p < P_POSTFIX:
                    text, p = "(" + text + ")", P_PRIMARY
                text += self.slot_marks(slots)
            if "pre" in marks:
                text, p = "@%s %s" % (fmt_mark(marks["pre"]), text), min(p, P_UNARY)
        if p < prec:
            return "(" + text + ")"
        return text

    def slot_marks(self, slots):
        self.stats["slot_marks"] += len(slots)
        return "@{" + ",".join("%s=%s" % (fmt_slot(k), fmt_mark(v)) for k, v in slots.items()) + "}"

    def _expr(self, n):
        t = type(n)
        fi = self.fi
        if t is Num:
            if n.float:
                return fmt_float(n.bits), P_PRIMARY
            v = n.bits - (1 << 32) if n.bits & 0x80000000 else n.bits
            return str(v), P_PRIMARY
        if t is Str:
            return lit(n.text), P_PRIMARY
        if t is Push0:
            self.stats["escapes"] += 1
            return "__push0", P_PRIMARY
        if t is Dup:
            self.stats["escapes"] += 1
            return "__dup", P_PRIMARY
        if t is Ref:
            text = self.ref(n)
            if n.op == ADDR or n.op == SYSREF:
                return "&" + text, P_UNARY
            return text, P_POSTFIX
        if t is Call:
            return "%s(%s)" % (self.func_name(n.func), ", ".join(self.expr(a, P_ASSIGN + 1) for a in n.args)), P_POSTFIX
        if t is New:
            return "new %s(%s)" % (self.sym.class_names[n.cls], ", ".join(self.expr(a, P_ASSIGN + 1) for a in n.args)), P_POSTFIX
        if t is ObjCtx:
            obj = self.expr(n.obj, P_POSTFIX)
            inner = self.obj_short(n)
            if inner is not None and (type(inner) is Call or inner.op == LOAD):
                pre = ("@%s " % fmt_mark(inner.marks["pre"])) if inner.marks and "pre" in inner.marks else ""
                body = self._expr(inner)[0] if type(inner) is Call else self.ref(inner, True)
                return "%s.%s%s" % (obj, pre, body), P_POSTFIX
            return "%s.(%s)" % (obj, self.expr(n.inner, 0)), P_POSTFIX
        if t is Bin:
            sym, isf = BINOP[n.op]
            p = PREC[sym]
            if sym in ("+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">="):
                if bool(isf) != self.sym.default_bin_float(fi, n.lhs, n.rhs):
                    sym += "." if isf else ":"
                    self.stats["explicit_ops"] += 1
            return "%s %s %s" % (self.expr(n.lhs, p), sym, self.expr(n.rhs, p + 1)), p
        if t is Un:
            sym, isf = UNOP[n.op]
            if sym == "-":
                if bool(isf) != (self.sym.etype(fi, n.arg) == "f"):
                    sym += "." if isf else ":"
                    self.stats["explicit_ops"] += 1
                a = self.expr(n.arg, P_UNARY)
                if a[:1] in "-0123456789.@" or a.startswith("__f32"):
                    a = "(" + a + ")"      # -(5) is neg of a literal; -5 is the literal
                return sym + a, P_UNARY
            return sym + self.expr(n.arg, P_UNARY), P_UNARY
        if t is Cast:
            return ("(int)" if n.op == F2I else "(float)") + self.expr(n.arg, P_UNARY), P_UNARY
        if t is Assign:
            sym, isf, _ = STORE[n.op]
            if bool(isf) != self.sym.default_store_float(fi, n.lhs, n.value):
                sym += "." if isf else ":"
                self.stats["explicit_ops"] += 1
            return "%s %s %s" % (self.lvalue(n.lhs), sym, self.expr(n.value, P_ASSIGN)), P_ASSIGN
        if t is Logic:
            sym = "&&" if n.op == JZ else "||"
            p = PREC[sym]
            return "%s %s %s" % (self.expr(n.lhs, p), sym, self.expr(n.rhs, p + 1)), p
        if t is Cond:
            return "%s ? %s : %s" % (self.expr(n.cond, P_COND + 1), self.expr(n.a, P_ASSIGN),
                                     self.expr(n.b, P_COND)), P_COND
        if t is Raw:
            raise AssertionError("raw in an expression")
        raise AssertionError("cannot print %s" % t.__name__)

    def lvalue(self, n):
        """An assignment's target: the reference without `&` (addr / sysref implied)."""
        pre = ""
        if n.marks and "pre" in n.marks:
            pre = "@%s " % fmt_mark(n.marks["pre"])
        slots = {k: v for k, v in (n.marks or {}).items() if k != "pre"}
        if type(n) is Ref:
            text = self.ref(n)
        elif type(n) is ObjCtx and type(n.inner) is Ref:
            inner = n.inner
            obj = self.expr(n.obj, P_POSTFIX)
            if self.obj_short(n) is inner:
                ipre = ("@%s " % fmt_mark(inner.marks["pre"])) if inner.marks and "pre" in inner.marks else ""
                text = "%s.%s%s" % (obj, ipre, self.ref(inner, True))
                slots.update({k: v for k, v in (inner.marks or {}).items() if k != "pre"})
            else:
                text = "%s.(%s)" % (obj, self.lvalue(inner))
        else:
            raise AssertionError("lvalue")
        if slots and type(n) is ObjCtx and self.obj_short(n) is n.inner:
            text = text + self.slot_marks(slots)
        elif slots:
            text = "(" + text + ")" + self.slot_marks(slots)
        return pre + text

    # ---- statements
    def block(self, stmts, ind, out):
        for st in stmts:
            self.stmt(st, ind, out)

    def stmt(self, st, ind, out):
        pad = "    " * ind
        pre = "@%s " % fmt_mark(st.marks["pre"]) if st.marks and "pre" in st.marks else ""
        slots = {k: v for k, v in (st.marks or {}).items() if k != "pre"}
        post = self.slot_marks(slots) if slots and type(st) not in (If, While, For, Switch) else ""
        t = type(st)
        if t is ExprStmt:
            out.append(pad + pre + self.expr(st.expr, 0) + ";" + post)
        elif t is Return:
            out.append(pad + pre + ("return;" if st.expr is None else "return %s;" % self.expr(st.expr, 0)) + post)
        elif t is If:
            # a mark before `} else` is the location of the jump over the else branch
            post = self.post(st, ("else",))
            out.append(pad + pre + "if (%s) {" % self.expr(st.cond, 0))
            self.block(st.then, ind + 1, out)
            cur, els = st, st.els
            while els is not None and len(els) == 1 and type(els[0]) is If and set(els[0].marks or ()) <= {"else"}:
                e = els[0]
                out.append(pad + self.close(cur, "else") + "} else if (%s) {" % self.expr(e.cond, 0))
                self.block(e.then, ind + 1, out)
                cur, els = e, e.els
            if els is not None:
                out.append(pad + self.close(cur, "else") + "} else {")
                self.block(els, ind + 1, out)
            out.append(pad + "}" + post)
        elif t is While:
            post = self.post(st, ("back",))
            out.append(pad + pre + "while (%s) {" % self.expr(st.cond, 0))
            self.block(st.body, ind + 1, out)
            out.append(pad + self.close(st, "back") + "}" + post)
        elif t is DoWhile:
            out.append(pad + pre + "do {")
            self.block(st.body, ind + 1, out)
            out.append(pad + "} while (%s);" % self.expr(st.cond, 0) + post)
        elif t is For:
            post = self.post(st, ("back",))
            init = ", ".join(self.clause(s) for s in st.init)
            steps = ", ".join(self.clause(s) for s in st.steps)
            out.append(pad + pre + "for (%s; %s; %s) {" % (init, self.expr(st.cond, 0), steps))
            self.block(st.body, ind + 1, out)
            out.append(pad + self.close(st, "back") + "}" + post)
        elif t is Switch:
            # a mark before a case label (or the closing brace) is the location of the jump that
            # ends the section before it; the first label's own mark stands before it
            n = len(st.sections)
            post = self.post(st, [("fall", k) for k in range(n)])
            out.append(pad + pre + "switch (%s) {" % self.expr(st.subject, 0))
            for k, (lab, body) in enumerate(st.sections):
                own = dict(lab.marks or {})
                lpre = ""
                if k == 0 and "pre" in own:
                    lpre = "@%s " % fmt_mark(own.pop("pre"))
                elif "pre" in own:
                    own["skip" if type(lab) is Default else "dup"] = own.pop("pre")
                if k > 0:
                    lpre = self.close(st, ("fall", k - 1))
                lslots = own
                lpost = self.slot_marks(lslots) if lslots else ""
                if type(lab) is Default:
                    out.append(pad + lpre + "default:" + lpost)
                else:
                    v = self.expr(lab.value, 0)
                    if lab.eqop != (0x32 if (type(lab.value) is Num and lab.value.float) else 0x2C):
                        v += " __eq(%d)" % lab.eqop
                        self.stats["escapes"] += 1
                    out.append(pad + lpre + "case %s:" % v + lpost)
                self.block(body, ind + 1, out)
            out.append(pad + (self.close(st, ("fall", n - 1)) if n else "") + "}" + post)
        elif t is Break:
            out.append(pad + pre + "break;" + post)
        elif t is Continue:
            out.append(pad + pre + "continue;" + post)
        elif t is Goto:
            self.stats["gotos"] = self.stats.get("gotos", 0) + 1
            out.append(pad + pre + "goto %s;" % st.label + post)
        elif t is IfGoto:
            self.stats["gotos"] = self.stats.get("gotos", 0) + 1
            kw = "if" if st.op == JNZ else "unless"
            out.append(pad + pre + "%s (%s) goto %s;" % (kw, self.expr(st.cond, 0), st.label) + post)
        elif t is Label:
            out.append(pre + "%s:" % st.name + post)
        elif t is Raw:
            self.stats["escapes"] += 1
            name = OPNAME.get(st.opc, "op%02X" % st.opc)
            if st.label is not None:
                a = st.label + (", %d" % (st.arg >> 24) if st.arg else "")
                out.append(pad + pre + "__asm(%s, %s);" % (name, a) + post)
            elif st.arg is None:
                out.append(pad + pre + "__asm(%s);" % name + post)
            else:
                out.append(pad + pre + "__asm(%s, %d);" % (name, st.arg) + post)
        else:
            raise AssertionError("cannot print %s" % t.__name__)

    def post(self, st, placed):
        """The statement's slot marks after it, but those `close` prints in place."""
        slots = {k: v for k, v in (st.marks or {}).items() if k != "pre" and k not in placed}
        return self.slot_marks(slots) if slots else ""

    def close(self, st, slot):
        m = (st.marks or {}).get(slot)
        return "@%s " % fmt_mark(m) if m is not None else ""

    def clause(self, s):
        """An expression statement inside for (...): its pop's mark after the parenthesized
        expression (`(i += 1)@{pop=12}`, read back onto the statement), its first mark before."""
        text = self.expr(s.expr, 0)
        slots = {k: v for k, v in (s.marks or {}).items() if k != "pre"}
        if slots:
            text = "(" + text + ")" + self.slot_marks(slots)
        if s.marks and "pre" in s.marks:
            text = "@%s %s" % (fmt_mark(s.marks["pre"]), text)
        return text

    # ---- declarations
    def var_decl(self, g, default_flags, param=False):
        name, base, count, vt, flags, vname = g
        tname = VTYPE.get(vt, "__type(%d)" % vt)
        attrs = ""
        if param and flags == 4 and count == 1:
            return "%s %s[]" % (tname, name)
        if flags != default_flags:
            attrs = "__flags(0x%x) " % flags
        nm = name.split("$")[0]
        if not (0 <= vname < len(self.s.vstrs)) or self.s.vstrs[vname].decode("latin1") != nm:
            attrs += "__name(%d) " % vname
        dim = "[%d]" % count if count > 1 else ""
        return "%s%s %s%s" % (attrs, tname, name, dim)

    def signature(self, fi):
        f = self.s.funcs[fi]
        argc, kind, sysidx, req, caller = f.info[:5]
        tab = self.sym.local_tab(fi)
        params = [self.var_decl(g, 1, True) for g in tab.groups if g[1] < argc]
        if caller:
            params.append("...")
        r = f.ret
        rt = RTYPE.get(r.flags, None) if (r.type, r.name) == (0, 1) else None
        if rt is None:
            rt = "__ret(%d, %d, %d)" % (r.type, r.flags, r.name)
        head = ""
        base = self.func_name(fi).split("::")[-1].split("$")[0]
        if f.name != base.encode("latin1") + b"\0":
            head += "__rawname(%s) " % lit(f.name)
        if kind:
            head += KIND.get(kind, "__kind(%d)" % kind) + " "
        if req != -1:
            head += "__req(%d) " % req
        if any(f.info[5:]):
            head += "__info(%s) " % ", ".join(map(str, f.info[5:]))
        tail = ""
        if kind or sysidx:
            tail = " = %d" % sysidx
        return "%s%s %s(%s)%s" % (head, rt, self.func_name(fi), ", ".join(params), tail)


def check_params(sym, f, fi):
    tab = sym.local_tab(fi)
    for g in tab.groups:
        if g[1] < f.info[0] < g[1] + g[2]:
            return False
    return True


def walk_nodes(stmts):
    """Every node under a list of statements (expressions included)."""
    stack = list(stmts)
    while stack:
        n = stack.pop()
        if n is None:
            continue
        yield n
        for a in n.__slots__:
            v = getattr(n, a, None)
            if isinstance(v, list):
                for x in v:
                    if isinstance(x, tuple):          # a switch section: (label, statements)
                        for y in x:
                            if isinstance(y, list):
                                stack.extend(y)
                            elif hasattr(y, "marks"):
                                stack.append(y)
                    elif hasattr(x, "marks"):
                        stack.append(x)
            elif hasattr(v, "marks"):
                stack.append(v)


def sys_key(n):
    """(scope, index) of an engine value reference (directly or on an object), else None."""
    if type(n) is ObjCtx and not n.nargs:
        n = n.inner
    if type(n) is Ref and n.idx < 0 and n.scope in ("g", "m"):
        return (n.scope, n.idx)
    return None


def infer_floats(bodies):
    """Engine values the code uses as floats more often than as ints (float operators, float
    stores, f2i of them, i2f into them)."""
    votes = {}

    def vote(n, isf):
        k = sys_key(n)
        if k is not None:
            v = votes.setdefault(k, [0, 0])
            v[1 if isf else 0] += 1
    for body in bodies:
        for n in walk_nodes(body):
            t = type(n)
            if t is Bin:
                vote(n.lhs, BINOP[n.op][1])
                vote(n.rhs, BINOP[n.op][1])
            elif t is Un and n.op in (0x20, 0x2B):
                vote(n.arg, UNOP[n.op][1])
            elif t is Cast:
                vote(n.arg, n.op == F2I)
            elif t is Assign:
                vote(n.lhs, STORE[n.op][1])
    return {k for k, (i, f) in votes.items() if f > i}


def decompile_script(s, report=None):
    """-> source text. `report` (a dict) receives per-function modes and the printer's counts."""
    sym = Symbols(s)
    pr = Printer(s, sym)
    out = ["// ffcc-pc P7 CFlat source v1 (tools/p7/cflat_dec.py): game data, never commit",
           "#script %s" % lit(s.name)]
    if s.pad_chunk:
        out.append("#pad")
    if s.dbg_name is not None:
        out.append("#dbg %s total %d splits %s pads %s" % (lit(s.dbg_name), s.dbg_total,
                                                            " ".join(map(str, s.dbg_splits)),
                                                            " ".join(str(int(p)) for p in s.dbg_pads)))
    out.append("#files {")
    out.extend("    %s" % lit(x) for x in s.fstrs)
    out.append("}")
    out.append("#names {")
    row = []
    for v in s.vstrs:
        t = v.decode("latin1")
        row.append(t if IDENT.match(t) else lit(v))
        if len(row) == 12:
            out.append("    " + " ".join(row))
            row = []
    if row:
        out.append("    " + " ".join(row))
    out.append("}")
    # lift every function first: their uses type the engine values (`#floats`)
    lifted = {fi: decompile_function(s, fi) for fi, f in enumerate(s.funcs) if f.code}
    sym.floats = infer_floats(body for _, body, _, _ in lifted.values())
    if sym.floats:
        out.append("#floats {")
        fl = ["%s(%d)" % ("sys" if sc == "g" else "csys", ix) for sc, ix in sorted(sym.floats, key=lambda x: (x[0], -x[1]))]
        out.extend("    " + " ".join(fl[k:k + 10]) for k in range(0, len(fl), 10))
        out.append("}")
    out.append("")
    out.append("// globals")
    for g in sym.globals.groups:
        out.append(pr.var_decl(g, 1) + ";")
    out.append("")
    out.append("// classes")
    for ci, c in enumerate(s.classes):
        raw = "" if c.name == sym.class_names[ci].encode("latin1") + b"\0" else " __rawname(%s)" % lit(c.name)
        out.append("class %s%s __info(%s) {" % (sym.class_names[ci], raw, ", ".join(map(str, c.info))))
        for g in sym.classes[ci].groups:
            out.append("    " + pr.var_decl(g, 1) + ";")
        out.append("    vtable {")
        out.extend("        %d: %d /* %s */" % (k, v, sym.func_names[v] if 0 <= v < len(s.funcs) else "?")
                   for k, v in enumerate(c.vtbl) if v != -1)
        out.append("    }")
        out.append("}")
    out.append("")
    out.append("// functions (table order)")
    for fi, f in enumerate(s.funcs):
        if not check_params(sym, f, fi):
            raise AssertionError("a variable group straddles the parameters of %s" % f.sname)
        out.append(pr.signature(fi) + ";")
    out.append("")
    # definitions in source order: by their first string literal (each literal is numbered where
    # the original source had it), the others after their table-order predecessor
    keys, last = {}, -1
    for fi, f in enumerate(s.funcs):
        if not f.code:
            continue
        idx = [arg for _, op, arg in insns(f.code) if op == 5]
        if idx:
            last = min(idx)
        keys[fi] = (last, 0 if idx else 1, fi)
    modes = {}
    for fi in sorted(keys, key=keys.get):
        f = s.funcs[fi]
        mode, body, implicit, ctx = lifted[fi]
        modes[mode] = modes.get(mode, 0) + 1
        if report is not None:
            report.setdefault("functions", []).append((fi, f.sname, mode))
        pr.fi = fi
        out.append(("__noreturn " if not implicit else "") + pr.signature(fi) + " {")
        tab = sym.local_tab(fi)
        for g in tab.groups:
            if g[1] >= f.info[0]:
                out.append("    " + pr.var_decl(g, 0) + ";")
        pr.block(body, 1, out)
        end = ""
        if ctx.marks:
            if "pre" in ctx.marks:
                end = "@%s " % fmt_mark(ctx.marks["pre"])
            slots = {k: v for k, v in ctx.marks.items() if k != "pre"}
            out.append(end + "}" + (pr.slot_marks(slots) if slots else ""))
        else:
            out.append("}")
        out.append("")
    if report is not None:
        report["modes"] = modes
        report["stats"] = pr.stats
    return "\n".join(out) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("script")
    ap.add_argument("out", nargs="?")
    a = ap.parse_args()
    text = decompile_script(Script.load(Path(a.script)))
    if a.out:
        Path(a.out).write_text(text, encoding="utf-8", newline="\n")
    else:
        sys.stdout.buffer.write(text.encode("utf-8"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
