"""The compile step of the DOL's units in tools/android/build.py: tools/port/cc.py's, through assembly, then llvm-objcopy.

    python -I tools/android/ccg.py OBJCOPY|- [--weaken-symbol=S ...] -- <python cc.py LOG DEP OBJ -- compiler ...>

.init_array becomes gctor_array (port/runtime/reset.cpp runs it) and MSL's C inline definitions become weak: what
tools/linux/inwsl.py's rule ccg does in a shell line, which ninja has none of on Windows. "-" for OBJCOPY leaves both alone (a
port unit built with the game's contraction, port/p7/seats_link.cpp).

Through assembly for one instruction. The game's -(a*b - c) is the console's fnmsubs: fused, then negated, so 0*0 - 0 gives -0.
x86 clang keeps that (vfmsub, then the sign flipped). arm64 clang folds it into FNMADD, which negates the product and the
addend first and adds: +0. The value is the same, the sign of a zero isn't, and peers of an online game compare the bits
(measured 2026-12-30: CGObject::update's windVec, mp2_dungeon field 730). So each FNMADD becomes
FMADD and FNEG. (29 places in the DOL's units. One written -(a*b) - c would want FNMADD, x86's vfnmsub: the Windows build has none.)
"""
import os
import re
import subprocess
import sys

i = sys.argv.index("--")
objcopy, weak, cmd = sys.argv[1], sys.argv[2:i], sys.argv[i + 1:]
j = cmd.index("--")
obj, compiler = cmd[j - 1], cmd[j + 1]
arm = "--target=aarch64" in open(next(a for a in cmd if a.startswith("@"))[1:], encoding="utf-8").read()
subprocess.run([*cmd, "-S"] if arm else cmd, check=True)   # cc.py: a failed compile leaves no object
if os.path.exists(obj) and arm:
    with open(obj, encoding="latin-1", newline="") as f:   # the strings are Shift-JIS bytes
        text = f.read()
    os.unlink(obj)   # nothing that isn't an object stays there
    text = re.sub(r"^(\s*)fnmadd\t([sd]\d+), ([^\r\n]*)(\r?)$", r"\1fmadd\t\2, \3\4\n\1fneg\t\2, \2\4", text, flags=re.M)
    if re.search(r"^\s*fnmadd", text, re.M):
        raise SystemExit(f"{obj}: an fnmadd this step doesn't know")
    with open(obj + ".s", "w", encoding="latin-1", newline="") as f:
        f.write(text)
    subprocess.run([compiler, "--target=aarch64-linux-android29", "-c", obj + ".s", "-o", obj], check=True)
    os.unlink(obj + ".s")
if os.path.exists(obj) and objcopy != "-":
    subprocess.run([objcopy, "--rename-section", ".init_array=gctor_array", *weak, obj], check=True)
