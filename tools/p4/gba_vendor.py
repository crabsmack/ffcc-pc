"""game/gba/ is the pinned FFCC-Decomp's gba/src, gba/include and gba/lib
minus the data-bearing files of config/pins.toml [gba_port] excluded.

    uv run python -I tools/p4/gba_vendor.py --check [--json OUT]   game/gba/ against the pin
    uv run python -I tools/p4/gba_vendor.py --update [--force]     re-vendor game/gba/ from the pin
    uv run python -I tools/p4/gba_vendor.py --make-patch REL --from FILE   FILE -> game/gba/patches/REL.patch

The same rules as game/ (tools/port/vendor.py, whose guard analysis this reuses): every file byte
for byte as the pin's blob (read from the decomp checkout's git objects at the [decomp] commit), or
changed only inside TARGET_PC / AVOID_UB conditionals with the original kept for the decomp's own
build; a new file only wholly inside such a conditional, or a port-only file named in [gba_port]
port_files (compiled only by the port's GBA build, never by the decomp's: tools/p4/gba_build.py).
The excluded files come from the pinned checkout at build time. The decomp's own GBA build of the
tree with the guards compiled out is `tools/p4/gba_toolchain.py check --tree game/gba` (A2(a)).

The excluded files' port changes live in `game/gba/patches/<rel>.patch` (e.g.
`game/gba/patches/src/cli/main/link.c.patch`), as game/patches/ does for the GameCube side
(tools/port/overlay.py): one unified diff per file, LF, `a/<rel>` -> `b/<rel>` against the pin's blob,
applied with `git apply`; every hunk inside a TARGET_PC / AVOID_UB guard (--check runs the same
guard analysis on the patched result). `excluded_files()` gives the excluded files as the builds
see them (the pin's blob, patched): tools/p4/gba_build.py stages them for the port, gba_toolchain.py
`check --tree` writes them into its clone (so the decomp's own build proves the patches compile out).
Keep a patch's context small (--make-patch writes 2 lines): patches are tracked and datascan'd.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "port"))
import repo  # noqa: E402
import vendor  # noqa: E402  (tools/port/vendor.py)
import overlay  # noqa: E402  (tools/port/overlay.py: apply_patch, the GameCube side's patches)

GBA = repo.ROOT / "game" / "gba"
ROOTS = ("gba/src", "gba/include", "gba/lib")


def patch_files(root: Path = GBA) -> dict[str, Path]:
    """rel (e.g. src/cli/main/link.c) -> its patch under game/gba/patches/."""
    base = root / "patches"
    if not base.is_dir():
        return {}
    return {p.relative_to(base).as_posix()[:-len(".patch")]: p for p in sorted(base.rglob("*.patch"))}


def excluded_files(root: Path = GBA, pin: dict[str, bytes] | None = None) -> tuple[dict[str, bytes], dict]:
    """The excluded files as the builds compile them: the pin's blob with its patch applied, if any.
    Returns (rel -> bytes, {"patched": [...], "errors": {rel: why}})."""
    pin = pin if pin is not None else pinned_files()
    excl = excluded()
    out = {p: pin[p] for p in excl if p in pin}
    info: dict = {"patched": [], "errors": {}}
    for rel, patch in patch_files(root).items():
        if rel not in excl or rel not in pin:
            info["errors"][rel] = f"{patch.as_posix()}: {rel} is not an excluded file of the pin (edit game/gba/{rel} directly)"
            continue
        try:
            out[rel] = overlay.apply_patch(rel, pin[rel], patch)
            info["patched"].append(rel)
        except overlay.PatchError as e:
            info["errors"][rel] = str(e)
    return out, info


def check_patches(root: Path = GBA, pin: dict[str, bytes] | None = None) -> dict:
    """Each patch applies onto the pin's blob of an excluded file and changes only guarded lines."""
    pin = pin if pin is not None else pinned_files()
    files, info = excluded_files(root, pin)
    outside = {}
    for rel in info["patched"]:
        why = vendor.violations(pin[rel], files[rel])
        if why:
            outside[rel] = why
    return {"ok": not info["errors"] and not outside, "files": sorted(patch_files(root)), "applied": info["patched"],
            "failed": info["errors"], "outside_guards": outside}


def make_patch(rel: str, edited: Path, context: int = 2) -> Path | None:
    """game/gba/patches/<rel>.patch from an edited copy of an excluded file (removed when equal to the pin)."""
    import os
    import tempfile
    if rel not in excluded():
        raise SystemExit(f"{rel} is not an excluded file: edit game/gba/{rel} directly")
    pin = pinned_files()[rel]
    new = edited.read_bytes().replace(b"\r\n", b"\n")
    out = GBA / "patches" / (rel + ".patch")
    if new == pin:
        out.unlink(missing_ok=True)
        return None
    with tempfile.TemporaryDirectory(prefix="ffcc-gbapatch-") as tmp:
        base = Path(tmp).resolve()
        for side, b in (("a", pin), ("b", new)):
            f = base / side / rel
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_bytes(b)
        env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(base.parent))
        p = subprocess.run(["git", "-c", "core.autocrlf=false", "diff", "--no-index", "--no-prefix", "--no-color",
                            f"-U{context}", f"a/{rel}", f"b/{rel}"], cwd=base, capture_output=True, env=env)
        if p.returncode not in (0, 1):
            raise SystemExit(f"git diff failed: {p.stderr.decode(errors='replace')}")
    diff = b"".join(ln for ln in p.stdout.splitlines(keepends=True) if not ln.startswith(b"index "))
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(diff)
    if overlay.apply_patch(rel, pin, out) != new:
        raise SystemExit(f"{out}: the written patch does not reproduce {edited}")
    return out


def cfg() -> dict:
    return repo.pins().get("gba_port", {})


def excluded() -> list[str]:
    return list(cfg().get("excluded", []))


def port_files() -> list[str]:
    return list(cfg().get("port_files", []))


def pinned_files() -> dict[str, bytes]:
    """path relative to gba/ -> pinned blob, for gba/src, gba/include and gba/lib."""
    src = vendor.decomp_dir()
    commit = repo.pins()["decomp"]["commit"]
    out = {}
    for rec in vendor._git(src, "ls-tree", "-r", "-z", commit, "--", *ROOTS).split(b"\0"):
        if rec:
            meta, path = rec.split(b"\t", 1)
            _mode, kind, sha = meta.split()
            if kind == b"blob":
                out[path.decode("utf-8")] = sha.decode()
    paths = sorted(out)
    blobs = vendor.read_blobs(src, [out[p] for p in paths])
    return {p.removeprefix("gba/"): b for p, b in zip(paths, blobs)}


def tree_files(root: Path = GBA) -> dict[str, bytes]:
    out = {}
    for r in ("src", "include", "lib"):
        base = root / r
        if base.is_dir():
            for p in base.rglob("*"):
                if p.is_file():
                    out[p.relative_to(root).as_posix()] = p.read_bytes()
    return out


def check(root: Path = GBA) -> dict:
    t0 = time.perf_counter()
    excl = set(excluded())
    ports = set(port_files())
    pin = pinned_files()
    have = tree_files(root)
    want = {p: b for p, b in pin.items() if p not in excl}
    equal, changed, outside, why = 0, [], [], {}
    for p in sorted(set(want) | set(have)):
        if p in excl:
            continue
        g, w = have.get(p), want.get(p)
        if g is not None and g == w:
            equal += 1
            continue
        changed.append(p)
        if w is None and p in ports:
            continue                       # a port-only file: never built by the decomp
        v = vendor.violations(w, g)
        if v:
            outside.append(p)
            why[p] = v
    present = sorted(p for p in excl if p in have)
    tracked = vendor._git(repo.ROOT, "ls-files", "-z", "--", "game/gba").split(b"\0")
    present += [p for p in sorted(excl) if f"game/gba/{p}".encode() in tracked and p not in present]
    # the excluded files' patches (game/gba/patches/): each applies onto the pin's blob and changes
    # only guarded lines; a failing one counts as outside the guards
    patches = check_patches(root, pin)
    for rel in list(patches["failed"]) + list(patches["outside_guards"]):
        key = f"patches/{rel}.patch"
        outside.append(key)
        why[key] = [patches["failed"][rel]] if rel in patches["failed"] else patches["outside_guards"][rel]
    return {"ok": not outside and not present, "pin": repo.pins()["decomp"]["commit"], "files": len(have),
            "patches": patches,
            "equal": equal, "changed": changed, "port_files": sorted(ports & set(have)),
            "changed_outside_guards": outside, "why": why, "excluded": sorted(excl),
            "excluded_present": present, "pinned_files": len(pin),
            "missing": [p for p in want if p not in have], "seconds": round(time.perf_counter() - t0, 2)}


def update(force: bool, root: Path = GBA) -> int:
    # without --force: files missing from the tree are added and newly excluded ones removed, the
    # tree's edits kept; --force rewrites every file from the pin (the edits are lost)
    pin = pinned_files()
    excl = set(excluded())
    want = {p: b for p, b in pin.items() if p not in excl}
    have = tree_files(root)
    for p in have:
        if p not in want and p not in port_files():
            (root / p).unlink()
    wrote = 0
    for p, b in want.items():
        if have.get(p) != b and (p not in have or force):
            dst = root / p
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(b)
            wrote += 1
    print(f"game/gba/: {len(want)} files from {repo.pins()['decomp']['commit'][:7]} ({wrote} written, "
          f"{len(excl)} excluded, {sum(len(b) for b in want.values()):,} bytes)")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--check", action="store_true")
    g.add_argument("--update", action="store_true")
    g.add_argument("--make-patch", metavar="REL", help="an excluded file's edited copy (--from) -> game/gba/patches/REL.patch")
    ap.add_argument("--from", dest="src", type=Path, help="--make-patch: the edited copy")
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--json", type=Path)
    a = ap.parse_args(argv)
    if a.update:
        return update(a.force)
    if a.make_patch:
        if not a.src:
            ap.error("--make-patch needs --from FILE")
        out = make_patch(a.make_patch, a.src)
        print(out or f"{a.make_patch}: equal to the pin, no patch")
        return 0
    r = check()
    print(f"{'OK' if r['ok'] else 'FAIL'}: game/gba/ {r['files']} files vs pin {r['pin'][:7]} "
          f"({r['pinned_files']} files, {len(r['excluded'])} excluded, {len(r['patches']['applied'])} patched): "
          f"{r['equal']} equal, {len(r['changed'])} changed ({len(r['port_files'])} port-only), "
          f"{len(r['changed_outside_guards'])} outside guards, {len(r['excluded_present'])} excluded present; "
          f"{r['seconds']} s")
    for p in r["changed_outside_guards"][:20]:
        print(f"  {p}: {'; '.join(r['why'].get(p, []))}")
    for p in r["excluded_present"]:
        print(f"  {p}: excluded (data-bearing) but present")
    if a.json:
        a.json.write_text(json.dumps(r, indent=1), encoding="utf-8")
    return 0 if r["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
