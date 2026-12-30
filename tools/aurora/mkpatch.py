"""Write an Aurora patch file (tools/aurora/patches/NNNN-name.patch) from two copies of the files.

    python -I tools/aurora/mkpatch.py OUT HEADER.txt --orig DIR --new DIR REL [REL ...]

How the existing patches were made: copy the files to change from a pristine tree (a build key's
`tree/` holds the pin *with* the earlier patches applied, which is the base a new patch must apply
to) into ORIG and NEW scratch dirs, edit NEW, then run this. Line endings are normalized to LF (the
tree is exported with `git archive`, LF). HEADER.txt is the patch's comment (why);
`git apply` ignores text before the first `diff --git`. A file missing from ORIG is a new file.
tools/aurora/build.py applies patches in name order and fails if one does not apply.
"""
import argparse
import difflib
import sys
from pathlib import Path


def lines(p: Path) -> list[str]:
    if not p.exists():
        return []
    return p.read_bytes().decode("utf-8").replace("\r\n", "\n").splitlines(keepends=True)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("out", type=Path)
    ap.add_argument("header", type=Path)
    ap.add_argument("--orig", type=Path, required=True)
    ap.add_argument("--new", type=Path, required=True)
    ap.add_argument("rel", nargs="+")
    a = ap.parse_args()
    parts = [a.header.read_text(encoding="utf-8").replace("\r\n", "\n").rstrip("\n") + "\n\n"]
    for rel in a.rel:
        old, new = lines(a.orig / rel), lines(a.new / rel)
        parts.append(f"diff --git a/{rel} b/{rel}\n")
        if not old:
            parts.append("new file mode 100644\n")
        d = list(difflib.unified_diff(old, new, "/dev/null" if not old else f"a/{rel}", f"b/{rel}", n=3))
        if not d:
            sys.exit(f"{rel}: no change")
        for ln in d:
            parts.append(ln if ln.endswith("\n") else ln + "\n\\ No newline at end of file\n")
    a.out.write_bytes("".join(parts).encode("utf-8"))
    print(f"wrote {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
