"""Ninja's compile step for tools/port/build.py: run a compiler, keep its diagnostics, never fail.

    python -I tools/port/cc.py LOG DEPFILE OUT -- <compiler command ...>

Writes LOG = one JSON header line {"rc", "seconds"} then the compiler's output. A failing unit
doesn't stop the build (build.py reports it in units.failed and links what compiled), so this
always exits 0. On failure OUT (the .obj) is removed and DEPFILE is recreated by preprocessing the
same command (`-E`), so a header fix still re-runs the failing unit; if even that fails, DEPFILE
names the source only. LOG is the edge's output in build.ninja; OUT is a side effect.
"""
import json
import os
import subprocess
import sys
import time


def main() -> int:
    log, dep, out = sys.argv[1:4]
    if sys.argv[4] != "--":
        raise SystemExit("usage: cc.py LOG DEPFILE OUT -- cmd...")
    cmd = sys.argv[5:]
    t = time.perf_counter()
    p = subprocess.run(cmd, capture_output=True)
    secs = round(time.perf_counter() - t, 3)
    text = (p.stdout + p.stderr).decode("utf-8", errors="replace")
    if p.returncode and dep != "-":
        for f in (out,):
            try:
                os.unlink(f)
            except OSError:
                pass
        pre = []
        skip = False
        for a in cmd:                    # the same command, preprocessing only, output discarded
            if skip:
                skip = False
                pre.append(os.devnull)
                continue
            if a in ("-c", "-fsyntax-only"):
                pre.append("-E")
            elif a == "-o":
                pre.append(a)
                skip = True
            else:
                pre.append(a)
        q = subprocess.run(pre, capture_output=True)
        if q.returncode or not os.path.exists(dep):
            src = cmd[-1]
            with open(dep, "w", encoding="utf-8") as f:
                f.write(f"{out}: {src.replace(' ', chr(92) + ' ')}\n")
    with open(log, "w", encoding="utf-8", newline="\n") as f:
        f.write(json.dumps({"rc": p.returncode, "seconds": secs}) + "\n")
        f.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
