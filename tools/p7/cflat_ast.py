"""the CFlat source tree and its code generator (the compiler's back end).

The decompiler (cflat_dec.py) lifts bytecode into these nodes; the compiler (cflat_cc.py) parses
source text into them; `gen_function` turns them into bytecode. Both directions share this one
code generator, so a decompiled function compiles back to the same bytes exactly when the
generator reproduces the game's original compiler, which is non-optimizing and template-driven
(measured over all 33,009 functions: every expression statement ends in `pop`, every function in
`push0; ret`, every string literal has its own STR entry, a switch tests its cases one by one with
`dup; const; eq; jz; pop` and joins each case body to the next with a `jmp`).

Each emitted instruction carries an anchor (node, slot); the `.dbg` locations are attached to
anchors as marks (node.marks[slot] = (file, mfile, line, mline)) and applied in emission order.
"""
from __future__ import annotations

import struct

# ----------------------------------------------------------------------------- opcodes
LOAD, ADDR, SYSREF, PUSHI, PUSHF, PUSHS, OBJCALL, JMP, JZ, JNZ, CALL, NEW = range(12)
POP, ST, STADD, STSUB, STF, STFADD, STFSUB = 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12
SETSYS, SETSYSADD, SETSYSSUB, SETSYSF, SETSYSFADD, SETSYSFSUB = 0x13, 0x14, 0x15, 0x16, 0x17, 0x18
RETOBJ, DUP, RET, F2I, I2F, PUSH0 = 0x39, 0x3A, 0x3C, 0x3D, 0x3E, 0x3F

# binary operators: opcode -> (symbol, float?)
BINOP = {0x19: ("+", 0), 0x1A: ("-", 0), 0x1B: ("*", 0), 0x1C: ("/", 0), 0x1D: ("%", 0),
         0x1E: ("|", 0), 0x1F: ("&", 0), 0x21: (">>", 0), 0x22: ("<<", 0), 0x24: ("^", 0),
         0x26: ("+", 1), 0x27: ("-", 1), 0x28: ("*", 1), 0x29: ("/", 1), 0x2A: ("%", 1),
         0x2C: ("==", 0), 0x2D: ("!=", 0), 0x2E: ("<", 0), 0x2F: ("<=", 0), 0x30: (">", 0), 0x31: (">=", 0),
         0x32: ("==", 1), 0x33: ("!=", 1), 0x34: ("<", 1), 0x35: ("<=", 1), 0x36: (">", 1), 0x37: (">=", 1)}
BINOP_CODE = {v: k for k, v in BINOP.items()}
FLOATABLE = {"+", "-", "*", "/", "%", "==", "!=", "<", "<=", ">", ">="}
COMPARE = {"==", "!=", "<", "<=", ">", ">="}
UNOP = {0x20: ("-", 0), 0x23: ("!", 0), 0x25: ("~", 0), 0x2B: ("-", 1)}
UNOP_CODE = {v: k for k, v in UNOP.items()}
# stores: opcode -> (symbol, float?, system?)
STORE = {ST: ("=", 0, 0), STADD: ("+=", 0, 0), STSUB: ("-=", 0, 0), STF: ("=", 1, 0), STFADD: ("+=", 1, 0),
         STFSUB: ("-=", 1, 0), SETSYS: ("=", 0, 1), SETSYSADD: ("+=", 0, 1), SETSYSSUB: ("-=", 0, 1),
         SETSYSF: ("=", 1, 1), SETSYSFADD: ("+=", 1, 1), SETSYSFSUB: ("-=", 1, 1)}
STORE_CODE = {v: k for k, v in STORE.items()}

TYPE_OF_VAL = {1: "i", 2: "f", 3: "s", 4: "o"}      # VAL record type -> expression type


class CodegenError(Exception):
    pass


# ----------------------------------------------------------------------------- nodes
class Node:
    __slots__ = ("marks",)

    def __init__(self):
        self.marks = None

    def mark(self, slot, loc):
        if self.marks is None:
            self.marks = {}
        self.marks[slot] = loc


class Num(Node):
    """pushi (float=0) / pushf (float=1); `bits` is the raw u32 operand."""
    __slots__ = ("bits", "float")

    def __init__(self, bits, isfloat):
        super().__init__()
        self.bits, self.float = bits & 0xFFFFFFFF, isfloat


class Push0(Node):
    __slots__ = ()


class Str(Node):
    """pushs: a string literal (each literal its own STR entry, numbered in emission order)."""
    __slots__ = ("text", "index")

    def __init__(self, text: bytes, index=None):
        super().__init__()
        self.text, self.index = text, index


class Ref(Node):
    """load / addr / sysref of a variable. scope: 'l' local, 'g' global, 'm' member ('g'/'m' with
    idx < 0 are the system values: sys / class sys); mode 1 scalar, 2 indexed, 4 through a pointer
    (indexed); `index` the index expression (modes 2, 4)."""
    __slots__ = ("op", "scope", "idx", "mode", "index", "flags")

    def __init__(self, op, scope, idx, mode, index=None, flags=None):
        super().__init__()
        self.op, self.scope, self.idx, self.mode, self.index = op, scope, idx, mode, index
        self.flags = flags if flags is not None else ref_flags(scope, mode)


def ref_flags(scope, mode):
    return mode | (8 if scope in ("g", "m") else 0) | (0x10 if scope == "m" else 0)


def ref_from_flags(flags):
    mode = flags & 7
    if mode not in (1, 2, 4) or flags & ~0x1F:
        return None
    scope = "m" if flags & 0x10 else ("g" if flags & 8 else "l")
    if flags & 0x10 and not flags & 8:
        return None
    return scope, mode


class Call(Node):
    __slots__ = ("func", "args")

    def __init__(self, func, args):
        super().__init__()
        self.func, self.args = func, args


class New(Node):
    __slots__ = ("cls", "args")

    def __init__(self, cls, args):
        super().__init__()
        self.cls, self.args = cls, args


class ObjCtx(Node):
    """obj.inner: obj; objcall 0 (reserve); n args; objcall 1<<16|n (enter); inner; retobj.
    With n > 0 the inner node is a Call whose arguments are the n args (evaluated before enter)."""
    __slots__ = ("obj", "inner", "nargs")

    def __init__(self, obj, inner, nargs):
        super().__init__()
        self.obj, self.inner, self.nargs = obj, inner, nargs


class Bin(Node):
    __slots__ = ("op", "lhs", "rhs")

    def __init__(self, op, lhs, rhs):
        super().__init__()
        self.op, self.lhs, self.rhs = op, lhs, rhs


class Un(Node):
    __slots__ = ("op", "arg")

    def __init__(self, op, arg):
        super().__init__()
        self.op, self.arg = op, arg


class Cast(Node):
    """f2i / i2f."""
    __slots__ = ("op", "arg")

    def __init__(self, op, arg):
        super().__init__()
        self.op, self.arg = op, arg


class Assign(Node):
    """lhs (a Ref with op addr or sysref, or an ObjCtx around one) op= value; yields the old value."""
    __slots__ = ("op", "lhs", "value")

    def __init__(self, op, lhs, value):
        super().__init__()
        self.op, self.lhs, self.value = op, lhs, value


class Logic(Node):
    """a && b (jz keep) / a || b (jnz keep)."""
    __slots__ = ("op", "lhs", "rhs")

    def __init__(self, op, lhs, rhs):
        super().__init__()
        self.op, self.lhs, self.rhs = op, lhs, rhs


class Cond(Node):
    """c ? a : b  =  c; jz E; a; jmp END; E: b; END:"""
    __slots__ = ("cond", "a", "b")

    def __init__(self, cond, a, b):
        super().__init__()
        self.cond, self.a, self.b = cond, a, b


class Dup(Node):
    """dup of the value below (only as a raw escape)."""
    __slots__ = ()


# statements
class ExprStmt(Node):
    __slots__ = ("expr",)

    def __init__(self, expr):
        super().__init__()
        self.expr = expr


class Return(Node):
    __slots__ = ("expr",)        # None: push0; ret

    def __init__(self, expr):
        super().__init__()
        self.expr = expr


class If(Node):
    __slots__ = ("cond", "then", "els")   # els None: no else (no jmp)

    def __init__(self, cond, then, els):
        super().__init__()
        self.cond, self.then, self.els = cond, then, els


class While(Node):
    __slots__ = ("cond", "body")

    def __init__(self, cond, body):
        super().__init__()
        self.cond, self.body = cond, body


class DoWhile(Node):
    """HEAD: body; cond; jnz HEAD; EXIT:"""
    __slots__ = ("body", "cond")

    def __init__(self, body, cond):
        super().__init__()
        self.body, self.cond = body, cond


class For(Node):
    """init stmts; HEAD: cond; jz EXIT; jmp BODY; STEP: steps (each expr; pop); jmp HEAD;
    BODY: body; jmp STEP; EXIT:"""
    __slots__ = ("init", "cond", "steps", "body")

    def __init__(self, init, cond, steps, body):
        super().__init__()
        self.init, self.cond, self.steps, self.body = init, cond, steps, body


class Switch(Node):
    """sections: list of (label, body) with label a constant node (case) or None (default)."""
    __slots__ = ("subject", "sections")

    def __init__(self, subject, sections):
        super().__init__()
        self.subject, self.sections = subject, sections


class Case(Node):
    """A case label inside a Switch section (carries the marks of the label's instructions)."""
    __slots__ = ("value", "eqop")

    def __init__(self, value, eqop=0x2C):
        super().__init__()
        self.value, self.eqop = value, eqop


class Default(Node):
    __slots__ = ()


class Break(Node):
    __slots__ = ()


class Continue(Node):
    __slots__ = ()


class Goto(Node):
    __slots__ = ("label",)

    def __init__(self, label):
        super().__init__()
        self.label = label


class IfGoto(Node):
    """if (cond) goto L (op JZ: if (!cond)...; kept with its exact opcode)."""
    __slots__ = ("cond", "label", "op")

    def __init__(self, cond, label, op):
        super().__init__()
        self.cond, self.label, self.op = cond, label, op


class Label(Node):
    __slots__ = ("name",)

    def __init__(self, name):
        super().__init__()
        self.name = name


class Raw(Node):
    """One instruction as written (the escape hatch: `__asm(op, arg)`); counted, never wanted."""
    __slots__ = ("opc", "arg", "label")

    def __init__(self, opc, arg=None, label=None):
        super().__init__()
        self.opc, self.arg, self.label = opc, arg, label


# ----------------------------------------------------------------------------- code generation
class Gen:
    """Emits one function's code. `ctx` resolves functions/classes: ctx.call_arg(func) -> u32
    operand of `call` (function index | call-kind half), ctx.new_arg(cls) -> class index,
    ctx.ctor_argc(cls), ctx.argc(func), ctx.str_index(node) -> STR index."""

    def __init__(self, ctx):
        self.ctx = ctx
        self.code = []          # [op, arg, anchor]
        self.labels = {}        # label object -> instruction index
        self.loops = []         # (break_label, continue_label)
        self.named = {}         # source label name -> label object
        self.pending = None     # a 'pre' mark waiting for the next instruction
        self.pre = {}           # instruction index -> 'pre' mark applied there
        self.first_at = {}      # instruction index -> outermost node whose code starts there

    def enter(self, n):
        self.first_at.setdefault(len(self.code), n)
        if n.marks is not None and "pre" in n.marks:
            self.pending = n.marks["pre"]

    # ---- emission
    def emit(self, op, arg=None, anchor=None):
        if self.pending is not None:
            self.pre[len(self.code)] = self.pending
            self.pending = None
        self.code.append([op, arg, anchor])

    def label(self):
        return object()

    def place(self, lab):
        self.labels[lab] = len(self.code)

    def named_label(self, name):
        if name not in self.named:
            self.named[name] = self.label()
        return self.named[name]

    def finish(self):
        pcs, pc = [], 0
        for op, _, _ in self.code:
            pcs.append(pc)
            pc += 5 if op < 0x0C else 1
        pcs.append(pc)
        out = bytearray()
        anchors = []
        for op, arg, anchor in self.code:
            out.append(op)
            if op < 0x0C:
                if isinstance(arg, tuple):          # (label, keep)
                    lab, keep = arg
                    if lab not in self.labels:
                        raise CodegenError("undefined label")
                    arg = (keep << 24) | pcs[self.labels[lab]]
                out += struct.pack(">I", arg & 0xFFFFFFFF)
            anchors.append(anchor)
        return bytes(out), anchors

    # ---- expressions
    def expr(self, n):
        self.enter(n)
        t = type(n)
        if t is Num:
            self.emit(PUSHF if n.float else PUSHI, n.bits, (n, "op"))
        elif t is Push0:
            self.emit(PUSH0, None, (n, "op"))
        elif t is Str:
            self.emit(PUSHS, self.ctx.str_index(n), (n, "op"))
        elif t is Ref:
            if n.mode != 1:
                if n.index is None:
                    raise CodegenError("indexed reference without index")
                self.expr(n.index)
            elif n.index is not None:
                raise CodegenError("scalar reference with index")
            self.emit(n.op, ((n.idx << 8) | n.flags) & 0xFFFFFFFF, (n, "op"))
        elif t is Call:
            self.call_args(n)
            self.emit(CALL, self.ctx.call_arg(n.func), (n, "op"))
        elif t is New:
            if len(n.args) != self.ctx.ctor_argc(n.cls):
                raise CodegenError("constructor argument count")
            for a in n.args:
                self.expr(a)
            self.emit(NEW, self.ctx.new_arg(n.cls), (n, "op"))
        elif t is ObjCtx:
            self.expr(n.obj)
            self.emit(OBJCALL, 0, (n, "reserve"))
            if n.nargs:
                c = n.inner
                if type(c) is not Call or self.call_args(c) != n.nargs:
                    raise CodegenError("object call arguments")
                self.emit(OBJCALL, (1 << 16) | n.nargs, (n, "enter"))
                self.emit(CALL, self.ctx.call_arg(c.func), (c, "op"))
            else:
                self.emit(OBJCALL, 1 << 16, (n, "enter"))
                self.expr(n.inner)
            self.emit(RETOBJ, None, (n, "retobj"))
        elif t is Bin:
            self.expr(n.lhs)
            self.expr(n.rhs)
            self.emit(n.op, None, (n, "op"))
        elif t is Un or t is Cast:
            self.expr(n.arg)
            self.emit(n.op, None, (n, "op"))
        elif t is Assign:
            self.expr(n.lhs)
            self.expr(n.value)
            self.emit(n.op, None, (n, "op"))
        elif t is Logic:
            end = self.label()
            self.expr(n.lhs)
            self.emit(n.op, (end, 1), (n, "op"))
            self.expr(n.rhs)
            self.place(end)
        elif t is Cond:
            els, end = self.label(), self.label()
            self.expr(n.cond)
            self.emit(JZ, (els, 0), (n, "jz"))
            self.expr(n.a)
            self.emit(JMP, (end, 0), (n, "jmp"))
            self.place(els)
            self.expr(n.b)
            self.place(end)
        elif t is Dup:
            self.emit(DUP, None, (n, "op"))
        elif t is Raw:
            self.raw(n)
        else:
            raise CodegenError("not an expression: %s" % t.__name__)

    def call_args(self, n):
        """Emit a call's arguments (and a variadic callee's count); -> values pushed."""
        if self.ctx.variadic(n.func):
            for a in n.args:
                self.expr(a)
            self.emit(PUSHI, len(n.args), (n, "count"))
            return len(n.args) + 1
        if len(n.args) != self.ctx.argc(n.func):
            raise CodegenError("argument count")
        for a in n.args:
            self.expr(a)
        return len(n.args)

    def raw(self, n):
        arg = n.arg
        if n.label is not None:
            arg = (self.named_label(n.label), (n.arg or 0) >> 24)
        self.emit(n.opc, arg, (n, "op"))

    # ---- statements
    def block(self, stmts):
        for s in stmts:
            self.stmt(s)

    def stmt(self, s):
        self.enter(s)
        t = type(s)
        if t is ExprStmt:
            self.expr(s.expr)
            self.emit(POP, None, (s, "pop"))
        elif t is Return:
            if s.expr is None:
                self.emit(PUSH0, None, (s, "push0"))
            else:
                self.expr(s.expr)
            self.emit(RET, None, (s, "ret"))
        elif t is If:
            els = self.label()
            self.expr(s.cond)
            self.emit(JZ, (els, 0), (s, "jz"))
            self.block(s.then)
            if s.els is None:
                self.place(els)
            else:
                end = self.label()
                self.emit(JMP, (end, 0), (s, "else"))
                self.place(els)
                self.block(s.els)
                self.place(end)
        elif t is While:
            head, exit_ = self.label(), self.label()
            self.place(head)
            self.expr(s.cond)
            self.emit(JZ, (exit_, 0), (s, "jz"))
            self.loops.append((exit_, head))
            self.block(s.body)
            self.loops.pop()
            self.emit(JMP, (head, 0), (s, "back"))
            self.place(exit_)
        elif t is DoWhile:
            head, exit_, cond = self.label(), self.label(), self.label()
            self.place(head)
            self.loops.append((exit_, cond))
            self.block(s.body)
            self.loops.pop()
            self.place(cond)
            self.expr(s.cond)
            self.emit(JNZ, (head, 0), (s, "jnz"))
            self.place(exit_)
        elif t is For:
            self.block(s.init)
            head, exit_, body, step = self.label(), self.label(), self.label(), self.label()
            self.place(head)
            self.expr(s.cond)
            self.emit(JZ, (exit_, 0), (s, "jz"))
            self.emit(JMP, (body, 0), (s, "tobody"))
            self.place(step)
            self.block(s.steps)
            self.emit(JMP, (head, 0), (s, "tohead"))
            self.place(body)
            self.loops.append((exit_, step))
            self.block(s.body)
            self.loops.pop()
            self.emit(JMP, (step, 0), (s, "back"))
            self.place(exit_)
        elif t is Switch:
            self.switch(s)
        elif t is Break:
            if not self.loops:
                raise CodegenError("break outside a loop or switch")
            self.emit(JMP, (self.loops[-1][0], 0), (s, "op"))
        elif t is Continue:
            cont = next((c for _, c in reversed(self.loops) if c is not None), None)
            if cont is None:
                raise CodegenError("continue outside a loop")
            self.emit(JMP, (cont, 0), (s, "op"))
        elif t is Goto:
            self.emit(JMP, (self.named_label(s.label), 0), (s, "op"))
        elif t is IfGoto:
            self.expr(s.cond)
            self.emit(s.op, (self.named_label(s.label), 0), (s, "op"))
        elif t is Label:
            self.place(self.named_label(s.name))
        elif t is Raw:
            self.raw(s)
        else:
            raise CodegenError("not a statement: %s" % t.__name__)

    def switch(self, s):
        end = self.label()
        self.expr(s.subject)
        n = len(s.sections)
        tests = [self.label() for _ in range(n + 1)]   # tests[k]: where section k's test starts
        bodies = [self.label() for _ in range(n)]
        default = None
        self.loops.append((end, None))
        for k, (lab, body) in enumerate(s.sections):
            self.place(tests[k])
            self.enter(lab)
            if type(lab) is Default:
                default = bodies[k]
                self.emit(JMP, (tests[k + 1], 0), (lab, "skip"))
            else:
                self.emit(DUP, None, (lab, "dup"))
                self.expr(lab.value)
                self.emit(lab.eqop, None, (lab, "eq"))
                self.emit(JZ, (tests[k + 1], 0), (lab, "jz"))
                self.emit(POP, None, (lab, "pop"))
            self.place(bodies[k])
            self.block(body)
            self.emit(JMP, ((bodies[k + 1] if k + 1 < n else end), 0), (s, ("fall", k)))
        self.loops.pop()
        self.place(tests[n])
        self.emit(POP, None, (s, "tailpop"))
        if default is not None:
            self.emit(JMP, (default, 0), (s, "todefault"))
            self.emit(POP, None, (s, "deadpop"))
        self.place(end)


def gen_function(ctx, body, implicit_return=True):
    """-> Gen with .bytes and .anchors. The implicit `push0; ret` closes every function
    (measured: all 33,009 end so), anchored on the function context (slots 'end0', 'end')."""
    g = Gen(ctx)
    g.block(body)
    if implicit_return:
        g.enter(ctx)
        g.emit(PUSH0, None, (ctx, "end0"))
        g.emit(RET, None, (ctx, "end"))
    g.bytes, g.anchors = g.finish()
    return g


def resolve_loc(mark, cur):
    """A mark is (file, mfile, line, mline) or (None, line): the line alone, file and macro kept."""
    if mark[0] is None:
        if cur is None:
            raise CodegenError("a line mark without a file before it")
        return (cur[0], cur[1], mark[1], cur[3])
    return mark


def apply_marks(g):
    """Per instruction the location in force (marks apply in emission order). Code before the first
    mark (a statement a mod inserted at the top) takes the first mark's location; a function with no
    mark at all (a new one) file 0, line 0."""
    out = _apply_marks(g)
    if out is None:
        return [(0, 255, 0, 65535)] * len(g.anchors)
    first = next(x for x in out if x is not None)
    return [first if x is None else x for x in out]


def _apply_marks(g):
    cur, out, any_mark = None, [], False
    for k, (node, slot) in enumerate(g.anchors):
        p = g.pre.get(k)
        if p is not None:
            cur = resolve_loc(p, cur)
            any_mark = True
        m = node.marks
        if m and slot in m:
            cur = resolve_loc(m[slot], cur)
            any_mark = True
        out.append(cur)
    return out if any_mark else None


def place_marks(g, locs):
    """The decompiler's half: given the generated code's anchors and the wanted location of every
    instruction, attach the fewest marks that reproduce them (a mark where the location changes,
    on the outermost node whose code starts at that instruction, else on the instruction's own
    anchor). Marks are relative: (None, line) when only the line changes."""
    cur = None
    for k, (node, slot) in enumerate(g.anchors):
        want = locs[k]
        if want == cur:
            continue
        mark = (None, want[2]) if cur is not None and (cur[0], cur[1], cur[3]) == (want[0], want[1], want[3]) else want
        first = g.first_at.get(k)
        if first is not None:
            first.mark("pre", mark)
        else:
            node.mark(slot, mark)
        cur = want
