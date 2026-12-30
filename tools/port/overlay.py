"""The port's source tree for a build: game/ + the excluded files from the pin + their patches.

    python -I tools/port/overlay.py [--worker NAME] [--json OUT]       materialize the tree
    python -I tools/port/overlay.py --edit REL [--worker NAME]         an editable copy of an excluded file
    python -I tools/port/overlay.py --make-patch REL [--worker NAME]   that copy -> game/patches/REL.patch
    python -I tools/port/overlay.py --check [--json OUT]               every patch applies, inside guards

The excluded files (config/pins.toml [port] excluded: they hold DOL data) are never in
git. Their port changes live in `game/patches/<rel>.patch` (e.g. `game/patches/src/joybus.cpp.patch`
for `src/joybus.cpp`): one unified diff per file, `a/<rel>` -> `b/<rel>`, applied with `git apply`
onto the pinned blob. Like any change to a decomp file, every hunk must sit inside a TARGET_PC /
AVOID_UB guard (`#if TARGET_PC ... #else <original> #endif`), which `tools/port/vendor.py --check`
verifies on the patched result; `tools/decomp/gate.py --tree game` builds the decomp with the
patches applied, so N1(c) proves they compile out. Patch files are tracked and scanned by
tools/datascan.py like any other file: keep the context small (`--make-patch` writes 2 lines) next
to data tables, so no 256-byte run of a table ends up in the patch.

Materialize: <artifacts>/port/<worker>/src-overlay/{src,include}/ = game/src + game/include + the
excluded files from the pin, patched. Content-keyed: a stamp of (pin, every input file's size and
mtime, every patch's bytes) makes an unchanged tree a no-op; otherwise files are written only when
their bytes differ (so Ninja rebuilds only what changed) and files no longer wanted are removed.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/
sys.path.insert(0, str(Path(__file__).resolve().parent))       # tools/port/
import repo  # noqa: E402
import vendor  # noqa: E402

GAME = repo.ROOT / "game"
PATCHES = GAME / "patches"
VERSION = 1          # bump when what this script writes changes (part of the stamp)
_TARGET = re.compile(r"^(?:\+\+\+|---) (?:[ab]/)?(\S+)", re.M)


class PatchError(Exception):
    pass


def worker_dir(worker: str) -> Path:
    return repo.art("port", worker, "x").parent


def overlay_dir(worker: str) -> Path:
    return worker_dir(worker) / "src-overlay"


def patch_files(game: Path = GAME) -> dict[str, Path]:
    """rel (e.g. src/joybus.cpp) -> its patch file under game/patches/."""
    base = game / "patches"
    if not base.is_dir():
        return {}
    return {p.relative_to(base).as_posix()[:-len(".patch")]: p for p in sorted(base.rglob("*.patch"))}


def patch_targets(text: str) -> set[str]:
    return {m for m in _TARGET.findall(text) if m != "/dev/null"}


def apply_patch(rel: str, original: bytes, patch: Path) -> bytes:
    """original with patch applied by `git apply` in a scratch dir outside any repository."""
    text = patch.read_bytes().decode("utf-8", errors="replace")
    targets = patch_targets(text)
    if targets != {rel}:
        raise PatchError(f"{patch.name}: patches {sorted(targets)}, expected exactly {rel}")
    with tempfile.TemporaryDirectory(prefix="ffcc-patch-") as tmp:
        root = Path(tmp).resolve()
        f = root / rel
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_bytes(original)
        env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(root.parent))
        p = subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--whitespace=nowarn", "-p1",
                            str(patch.resolve())], cwd=root, capture_output=True, text=True, env=env)
        if p.returncode:
            raise PatchError(f"{patch.as_posix()}: git apply failed: {(p.stderr or p.stdout).strip()[:500]}")
        return f.read_bytes()


def pinned_excluded(decomp: Path | None = None, commit: str | None = None) -> dict[str, bytes]:
    """The excluded files' pinned blobs only (cheaper than every file of the pin)."""
    decomp = decomp or vendor.decomp_dir()
    commit = commit or repo.pins()["decomp"]["commit"]
    tree = vendor.pinned_tree(decomp, commit)
    excl = [p for p in vendor.excluded() if p in tree]
    return dict(zip(excl, vendor.read_blobs(decomp, [tree[p] for p in excl])))


def desired(game: Path = GAME, decomp: Path | None = None, commit: str | None = None,
            pin_excluded: dict[str, bytes] | None = None) -> tuple[dict[str, bytes], dict]:
    """The port's src/ + include/: game/'s files, the excluded files from the pin, patched."""
    excl = set(vendor.excluded())
    files = {p: b for p, b in vendor.game_files(game).items() if p not in excl}
    pin = pin_excluded if pin_excluded is not None else pinned_excluded(decomp, commit)
    files.update(pin)
    applied, errors = [], {}
    for rel, patch in patch_files(game).items():
        if rel not in excl:
            errors[rel] = f"{patch.as_posix()}: {rel} is not an excluded file (edit game/{rel} directly)"
            continue
        if rel not in pin:
            errors[rel] = f"{patch.as_posix()}: {rel} is not in the pin"
            continue
        try:
            files[rel] = apply_patch(rel, pin[rel], patch)
            applied.append(rel)
        except PatchError as e:
            errors[rel] = str(e)
    return files, {"from_game": len(files) - len(pin), "from_pin": len(pin), "patched": applied, "patch_errors": errors}


def check(game: Path = GAME) -> dict:
    """vendor.py --check's patch part: each patch applies onto the pin and changes only guarded lines."""
    pin = pinned_excluded()
    excl = set(vendor.excluded())
    out = {"files": [], "applied": [], "failed": {}, "outside_guards": {}}
    for rel, patch in patch_files(game).items():
        out["files"].append(rel)
        if rel not in excl or rel not in pin:
            out["failed"][rel] = f"{rel} is not an excluded file of the pin (only excluded files take patches)"
            continue
        try:
            new = apply_patch(rel, pin[rel], patch)
        except PatchError as e:
            out["failed"][rel] = str(e)
            continue
        out["applied"].append(rel)
        why = vendor.violations(pin[rel], new)
        if why:
            out["outside_guards"][rel] = why
    out["ok"] = not out["failed"] and not out["outside_guards"]
    return out


def stamp_key(game: Path) -> str:
    h = hashlib.sha256()
    h.update(f"v{VERSION}|{repo.pins()['decomp']['commit']}|{sorted(vendor.excluded())}".encode())
    for r in vendor.ROOTS:
        base = game / r
        for p in sorted(base.rglob("*")) if base.is_dir() else ():
            if p.is_file():
                st = p.stat()
                h.update(f"{p.relative_to(game).as_posix()}|{st.st_size}|{st.st_mtime_ns}\n".encode())
    for rel, p in patch_files(game).items():
        h.update(rel.encode() + b"\0" + p.read_bytes() + b"\0")
    return h.hexdigest()


def materialize(dest: Path, game: Path = GAME, force: bool = False, only_excluded: bool = False) -> dict:
    """Write the port's tree into dest (src/, include/); a no-op when the stamp matches."""
    t0 = time.perf_counter()
    stamp = dest / "overlay.json"
    key = stamp_key(game) + ("-excluded" if only_excluded else "")
    if not force and stamp.exists():
        try:
            s = json.loads(stamp.read_text(encoding="utf-8"))
        except json.JSONDecodeError:
            s = {}
        if s.get("key") == key and not s.get("patch_errors"):
            return {**s, "kind": "noop", "seconds": round(time.perf_counter() - t0, 2)}
    files, info = desired(game)
    if only_excluded:              # tools/port/build.py compiles game/ in place: only the excluded files
        excl = set(vendor.excluded())
        files = {p: b for p, b in files.items() if p in excl}
    written = removed = 0
    for r in vendor.ROOTS:
        base = dest / r
        for p in base.rglob("*") if base.is_dir() else ():
            if p.is_file() and p.relative_to(dest).as_posix() not in files:
                p.unlink()
                removed += 1
    for rel, b in files.items():
        p = dest / rel
        try:
            same = p.stat().st_size == len(b) and p.read_bytes() == b
        except OSError:
            same = False
        if not same:
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(b)
            written += 1
    rec = {"ok": not info["patch_errors"], "key": key, "dir": str(dest), "files": len(files), **info,
           "written": written, "removed": removed}
    stamp.parent.mkdir(parents=True, exist_ok=True)
    stamp.write_text(json.dumps(rec, indent=1), encoding="utf-8")
    return {**rec, "kind": "written", "seconds": round(time.perf_counter() - t0, 2)}


# --- authoring a patch ----------------------------------------------------------------------------
def edit_path(worker: str, rel: str) -> Path:
    return worker_dir(worker) / "patch-edit" / rel


def edit(worker: str, rel: str) -> Path:
    """An editable copy of an excluded file: the pin's blob with its current patch applied."""
    if rel not in vendor.excluded():
        raise SystemExit(f"{rel} is not an excluded file: edit game/{rel} directly")
    pin = pinned_excluded()[rel]
    cur = patch_files().get(rel)
    body = apply_patch(rel, pin, cur) if cur else pin
    p = edit_path(worker, rel)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(body)
    return p


def make_patch(worker: str, rel: str, context: int = 2) -> Path | None:
    """game/patches/<rel>.patch from the edited copy (removed when the copy equals the pin)."""
    src = edit_path(worker, rel)
    if not src.exists():
        raise SystemExit(f"no edited copy at {src} (run --edit {rel} first)")
    pin = pinned_excluded()[rel]
    new = src.read_bytes()
    out = PATCHES / (rel + ".patch")
    if new == pin:
        out.unlink(missing_ok=True)
        return None
    with tempfile.TemporaryDirectory(prefix="ffcc-mkpatch-") as tmp:
        root = Path(tmp).resolve()
        for side, b in (("a", pin), ("b", new)):
            f = root / side / rel
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_bytes(b)
        env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(root.parent))
        p = subprocess.run(["git", "-c", "core.autocrlf=false", "diff", "--no-index", "--no-prefix", "--no-color",
                            f"-U{context}", f"a/{rel}", f"b/{rel}"], cwd=root, capture_output=True, env=env)
        if p.returncode not in (0, 1):
            raise SystemExit(f"git diff failed: {p.stderr.decode(errors='replace')}")
        diff = p.stdout
    # drop the index line (blob hashes of a/b are noise) and keep the header git apply needs
    diff = b"".join(ln for ln in diff.splitlines(keepends=True) if not ln.startswith(b"index "))
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(diff)
    if apply_patch(rel, pin, out) != new:
        raise SystemExit(f"{out}: the written patch does not reproduce {src}")
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--worker", default=repo.checkout_worker())
    ap.add_argument("--force", action="store_true", help="ignore the stamp")
    ap.add_argument("--edit", metavar="REL")
    ap.add_argument("--make-patch", metavar="REL")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--json", type=Path)
    a = ap.parse_args(argv)
    if a.edit:
        print(edit(a.worker, a.edit))
        return 0
    if a.make_patch:
        out = make_patch(a.worker, a.make_patch)
        print(out or f"{a.make_patch}: equal to the pin, no patch")
        return 0
    r = check() if a.check else materialize(overlay_dir(a.worker), force=a.force)
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        a.json.write_text(json.dumps(r, indent=1), encoding="utf-8")
    print(json.dumps({k: v for k, v in r.items() if k not in ("patched",)}, indent=1)[:3000])
    return 0 if r.get("ok") else 1


if __name__ == "__main__":
    raise SystemExit(main())
