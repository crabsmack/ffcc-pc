"""The decomp gate: FFCC-Decomp at the pinned commit rebuilds the USA retail images byte for byte.

    uv run python -I tools/decomp/gate.py [--clean] [--planted] [--json OUT]

Pin, inputs and outputs: config/pins.toml [decomp]. The checkout lives in <artifacts>/decomp (one
per machine, shared by worktrees), or $FFCC_DECOMP for a per-worker one (S8: build.ninja and
objdiff.json are per checkout). What it does, in order:

1. fetch: clones the pinned repo there if absent (`--filter=blob:none`), and moves a clean
   checkout to the pinned commit; a checkout with local edits at another commit is refused;
2. inputs: the three orig/GCCE01 files, extracted from the verified disc (tools/disccheck.py)
   when missing or wrong, then SHA-1 checked;
3. build: `configure.py --version GCCE01` + `ninja all_source progress build/GCCE01/report.json`
   (the CI command) with this venv's python and ninja; `--clean` deletes build/GCCE01 first (tools
   and patched compilers stay cached under build/);
4. check: hashes the three outputs itself against the retail inputs (ninja reprints its CHECK lines
   only for checks that reran, so log grepping falsely fails incremental runs);
5. `--planted`: the negative control: plants the pinned one-constant edit, rebuilds, requires the
   gate to FAIL, reverts with `git checkout`, rebuilds, requires PASS.

Exit 0 only when every step passes. One build at a time per checkout (an OS file lock).
Measured (kickoff, the design notes): clean 13-14 s, no-op 2 s, planted edit caught.

    uv run python -I tools/decomp/gate.py --tree game [--worker NAME] [--clean] [--planted] [--json OUT]

`--tree`: the same build and byte checks on the port's source, with port code compiled
out (TARGET_PC undefined). A per-worker local clone of the checkout above at the pin
(<artifacts>/decomp-tree/NAME, or $FFCC_DECOMP_TREE; objects and the downloaded compilers
hardlinked, so it costs about the build outputs) gets src/ and include/ = TREE's files plus the
config/pins.toml [port] excluded files from the pin with their patches applied (TREE/patches/
<rel>.patch, tools/port/overlay.py; a patch that fails to apply fails the step), every other file
removed; files are written
only when their bytes differ, so reruns are incremental. `--planted` plants the same edit in the
overlaid file and restores TREE's version.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/ (python -I leaves it off sys.path)
import repo  # noqa: E402

BIN = Path(sys.executable).parent


def sha1(path: Path) -> str | None:
    if not path.is_file():
        return None
    h = hashlib.sha1()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def decomp_dir() -> Path:
    return Path(os.environ.get("FFCC_DECOMP") or repo.artifacts() / "decomp")


class Gate:
    def __init__(self, log_path: Path):
        self.pin = repo.pins()["decomp"]
        self.dir = decomp_dir()
        self.log_path = log_path
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text("", encoding="utf-8")
        self.result: dict = {"dir": str(self.dir), "pin": self.pin["commit"], "steps": {}}

    def say(self, msg: str) -> None:
        print(msg, flush=True)
        with open(self.log_path, "a", encoding="utf-8") as f:
            f.write(msg + "\n")

    def run(self, cmd: list[str], cwd: Path | None = None) -> tuple[int, float]:
        env = dict(os.environ, PATH=str(BIN) + os.pathsep + os.environ.get("PATH", ""))
        t = time.perf_counter()
        with open(self.log_path, "a", encoding="utf-8") as f:
            f.write(f"$ {' '.join(cmd)}\n")
            f.flush()
            rc = subprocess.call(cmd, cwd=cwd or self.dir, env=env, stdout=f, stderr=subprocess.STDOUT)
        return rc, time.perf_counter() - t

    def git(self, *args: str) -> str:
        return subprocess.run(["git", *args], cwd=self.dir, capture_output=True, text=True,
                              check=True).stdout.strip()

    def fail(self, step: str, why: str) -> int:
        self.result["ok"] = False
        self.result["failed"] = step
        self.result["why"] = why
        self.say(f"FAIL {step}: {why}")
        return 1

    # --- 1. fetch -------------------------------------------------------------------------------
    def fetch(self) -> str | None:
        t = time.perf_counter()
        # fresh: never cloned, or cloned but never checked out (an interrupted first fetch: empty index)
        fresh = not (self.dir / ".git").exists() or not self.git("ls-files")
        if not (self.dir / ".git").exists():
            self.dir.parent.mkdir(parents=True, exist_ok=True)
            self.say(f"fetch: cloning {self.pin['repo']} into {self.dir}")
            rc, _ = self.run(["git", "clone", "--filter=blob:none", "--no-checkout", self.pin["repo"],
                              str(self.dir)], cwd=self.dir.parent)
            if rc:
                return f"git clone {self.pin['repo']} failed (rc {rc}; network?), see {self.log_path}"
        head = self.git("rev-parse", "HEAD")
        if fresh or head != self.pin["commit"]:   # a fresh clone has no files yet, even with its HEAD at the pin
            if not fresh and self.git("status", "--porcelain", "--untracked-files=no"):
                return f"{self.dir} has local edits at {head[:7]}, not the pin {self.pin['commit'][:7]}: refusing to move it"
            try:
                self.git("cat-file", "-e", self.pin["commit"] + "^{commit}")
            except subprocess.CalledProcessError:
                rc, _ = self.run(["git", "fetch", "origin", self.pin["commit"]])
                if rc:
                    return f"git fetch of {self.pin['commit']} failed (rc {rc})"
            rc, _ = self.run(["git", "checkout", "--detach", "--force", self.pin["commit"]])
            if rc:
                return f"git checkout {self.pin['commit']} failed (rc {rc})"
        if self.git("rev-parse", "HEAD") != self.pin["commit"]:
            return "HEAD is not the pin after checkout"
        dirty = self.git("status", "--porcelain", "--untracked-files=no")
        if dirty:
            return f"the pinned checkout has local edits (never edit the decomp in place): {dirty.splitlines()[:3]}"
        self.result["steps"]["fetch"] = round(time.perf_counter() - t, 2)
        return None

    # --- 2. inputs ------------------------------------------------------------------------------
    def inputs(self) -> str | None:
        t = time.perf_counter()
        want = self.pin["inputs"]
        missing = [rel for rel, v in want.items() if sha1(self.dir / rel) != v["sha1"]]
        if missing:
            import disc            # needs the verified disc: tools/disccheck.py refuses any other
            import disccheck
            self.say(f"inputs: extracting {', '.join(missing)} from the disc")
            d = disc.Disc(disccheck.require())
            fst = {p: (o, s) for p, o, s in d.files()}
            for rel in missing:
                out = self.dir / rel
                out.parent.mkdir(parents=True, exist_ok=True)
                src = want[rel]["disc"]
                if src == "sys/main.dol":
                    out.write_bytes(disc.dol_bytes(d))
                elif src in fst:
                    out.write_bytes(d.rd(*fst[src]))
                else:
                    return f"{src} is not on the disc"
        bad = [rel for rel, v in want.items() if sha1(self.dir / rel) != v["sha1"]]
        if bad:
            return f"inputs with the wrong SHA-1 after extraction: {bad}"
        self.result["steps"]["inputs"] = round(time.perf_counter() - t, 2)
        return None

    # --- 3 + 4. build and check -----------------------------------------------------------------
    jobs: int | None = None

    def build(self, label: str) -> tuple[bool, dict]:
        import presence   # a compile waits while a timing run on this machine asks for quiet
        presence.compile_turn(f"decomp/gate.py {label}", self.say)
        before = self.log_path.stat().st_size
        rc1, t1 = self.run([sys.executable, "configure.py", "--version", self.pin["version"]])
        ninja = shutil.which("ninja", path=str(BIN)) or shutil.which("ninja") or "ninja"
        if not rc1 and not (self.dir / "build" / "compilers").is_dir():
            # first build of a checkout: the compilers and tools download (network, once; cached
            # under build/), then configure again so build.ninja sees them
            self.say("build: first build here, downloading the decomp's tools and compilers")
            rc0, t0 = self.run([ninja, "tools"])
            rc1, t1b = self.run([sys.executable, "configure.py", "--version", self.pin["version"]])
            self.result["steps"]["tools_download"] = round(t0 + t1b, 2)
            rc1 = rc1 or rc0
        rc2, t2 = self.run([ninja, *([f"-j{self.jobs}"] if self.jobs else []), "all_source", "progress",
                            f"build/{self.pin['version']}/report.json"])
        with open(self.log_path, encoding="utf-8", errors="replace") as f:
            f.seek(before)
            steps = sum(1 for line in f if line.startswith("["))
        wrong = [out for out, src in self.pin["outputs"].items()
                 if sha1(self.dir / out) != self.pin["inputs"][src]["sha1"]]
        ok = not (rc1 or rc2 or wrong)
        r = {"ok": ok, "configure_s": round(t1, 2), "ninja_s": round(t2, 2), "seconds": round(t1 + t2, 2),
             "steps": steps, "rc": [rc1, rc2], "wrong_outputs": wrong}
        self.say(f"{label}: {'PASS' if ok else 'FAIL'} configure {t1:.1f} s, ninja {t2:.1f} s "
                 f"({steps} steps, rc {rc1}/{rc2}){'; not byte-identical: ' + ', '.join(wrong) if wrong else ''}")
        if rc1 or rc2:
            # the failure's own lines in this tool's output, which a flaky step's evidence keeps: the build log is
            # one file per worker, and the green rerun overwrote the only record of the 2026-12-14 flake
            with open(self.log_path, encoding="utf-8", errors="replace") as f:
                f.seek(before)
                tail = f.read().splitlines()
            errs = [ln for ln in tail if any(k in ln for k in ("FAILED", "error", "Error", "undefined"))]
            for ln in (errs[:20] + ["--- the log's last lines:"] + tail[-15:]):
                self.say(f"  {ln[:300]}")
        return ok, r

    # --- 5. planted edit ------------------------------------------------------------------------
    def restore(self, rel: str) -> None:
        subprocess.run(["git", "checkout", "--", rel], cwd=self.dir, check=True)

    def planted(self) -> str | None:
        pe = self.pin["planted_edit"]
        path = self.dir / pe["file"]
        text = path.read_bytes()
        if text.count(pe["old"].encode()) != 1:
            return f"planted edit: {pe['old']!r} is not unique in {pe['file']} at the pin"
        try:
            path.write_bytes(text.replace(pe["old"].encode(), pe["new"].encode()))
            caught, r = self.build("planted edit")
            self.result["planted"] = r
        finally:
            self.restore(pe["file"])
        if caught:
            return f"the planted edit in {pe['file']} still built byte-identical: the gate proves nothing"
        ok, r = self.build("reverted")
        self.result["reverted"] = r
        if not ok:
            return "the build failed again after reverting the planted edit"
        return None

    def prepare(self):
        return (("fetch", self.fetch), ("inputs", self.inputs))

    def main(self, clean: bool, planted: bool) -> int:
        self.say(f"decomp gate: {self.pin['repo']} @ {self.pin['commit'][:7]} ({self.pin['version']}) in {self.dir}")
        for step, fn in self.prepare():
            why = fn()
            if why:
                return self.fail(step, why)
        if clean:
            shutil.rmtree(self.dir / "build" / self.pin["version"], ignore_errors=True)
        ok, r = self.build("clean build" if clean else "build")
        self.result["build"] = r
        self.result["clean"] = clean
        if not ok:
            return self.fail("build", f"see {self.log_path}" if not r["wrong_outputs"] else
                             f"not byte-identical: {', '.join(r['wrong_outputs'])}")
        if planted:
            why = self.planted()
            if why:
                return self.fail("planted", why)
        self.result["ok"] = True
        self.say("PASS main.dol + ffcc_cli.bin + mgr00.bin byte-identical"
                 + ("; the planted edit failed the gate and its revert passed" if planted else ""))
        return 0


def tree_dir(worker: str) -> Path:
    return Path(os.environ.get("FFCC_DECOMP_TREE") or repo.artifacts() / "decomp-tree" / worker)


class TreeGate(Gate):
    """The gate on a source tree: the pinned decomp in a per-worker clone, its src/ and
    include/ replaced by TREE (game/) plus the excluded files from the pin, built and checked the
    same way. Files are written only when their bytes differ, so a rerun is incremental."""

    def __init__(self, log_path: Path, tree: Path, worker: str):
        super().__init__(log_path)
        self.source = self.dir
        self.tree = tree
        self.dir = tree_dir(worker)
        self.result.update(dir=str(self.dir), source=str(self.source), tree=str(tree), worker=worker)
        self.desired: dict[str, bytes] = {}

    def prepare(self):
        return (("fetch", self.fetch_source), ("clone", self.clone), ("inputs", self.inputs),
                ("overlay", self.overlay))

    def fetch_source(self) -> str | None:
        """The shared checkout at the pin (moved there under its lock only when it isn't)."""
        work, self.dir = self.dir, self.source
        try:
            if (self.source / ".git").exists() and self.git("rev-parse", "HEAD") == self.pin["commit"]:
                return None
            with Lock(self.source.parent / (self.source.name + ".lock")):
                return self.fetch()
        finally:
            self.dir = work

    def clone(self) -> str | None:   # cachelock: main() holds this tree's Lock (<tree>.lock) around the gate
        t = time.perf_counter()
        if (self.dir / ".git").exists() and not repo.clone_complete_at(self.dir, self.pin["commit"]):
            # a clone from before a pin bump: the new blobs are only in the shared checkout (repo.py)
            self.say(f"clone: {self.dir} lacks blobs of {self.pin['commit'][:7]}: cloned again")
            repo.rmtree_force(self.dir)
        if not (self.dir / ".git").exists():
            self.dir.parent.mkdir(parents=True, exist_ok=True)
            self.say(f"clone: {self.source} -> {self.dir} (local, hardlinked objects)")
            rc, _ = self.run(["git", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "clone", "--no-checkout", "--local",
                              str(self.source), str(self.dir)], cwd=self.dir.parent)
            if rc:
                return f"git clone of {self.source} failed (rc {rc}), see {self.log_path}"
            self.git("config", "core.autocrlf", "false")     # the checkout = the blobs = game/'s bytes
            self.git("config", "core.eol", "lf")             # (text=auto would otherwise check out CRLF)
        if self.git("rev-parse", "HEAD") != self.pin["commit"] or not self.git("ls-files", "configure.py"):
            rc, _ = self.run(["git", "checkout", "--detach", "--force", self.pin["commit"]])
            if rc:
                return f"git checkout {self.pin['commit']} in {self.dir} failed (rc {rc})"
        # the downloaded compilers and tools: hardlinked from the shared checkout (no copy, no network)
        for sub in ("compilers", "tools", "binutils"):
            src, dst = self.source / "build" / sub, self.dir / "build" / sub
            if src.is_dir() and not dst.exists():
                def link(a, b):
                    try:
                        os.link(a, b)
                    except OSError:
                        shutil.copy2(a, b)
                shutil.copytree(src, dst, copy_function=link)
        for rel, v in self.pin["inputs"].items():            # verified inputs: copied, re-hashed in inputs()
            src, dst = self.source / rel, self.dir / rel
            if sha1(dst) != v["sha1"] and sha1(src) == v["sha1"]:
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
        self.result["steps"]["clone"] = round(time.perf_counter() - t, 2)
        return None

    def overlay(self) -> str | None:
        sys.path.insert(0, str(repo.ROOT / "tools" / "port"))
        import overlay
        import vendor
        t = time.perf_counter()
        if not self.tree.is_dir():
            return f"{self.tree} is not a directory"
        pin = vendor.pinned_files(self.dir, self.pin["commit"])
        excl = set(vendor.excluded())
        game = vendor.game_files(self.tree)
        # game/'s files + the excluded files from the pin, each with its game/patches/<rel>.patch
        self.desired, info = overlay.desired(self.tree, pin_excluded={p: pin[p] for p in excl if p in pin})
        if info["patch_errors"]:
            return f"patches: {'; '.join(info['patch_errors'].values())[:800]}"
        self.result["patched"] = info["patched"]
        written = removed = 0
        for r in vendor.ROOTS:
            for p in (self.dir / r).rglob("*"):
                rel = p.relative_to(self.dir).as_posix()
                if p.is_file() and rel not in self.desired:
                    p.unlink()
                    removed += 1
        for rel, b in self.desired.items():
            p = self.dir / rel
            if not p.is_file() or p.read_bytes() != b:
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(b)
                written += 1
        differs = sorted(p for p, b in game.items() if p not in excl and pin.get(p) != b)
        self.result["overlay"] = {"files": len(game), "excluded_from_pin": len(excl & set(pin)),
                                  "differs_from_pin": len(differs), "differs": differs[:50],
                                  "removed": removed, "written": written,
                                  "seconds": round(time.perf_counter() - t, 2)}
        self.say(f"overlay: {len(game)} files from {self.tree} ({len(differs)} differ from the pin), "
                 f"{len(excl & set(pin))} excluded from the pin; {written} written, {removed} removed")
        return None

    def restore(self, rel: str) -> None:
        (self.dir / rel).write_bytes(self.desired[rel])


class Lock:
    """An OS lock on <dir>.lock, released when the process dies (no stale locks)."""
    def __init__(self, path: Path):
        path.parent.mkdir(parents=True, exist_ok=True)
        self.f = open(path, "a+")

    def __enter__(self):
        if os.name == "nt":
            import msvcrt
            self.f.seek(0)
            try:
                msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
            except OSError:
                sys.exit(f"another decomp gate is building in {self.f.name[:-5]}; wait for it")
        else:
            import fcntl
            try:
                fcntl.flock(self.f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError:
                sys.exit(f"another decomp gate is building in {self.f.name[:-5]}; wait for it")
        return self

    def __exit__(self, *exc):
        self.f.close()


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--clean", action="store_true", help="delete build/GCCE01 first")
    ap.add_argument("--planted", action="store_true", help="run the planted-edit negative control too")
    ap.add_argument("--json", type=Path, help="write the result here")
    ap.add_argument("--tree", type=Path, help="build with this tree's src/ + include/ (game/) over the pin's")
    ap.add_argument("--worker", default="default",
                    help="--tree: the per-worker clone <artifacts>/decomp-tree/NAME ($FFCC_DECOMP_TREE wins)")
    ap.add_argument("--jobs", type=int, help="ninja -j (default: ninja's own)")
    a = ap.parse_args(argv)
    if a.tree:
        d = tree_dir(a.worker)
        with Lock(d.parent / (d.name + ".lock")):
            g = TreeGate(repo.art("logs", f"decomp-gate-tree-{a.worker}.log"), a.tree.resolve(), a.worker)
            g.jobs = a.jobs
            rc = g.main(a.clean, a.planted)
    else:
        d = decomp_dir()
        with Lock(d.parent / (d.name + ".lock")):
            g = Gate(repo.art("logs", "decomp-gate.log"))
            g.jobs = a.jobs
            rc = g.main(a.clean, a.planted)
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        a.json.write_text(json.dumps(g.result, indent=1), encoding="utf-8")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
