"""game/ is the pinned FFCC-Decomp's src/ and include/ minus the data-bearing files.

    python -I tools/port/vendor.py --check [--json OUT]   game/ against the pin (the P1 checker)
    python -I tools/port/vendor.py --selftest             the guard analysis on planted cases
    python -I tools/port/vendor.py --update [--force]     re-vendor game/ from the pin

The pin is config/pins.toml [decomp] commit; the excluded files are [port] excluded (they come from
the pinned checkout at build time and are edited only as patches). The pinned tree is read from the
decomp checkout's git objects (`git ls-tree` / `cat-file` at the pinned commit, so the checkout's
working tree and line-ending settings don't matter): <artifacts>/decomp, or $FFCC_DECOMP.
game/ holds the blobs byte for byte (game/.gitattributes: `* -text`, so git never converts them).

--check compares every file under game/src and game/include with the pin:
  equal      byte-identical to the pinned blob;
  changed    differs from the pin, or isn't in it (a new file), or is missing from game/;
  changed_outside_guards   a changed file with any changed, added or removed line outside a
             preprocessor region conditioned on TARGET_PC or AVOID_UB (`#if TARGET_PC ... #else
             <original> #endif`, `#ifdef`, `#if !TARGET_PC`, `#ifndef`, `defined(...)`, nesting
             handled); a new file unless every non-blank line is inside such a region; a pinned
             file missing from game/;
  excluded_present         excluded files tracked or present in game/;
  patches    game/patches/<rel>.patch, the excluded files' port changes (tools/port/overlay.py):
             each must name an excluded file, apply onto its pinned blob with `git apply`, and change
             only guarded lines of the result (the same analysis); a failing patch is listed in
             changed_outside_guards as `patches/<rel>.patch`.
ok = nothing changed outside guards, no excluded file present. The decomp gate on game/
(tools/decomp/gate.py --tree game) proves the guarded changes compile out of the USA build.

--update rewrites game/src and game/include from the pin (keeping nothing). It refuses when game/
has changes against the pin and lists them; --force discards them.
"""
from __future__ import annotations

import argparse
import difflib
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/ (python -I leaves it off sys.path)
import repo  # noqa: E402

GAME = repo.ROOT / "game"
ROOTS = ("src", "include")
GUARD_MACROS = re.compile(rb"\b(?:TARGET_PC|AVOID_UB)\b")
_DIRECTIVE = re.compile(rb"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)$", re.S)
GITATTRIBUTES = b"# the vendored decomp, byte for byte (tools/port/vendor.py): git never converts these\n* -text\n"


def decomp_dir() -> Path:
    return Path(os.environ.get("FFCC_DECOMP") or repo.artifacts() / "decomp")


def excluded() -> list[str]:
    return list(repo.pins().get("port", {}).get("excluded", []))


def _git(cwd: Path, *args: str, input: bytes | None = None) -> bytes:
    return subprocess.run(["git", *args], cwd=cwd, input=input, capture_output=True, check=True).stdout


def pinned_tree(src: Path, commit: str) -> dict[str, str]:
    """path (relative to the decomp root) -> blob sha, for src/ and include/ at the commit."""
    out = {}
    for rec in _git(src, "ls-tree", "-r", "-z", commit, "--", *ROOTS).split(b"\0"):
        if rec:
            meta, path = rec.split(b"\t", 1)
            mode, kind, sha = meta.split()
            if kind == b"blob":
                out[path.decode("utf-8")] = sha.decode()
    return out


def read_blobs(src: Path, shas: list[str]) -> list[bytes]:
    if not shas:
        return []
    import threading
    p = subprocess.Popen(["git", "cat-file", "--batch"], cwd=src, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def feed() -> None:          # a writer thread: git blocks on a full stdout pipe while we'd still be writing
        p.stdin.write(("\n".join(shas) + "\n").encode())
        p.stdin.close()
    threading.Thread(target=feed, daemon=True).start()
    out = []
    for _ in shas:
        header = p.stdout.readline().split()
        if len(header) < 3 or header[1] != b"blob":
            raise SystemExit(f"git cat-file in {src}: {header!r} (is the pinned commit fetched?)")
        out.append(p.stdout.read(int(header[2])))
        p.stdout.read(1)
    p.wait()
    return out


def pinned_files(src: Path | None = None, commit: str | None = None) -> dict[str, bytes]:
    src = src or decomp_dir()
    commit = commit or repo.pins()["decomp"]["commit"]
    tree = pinned_tree(src, commit)
    paths = sorted(tree)
    return dict(zip(paths, read_blobs(src, [tree[p] for p in paths])))


def game_files(game: Path = GAME) -> dict[str, bytes]:
    out = {}
    for r in ROOTS:
        base = game / r
        if base.is_dir():
            for p in base.rglob("*"):
                if p.is_file():
                    out[p.relative_to(game).as_posix()] = p.read_bytes()
    return out


# --- the guard analysis ---------------------------------------------------------------------------
def guard_regions(lines: list[bytes]) -> tuple[list[bool], list[tuple[int, int]]]:
    """Per line: inside a TARGET_PC/AVOID_UB conditional (its directives included); and each guarded
    branch as (first line, last line), 0-based. A branch is guarded when its condition or an earlier
    condition of its #if chain names a guard macro (so `#else` of `#if TARGET_PC` is guarded too);
    a line is guarded when any enclosing branch is."""
    n = len(lines)
    guarded = [False] * n
    spans: list[tuple[int, int]] = []
    # stack of chains: [chain_guarded, branch_guarded, branch_start, opened_at]
    stack: list[list] = []
    i = 0
    while i < n:
        line = lines[i]
        m = _DIRECTIVE.match(line)
        if not m:
            guarded[i] = any(c[1] for c in stack)
            i += 1
            continue
        # a directive may continue over backslash-newlines
        j, text = i, line
        while text.rstrip(b"\r\n").endswith(b"\\") and j + 1 < n:
            j += 1
            text = text.rstrip(b"\r\n")[:-1] + lines[j]
        kind, expr = m.group(1), _DIRECTIVE.match(text).group(2)
        expr = re.sub(rb"//.*|/\*.*?\*/", b"", expr)
        names = bool(GUARD_MACROS.search(expr))
        outer = any(c[1] for c in stack)
        if kind in (b"if", b"ifdef", b"ifndef"):
            stack.append([names, names, i, i])
            mark = outer or names
        elif kind in (b"elif", b"else") and stack:
            c = stack[-1]
            if c[1]:
                spans.append((c[2], i))
            c[0] = c[0] or names
            c[1] = c[0]
            c[2] = i
            mark = outer or c[0]
        elif kind == b"endif" and stack:
            c = stack.pop()
            if c[1]:
                spans.append((c[2], i))
            mark = any(x[1] for x in stack) or c[0]
        else:                                  # unbalanced: treat as plain text
            mark = outer
        for k in range(i, j + 1):
            guarded[k] = mark
        i = j + 1
    return guarded, spans


def violations(pin: bytes | None, game: bytes | None) -> list[str]:
    """Why a game/ file is changed outside the guards ([] when every change is guarded)."""
    if game is None:
        return ["missing from game/ (the whole pinned file removed)"]
    new = game.splitlines(keepends=True)
    guarded, spans = guard_regions(new)
    if pin is None:
        bad = [k + 1 for k, ln in enumerate(new) if ln.strip() and not guarded[k]]
        return [f"new file: line {k} outside TARGET_PC/AVOID_UB" for k in bad[:5]]
    old = pin.splitlines(keepends=True)
    out = []
    sm = difflib.SequenceMatcher(None, old, new, autojunk=False)
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal":
            continue
        if j2 > j1:                              # replaced or inserted lines must all be guarded
            for k in range(j1, j2):
                if not guarded[k]:
                    out.append(f"line {k + 1} changed outside TARGET_PC/AVOID_UB")
                    break
            else:
                # replaced pin lines are gone from the original build unless the replacement sits
                # inside a guarded branch that was already open (`#if TARGET_PC new #endif` in
                # place of the original drops it: keep the original under #else / #ifndef)
                if tag == "replace" and not any(a < j1 and j2 - 1 <= b for a, b in spans):
                    out.append(f"pin lines {i1 + 1}-{i2} replaced by a guard at game line {j1 + 1}: "
                               f"the original is not kept for the decomp build")
        else:                                    # deleted lines: the deletion point must be inside a guarded branch
            if not any(a < j1 <= b for a, b in spans):
                out.append(f"pin lines {i1 + 1}-{i2} removed outside TARGET_PC/AVOID_UB (at game line {j1 + 1})")
        if len(out) >= 5:
            break
    return out


# --- check / update -------------------------------------------------------------------------------
def check(game: Path = GAME) -> dict:
    t0 = time.perf_counter()
    commit = repo.pins()["decomp"]["commit"]
    excl = excluded()
    pin = pinned_files(decomp_dir(), commit)
    have = game_files(game)
    excl_set = set(excl)
    want = {p: b for p, b in pin.items() if p not in excl_set}
    equal, changed, outside, details = 0, [], [], {}
    for p in sorted(set(want) | set(have)):
        if p in excl_set:
            continue
        g, w = have.get(p), want.get(p)
        if g is not None and g == w:
            equal += 1
            continue
        changed.append(p)
        why = violations(w, g)
        if why:
            outside.append(p)
            details[p] = why
    present = [p for p in excl if p in have]
    tracked = _git(repo.ROOT, "ls-files", "-z", "--", "game").split(b"\0")
    present += [p for p in excl if f"game/{p}".encode() in tracked and p not in present]
    # the excluded files' patches (game/patches/<rel>.patch, tools/port/overlay.py): each applies onto
    # the pin's blob and changes only guarded lines; a patch that fails either counts as outside
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import overlay
    patches = overlay.check(game)
    for rel in list(patches["failed"]) + list(patches["outside_guards"]):
        key = f"patches/{rel}.patch"
        outside.append(key)
        details[key] = [patches["failed"][rel]] if rel in patches["failed"] else patches["outside_guards"][rel]
    return {"ok": not outside and not present, "pin": commit, "files": len(have), "equal": equal,
            "changed": changed, "changed_outside_guards": outside, "why": details,
            "patches": patches,
            "excluded": excl, "excluded_present": present, "pinned_files": len(pin),
            "missing": [p for p in want if p not in have],
            "bytes": sum(len(b) for b in have.values()), "seconds": round(time.perf_counter() - t0, 2)}


def update(force: bool, game: Path = GAME) -> int:
    r = check(game) if (game / "src").exists() or (game / "include").exists() else None
    if r and r["changed"] and not force:
        print(f"refusing: game/ has {len(r['changed'])} files changed against the pin (they'd be lost):")
        for p in r["changed"][:20]:
            print("  " + p)
        print("re-run with --force to discard them")
        return 1
    pin = pinned_files()
    excl = set(excluded())
    want = {p: b for p, b in pin.items() if p not in excl}
    have = game_files(game)
    for p in have:
        if p not in want:
            (game / p).unlink()
    wrote = 0
    for p, b in want.items():
        if have.get(p) != b:
            dst = game / p
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(b)
            wrote += 1
    for r_ in ROOTS:                                # drop directories left empty
        for d in sorted((game / r_).rglob("*"), key=lambda x: -len(x.parts)):
            if d.is_dir() and not any(d.iterdir()):
                d.rmdir()
    ga = game / ".gitattributes"
    if not ga.exists() or ga.read_bytes() != GITATTRIBUTES:
        ga.write_bytes(GITATTRIBUTES)
    print(f"game/: {len(want)} files from {repo.pins()['decomp']['commit'][:7]} ({wrote} written, "
          f"{len(excl)} excluded, {sum(len(b) for b in want.values()):,} bytes)")
    return 0


# --- selftest -------------------------------------------------------------------------------------
PIN = b"""#include "a.h"

int f(int x)
{
    int y = x + 1;
    return y * 2;
}

int g(void) { return 3; }
#if FOO
int foo = 1;
#elif TARGET_PC
int foo = 2;
#endif
"""

CASES = [
    # (name, game text (None = removed file), pin present?, expect violation)
    ("unchanged", PIN, True, False),
    ("#if TARGET_PC ... #else original #endif", PIN.replace(b"    int y = x + 1;\n",
     b"#if TARGET_PC\n    int y = x + 2;\n#else\n    int y = x + 1;\n#endif\n"), True, False),
    ("#ifdef AVOID_UB around a new line", PIN.replace(b"    return y * 2;\n",
     b"#ifdef AVOID_UB\n    if (y < 0) y = 0;\n#endif\n    return y * 2;\n"), True, False),
    ("#if !TARGET_PC around the original + #else", PIN.replace(b"int g(void) { return 3; }\n",
     b"#if !TARGET_PC\nint g(void) { return 3; }\n#else\nint g(void) { return 4; }\n#endif\n"), True, False),
    ("#ifndef TARGET_PC around the original", PIN.replace(b"int g(void) { return 3; }\n",
     b"#ifndef TARGET_PC\nint g(void) { return 3; }\n#endif\n"), True, False),
    ("defined(TARGET_PC) && nested #if inside the guard", PIN.replace(b"    return y * 2;\n",
     b"#if defined(TARGET_PC) && !defined(_WIN32)\n#if BAR\n    y++;\n#endif\n#endif\n    return y * 2;\n"),
     True, False),
    ("a change in the existing #elif TARGET_PC branch", PIN.replace(b"int foo = 2;", b"int foo = 22;"), True, False),
    ("a line removed inside #if TARGET_PC", PIN.replace(b"#elif TARGET_PC\nint foo = 2;\n", b"#elif TARGET_PC\n"),
     True, False),
    ("an unguarded one-line change", PIN.replace(b"x + 1", b"x + 2"), True, True),
    ("the original replaced by #if TARGET_PC new #endif (original dropped)", PIN.replace(
     b"    int y = x + 1;\n", b"#if TARGET_PC\n    int y = x + 2;\n#endif\n"), True, True),
    ("a removed line", PIN.replace(b"    int y = x + 1;\n", b""), True, True),
    ("an unguarded added line", PIN.replace(b"int g(void)", b"int h;\nint g(void)"), True, True),
    ("a change in the #if FOO branch of an #elif TARGET_PC chain", PIN.replace(b"int foo = 1;", b"int foo = 9;"),
     True, True),
    ("an added line inside an unrelated #if BAR", PIN.replace(b"int g(void)", b"#if BAR\nint h;\n#endif\nint g(void)"),
     True, True),
    ("CRLF line endings (bytes differ)", PIN.replace(b"\n", b"\r\n"), True, True),
    ("a new file", b"int port_only;\n", False, True),
    ("a new file wholly inside #ifdef TARGET_PC", b"#ifdef TARGET_PC\nint port_only;\n#endif\n", False, False),
    ("a pinned file removed from game/", None, True, True),
]


def selftest() -> list[str]:
    bad = []
    for name, text, has_pin, expect in CASES:
        got = violations(PIN if has_pin else None, text)
        if bool(got) != expect:
            bad.append(f"{name}: expected {'a violation' if expect else 'none'}, got {got}")
    return bad


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--check", action="store_true")
    g.add_argument("--selftest", action="store_true")
    g.add_argument("--update", action="store_true")
    ap.add_argument("--force", action="store_true", help="--update: discard changes against the pin")
    ap.add_argument("--game", type=Path, default=GAME, help="the tree to check (default game/)")
    ap.add_argument("--json", type=Path, help="write the result here")
    a = ap.parse_args(argv)
    if a.update:
        return update(a.force, a.game)
    if a.selftest:
        bad = selftest()
        r = {"ok": not bad, "cases": len(CASES), "failures": bad}
        print(f"{'OK' if not bad else 'FAIL'}: {len(CASES) - len(bad)}/{len(CASES)} planted cases")
        for b in bad:
            print("  " + b)
    else:
        bad = selftest()
        r = check(a.game)
        r["selftest"] = {"cases": len(CASES), "failures": bad}
        if bad:
            r["ok"] = False
        print(f"{'OK' if r['ok'] else 'FAIL'}: game/ {r['files']} files ({r['bytes']:,} bytes) vs pin "
              f"{r['pin'][:7]} ({r['pinned_files']} files, {len(r['excluded'])} excluded): {r['equal']} equal, "
              f"{len(r['changed'])} changed, {len(r['changed_outside_guards'])} outside guards, "
              f"{len(r['excluded_present'])} excluded present; selftest {len(CASES) - len(bad)}/{len(CASES)}; "
              f"{r['seconds']} s")
        for p in r["changed_outside_guards"][:20]:
            print(f"  {p}: {'; '.join(r['why'].get(p, []))}")
        for p in r["excluded_present"]:
            print(f"  {p}: excluded (data-bearing) but present in game/")
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        a.json.write_text(json.dumps(r, indent=1), encoding="utf-8")
    return 0 if r["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
