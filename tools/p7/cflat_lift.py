"""CFlat bytecode -> source tree (cflat_ast nodes), the decompiler's front half.

The lifter parses a function's instructions with the original compiler's templates (cflat_ast's
code generator is their definition): expression statements, return, if/else, while, for, switch,
break/continue, `&&`/`||` (jumps that keep their value), `?:`. A jump that fits no template becomes
a `goto` (mode "goto"), and a function that does not lift at all becomes `__asm` lines (mode
"asm", one Raw node per instruction): the decompiler tries the modes in that order and keeps the
first whose output the code generator turns back into the same bytes.
"""
from __future__ import annotations

from cflat_ast import (ADDR, BINOP, CALL, DUP, F2I, I2F, JMP, JNZ, JZ, LOAD, NEW, OBJCALL, POP, PUSH0, PUSHF,
                       PUSHI, PUSHS, RET, RETOBJ, STORE, SYSREF, UNOP, Assign, Bin, Break, Call, Case, Cast,
                       Cond, Continue, Default, DoWhile, Dup, ExprStmt, For, Goto, If, IfGoto, Label, Logic, New, Num,
                       ObjCtx, Push0, Raw, Ref, Return, Str, Switch, Un, While, ref_from_flags)
from cflat_model import insns, s32


class LiftError(Exception):
    pass


class _Frame:
    """The two slots `objcall 0` reserves (never a value)."""
    __slots__ = ("nargs",)

    def __init__(self):
        self.nargs = None


class Lifter:
    def __init__(self, script, fidx, mode="struct"):
        self.s = script
        self.f = script.funcs[fidx]
        self.mode = mode
        self.ins = list(insns(self.f.code))
        self.at = {pc: i for i, (pc, _, _) in enumerate(self.ins)}
        self.at[len(self.f.code)] = len(self.ins)
        self.goto_targets = set()      # instruction indices that need a label
        self.labels_needed = set()
        self.back_to = set()           # instruction indices some later jmp jumps back to
        self.dowhile = {}              # do-while head -> its jnz
        for k, (_, op, arg) in enumerate(self.ins):
            t = self.at.get(arg & 0xFFFFFF) if op in (JMP, JNZ) else None
            if op == JMP and t is not None and t <= k:
                self.back_to.add(t)
            if op == JNZ and not arg >> 24 and t is not None and t <= k:
                self.dowhile[t] = k

    # ------------------------------------------------------------------ helpers
    def tgt(self, i):
        pc, op, arg = self.ins[i]
        t = self.at.get(arg & 0xFFFFFF)
        if t is None:
            raise LiftError("jump into an instruction")
        return t

    def keep(self, i):
        return self.ins[i][2] >> 24

    def op(self, i):
        return self.ins[i][1] if 0 <= i < len(self.ins) else None

    def label_name(self, i):
        return "L%04X" % (self.ins[i][0] if i < len(self.ins) else len(self.f.code))

    # ------------------------------------------------------------------ entry
    def lift(self):
        n = len(self.ins)
        implicit = n >= 2 and self.ins[-2][1] == PUSH0 and self.ins[-1][1] == RET
        end = n - 2 if implicit else n
        if self.mode == "asm":
            return self.asm(end), implicit
        for _ in range(8):
            self.labels_needed = set(self.goto_targets)
            self.placed = set()
            body = self.block(0, end, None, None)
            if end in self.labels_needed:
                body.append(Label(self.label_name(end)))
                self.placed.add(end)
            missing = self.goto_targets - self.placed
            if not missing and self.goto_targets <= self.labels_needed:
                return body, implicit
            if missing & self.labels_needed:
                raise LiftError("goto target inside an expression")
        raise LiftError("labels did not settle")

    def asm(self, end):
        out = []
        targets = {self.tgt(i) for i, (_, op, _) in enumerate(self.ins) if op in (JMP, JZ, JNZ)}
        for i, (pc, op, arg) in enumerate(self.ins[:end]):
            if i in targets:
                out.append(Label(self.label_name(i)))
            if op in (JMP, JZ, JNZ):
                out.append(Raw(op, arg & 0xFF000000, self.label_name(self.tgt(i))))
            else:
                out.append(Raw(op, arg))
        if end in targets:
            out.append(Label(self.label_name(end)))
        if any(t > end for t in targets):
            raise LiftError("jump into the implicit return")
        return out

    # ------------------------------------------------------------------ statements
    def block(self, lo, hi, brk, cont):
        out = []
        i = lo
        while i < hi:
            if i in self.labels_needed:
                out.append(Label(self.label_name(i)))
                self.placed.add(i)
            st, i = self.stmt(i, hi, brk, cont)
            out.append(st)
        if i != hi:
            raise LiftError("block overran")
        return out

    def stmt(self, i, hi, brk, cont):
        op = self.op(i)
        if op == JMP:
            t = self.tgt(i)
            if t == brk:
                return Break(), i + 1
            if t == cont:
                return Continue(), i + 1
            return self.goto(t), i + 1
        loop = self.try_dowhile(i, hi) or self.try_loop(i, hi, brk, cont)
        if loop:
            return loop
        stack = []
        j = self.run(i, None, stack, True)
        top = j
        op = self.op(j)
        if op == POP and len(stack) == 1:
            return ExprStmt(stack[0]), j + 1
        if op == RET and len(stack) == 1:
            e = stack[0]
            return Return(None if type(e) is Push0 else e), j + 1
        if op == JZ and len(stack) == 1 and not self.keep(j):
            return self.if_stmt(stack[0], j, hi, brk, cont)
        if op == JNZ and len(stack) == 1 and not self.keep(j):
            return IfGoto(stack[0], self.goto_label(self.tgt(j)), JNZ), j + 1
        if op in (DUP, JMP) and len(stack) == 1:
            return self.switch(stack[0], j, hi, brk, cont)
        raise LiftError("statement ends in op %02X with %d values at %d" % (op if op is not None else -1, len(stack), top))

    def goto(self, t):
        if self.mode != "goto":
            raise LiftError("goto")
        return Goto(self.goto_label(t))

    def goto_label(self, t):
        if self.mode != "goto":
            raise LiftError("goto")
        self.goto_targets.add(t)
        return self.label_name(t)

    def if_stmt(self, cond, j, hi, brk, cont):
        t = self.tgt(j)
        if not (j < t <= hi):
            return IfGoto(cond, self.goto_label(t), JZ), j + 1
        if t - 1 > j and self.op(t - 1) == JMP:
            e = self.tgt(t - 1)
            if t <= e <= hi:
                saved = (set(self.goto_targets), set(self.placed))
                try:
                    then = self.block(j + 1, t - 1, brk, cont)
                    els = self.block(t, e, brk, cont)
                    return If(cond, then, els), e
                except LiftError:
                    self.goto_targets, self.placed = saved
        return If(cond, self.block(j + 1, t, brk, cont), None), t

    def cond_at(self, i):
        """An expression from i ending in a plain jz -> (cond, index of the jz) or None."""
        stack = []
        try:
            j = self.run(i, None, stack, True)
        except LiftError:
            return None
        if self.op(j) == JZ and len(stack) == 1 and not self.keep(j):
            return stack[0], j
        return None

    def try_dowhile(self, i, hi):
        """do { body } while (cond): HEAD: body; cond; jnz HEAD; EXIT:"""
        k = self.dowhile.get(i)
        if k is None or k >= hi:
            return None
        del self.dowhile[i]
        try:
            body, p = [], i
            while p < k:
                stack = []
                try:
                    j = self.run(p, None, stack, True)
                except LiftError:
                    j = None
                if j == k and len(stack) == 1:
                    return DoWhile(body, stack[0]), k + 1
                st, p = self.stmt(p, k, k + 1, None)
                body.append(st)
            return None
        finally:
            self.dowhile[i] = k

    def try_loop(self, i, hi, brk, cont):
        # a loop starts where some later jmp jumps back to
        if i not in self.back_to:
            return None
        c = self.cond_at(i)
        if c is None:
            return None
        cond, j = c
        ex = self.tgt(j)
        if not (j < ex <= hi + 1):
            return None
        # for: cond; jz EXIT; jmp BODY; STEP: steps; jmp HEAD; BODY: body; jmp STEP; EXIT:
        if self.op(j + 1) == JMP:
            body = self.tgt(j + 1)
            step = j + 2
            if (step < body < ex and self.op(body - 1) == JMP and self.tgt(body - 1) == i
                    and self.op(ex - 1) == JMP and self.tgt(ex - 1) == step and ex - 1 >= body and ex <= hi):
                steps = self.block(step, body - 1, None, None)
                if all(type(s) is ExprStmt for s in steps):
                    b = self.block(body, ex - 1, ex, step)
                    return For([], cond, steps, b), ex
        # while: HEAD: cond; jz EXIT; body; jmp HEAD; EXIT:
        if ex <= hi and self.op(ex - 1) == JMP and self.tgt(ex - 1) == i and ex - 1 > j:
            b = self.block(j + 1, ex - 1, ex, i)
            return While(cond, b), ex
        return None

    def switch(self, subject, i, hi, brk, cont):
        sections = []          # (label node, body start, next test)
        pos = i
        has_default = None
        while True:
            if (self.op(pos) == DUP and self.op(pos + 1) in (PUSHI, PUSHF, PUSHS, PUSH0)
                    and self.op(pos + 2) in (0x2C, 0x32) and self.op(pos + 3) == JZ and not self.keep(pos + 3)
                    and self.op(pos + 4) == POP):
                val = self.const(pos + 1)
                nxt = self.tgt(pos + 3)
                sections.append((Case(val, self.op(pos + 2)), pos + 5, nxt))
            elif self.op(pos) == JMP and self.tgt(pos) > pos and has_default is None:
                nxt = self.tgt(pos)
                has_default = len(sections)
                sections.append((Default(), pos + 1, nxt))
            else:
                break
            if not (nxt > pos and self.op(nxt - 1) == JMP):
                raise LiftError("switch section layout")
            pos = nxt
        if not sections or self.op(pos) != POP:
            raise LiftError("switch tail")
        if has_default is not None:
            dflt_body = sections[has_default][1]
            if not (self.op(pos + 1) == JMP and self.tgt(pos + 1) == dflt_body and self.op(pos + 2) == POP):
                raise LiftError("switch default tail")
            end = pos + 3
        else:
            end = pos + 1
        if end > hi:
            raise LiftError("switch overruns its block")
        out = []
        for k, (lab, start, nxt) in enumerate(sections):
            fall = nxt - 1
            want = sections[k + 1][1] if k + 1 < len(sections) else end
            if self.tgt(fall) != want:
                raise LiftError("switch fallthrough")
            out.append((lab, self.block(start, fall, end, cont)))
        return Switch(subject, out), end

    def const(self, i):
        pc, op, arg = self.ins[i]
        if op == PUSHI:
            return Num(arg, 0)
        if op == PUSHF:
            return Num(arg, 1)
        if op == PUSHS:
            return Str(self.s.strs[arg], arg)
        return Push0()

    # ------------------------------------------------------------------ expressions
    def run(self, i, stop, stack, top):
        """Lift instructions from i into `stack` until `stop` (sub-expression) or, at top level, a
        statement's last instruction (returned)."""
        ins = self.ins
        n = len(ins)
        frames = []
        while i != stop:
            if i >= n:
                if top:
                    return i
                raise LiftError("ran off the end")
            pc, op, arg = ins[i]
            if top and len(stack) == 1 and not frames and (op in (POP, RET, DUP, JNZ) and not (op == JNZ and arg >> 24)):
                if op != DUP or self.op(i + 1) in (PUSHI, PUSHF, PUSHS, PUSH0) and self.op(i + 2) in (0x2C, 0x32):
                    return i
            if op in (LOAD, ADDR, SYSREF):
                sm = ref_from_flags(arg & 0xFF)
                if sm is None:
                    raise LiftError("reference flags %02x" % (arg & 0xFF))
                scope, mode = sm
                idx = s32(arg) >> 8
                if op == SYSREF and idx >= 0:
                    raise LiftError("sysref of a variable")
                index = None
                if mode != 1:
                    index = self.pop(stack)
                stack.append(Ref(op, scope, idx, mode, index))
            elif op == PUSHI:
                stack.append(Num(arg, 0))
            elif op == PUSHF:
                stack.append(Num(arg, 1))
            elif op == PUSHS:
                stack.append(Str(self.s.strs[arg], arg))
            elif op == PUSH0:
                stack.append(Push0())
            elif op == OBJCALL:
                if arg == 0:
                    fr = _Frame()
                    stack.append(fr)
                    frames.append((fr, len(stack)))
                elif arg >> 16 == 1:
                    k = arg & 0xFFFF
                    if not frames or len(stack) - k != frames[-1][1] or frames[-1][0].nargs is not None:
                        raise LiftError("objcall enter")
                    frames[-1][0].nargs = k
                else:
                    raise LiftError("objcall %x" % arg)
            elif op == RETOBJ:
                v = self.pop(stack)
                if not frames:
                    raise LiftError("retobj outside an object")
                fr, depth = frames.pop()
                if fr.nargs is None or len(stack) != depth or stack[-1] is not fr:
                    raise LiftError("retobj frame")
                stack.pop()
                obj = self.pop(stack)
                if fr.nargs and (type(v) is not Call or
                                 len(v.args) + (1 if self.s.funcs[v.func].info[4] else 0) != fr.nargs):
                    raise LiftError("object call arguments")
                stack.append(ObjCtx(obj, v, fr.nargs))
            elif op == CALL:
                fi = arg & 0xFFFF
                if fi >= len(self.s.funcs):
                    raise LiftError("call index")
                g = self.s.funcs[fi]
                hi = -1 if g.info[1] in (0, 1) else g.info[2]
                if (arg >> 16) != (hi & 0xFFFF):
                    raise LiftError("call kind half")
                argc = g.info[0]
                if g.info[4]:      # useCallerArgs: the count is pushed last (callSetup)
                    cnt = self.pop(stack)
                    if type(cnt) is not Num or cnt.float or cnt.bits > 64:
                        raise LiftError("variadic count")
                    argc = cnt.bits
                args = [self.pop(stack) for _ in range(argc)][::-1]
                stack.append(Call(fi, args))
            elif op == NEW:
                if arg >= len(self.s.classes):
                    raise LiftError("new index")
                c = self.s.classes[arg]
                f0 = c.vtbl[0]
                argc = self.s.funcs[f0].info[0] if 0 <= f0 < len(self.s.funcs) else 0
                args = [self.pop(stack) for _ in range(argc)][::-1]
                stack.append(New(arg, args))
            elif op in STORE:
                v = self.pop(stack)
                lhs = self.pop(stack)
                sysop = STORE[op][2]
                inner = lhs.inner if type(lhs) is ObjCtx and not lhs.nargs else lhs
                if type(inner) is not Ref or inner.op != (SYSREF if sysop else ADDR):
                    raise LiftError("store target")
                stack.append(Assign(op, lhs, v))
            elif op in BINOP:
                r = self.pop(stack)
                l_ = self.pop(stack)
                stack.append(Bin(op, l_, r))
            elif op in UNOP:
                stack.append(Un(op, self.pop(stack)))
            elif op in (F2I, I2F):
                stack.append(Cast(op, self.pop(stack)))
            elif op == DUP:
                if not stack or isinstance(stack[-1], _Frame):
                    raise LiftError("dup")
                stack.append(Dup())
            elif op in (JZ, JNZ) and arg >> 24:
                lhs = self.pop(stack)
                t = self.tgt(i)
                if t <= i:
                    raise LiftError("backward keep jump")
                sub = []
                self.run(i + 1, t, sub, False)
                if len(sub) != 1:
                    raise LiftError("logic operand")
                stack.append(Logic(op, lhs, sub[0]))
                i = t
                continue
            elif op == JZ:
                c = self.ternary(i, stack)
                if c is None:
                    if top and len(stack) == 1 and not frames:
                        return i
                    raise LiftError("conditional jump in an expression")
                i = c
                continue
            elif op in (JMP, RET, POP, JNZ):
                if top and not frames:
                    return i
                raise LiftError("op %02X in an expression" % op)
            else:
                raise LiftError("unknown op %02X" % op)
            i += 1
        if frames:
            raise LiftError("unclosed object call")
        return i

    def pop(self, stack):
        if not stack or isinstance(stack[-1], _Frame):
            raise LiftError("stack underflow")
        return stack.pop()

    def ternary(self, j, stack):
        """c ? a : b at jz j; on success replaces c on the stack and returns the index after."""
        t = self.tgt(j)
        if not (t - 1 > j and self.op(t - 1) == JMP):
            return None
        e = self.tgt(t - 1)
        if e < t:
            return None
        try:
            a, b = [], []
            self.run(j + 1, t - 1, a, False)
            self.run(t, e, b, False)
        except LiftError:
            return None
        if len(a) != 1 or len(b) != 1:
            return None
        c = self.pop(stack)
        stack.append(Cond(c, a[0], b[0]))
        return e
