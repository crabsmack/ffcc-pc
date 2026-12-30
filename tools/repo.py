"""Shared paths of the repo (stdlib only, importable from `python -I` tools).

ROOT is this checkout. ARTIFACTS is the one gitignored artifacts directory shared by every worktree
of the repo (the shared rule: `<main checkout>/artifacts`, or $FFCC_ARTIFACTS / $DKIT_ARTIFACTS),
so caches such as the disc's SHA-1 and the fetched decomp are made once, not once per worktree.

A tool run with `python -I` doesn't get its own folder on sys.path; it adds tools/ itself:

    sys.path.insert(0, str(Path(__file__).resolve().parent))   # tools/ (tracked code only)
"""
from __future__ import annotations

import os
import subprocess
import tomllib
from functools import cache
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PINS = ROOT / "config" / "pins.toml"


def _apply_priority() -> None:
    """Every tool that imports this runs in the background: CPU below normal, I/O and memory
    priority low; the processes it starts inherit the class (Windows passes BELOW_NORMAL on).
    Builds and test runs must
    not slow the machine down: stdlib-only so `python -I`
    tools get it too. FFCC_PRIORITY=normal (or DKIT_PRIORITY=normal) does the opposite and raises
    this process back to normal, for what is played (play.py) or a timing that must not be
    preempted (perf.py, G7/M6); those set it themselves before importing this module."""
    import sys
    if sys.platform != "win32":
        return
    import ctypes
    from ctypes import wintypes
    normal = "normal" in (os.environ.get("FFCC_PRIORITY", "").lower(), os.environ.get("DKIT_PRIORITY", "").lower())
    try:
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.GetCurrentProcess.restype = wintypes.HANDLE
        h = wintypes.HANDLE(k32.GetCurrentProcess())
        k32.SetPriorityClass(h, 0x00000020 if normal else 0x00004000)   # NORMAL / BELOW_NORMAL
        io = ctypes.c_ulong(2 if normal else 1)                         # IoPriorityNormal / Low
        ctypes.WinDLL("ntdll").NtSetInformationProcess(h, 33, ctypes.byref(io), 4)

        class _MemPrio(ctypes.Structure):
            _fields_ = [("MemoryPriority", wintypes.ULONG)]
        mp = _MemPrio(5 if normal else 2)                               # MEMORY_PRIORITY_NORMAL / LOW
        k32.SetProcessInformation(h, 0, ctypes.byref(mp), ctypes.sizeof(mp))
    except (OSError, AttributeError):
        pass


_apply_priority()

# Every check's game window out of the way (port/test_window.h), so a running
# test never takes over the screen
# of whoever uses the machine. Set here, so every tool and what it starts has it: a windowed run of
# ffcc.exe (perf's timings, the present path's pictures, the launcher's window) is cloaked by DWM where
# SDL puts it (the same monitor and DPI), never activated, no taskbar button. Measured equal to the
# on-screen window. Tools that start the exe with a cleaned
# environment (run.py, the online seats) pass test_window_env() on. FFCC_TEST_WINDOW=off shows the
# window again (e.g. to watch a check); play.py drops it unless its caller set
# it (TEST_WINDOW_INHERITED: a check that runs play.py --smoke).
TEST_WINDOW_DEFAULT = "cloak"
TEST_WINDOW_INHERITED = "FFCC_TEST_WINDOW" in os.environ
os.environ.setdefault("FFCC_TEST_WINDOW", TEST_WINDOW_DEFAULT)
# FFCC_* variables a tool's cleaned environment keeps (the window's placement is not an input: it
# changes no measurement, so no result cache keys on it either)
KEEP_ENV = ("FFCC_TEST_WINDOW", "FFCC_RUN_JOURNAL")
# Every runner slot (tools/slots.py: the game, Dolphin, a session's seats) waits for room on the machine: tools/room.py,
# one rule: RAM, promised memory and CPU, less a
# reserve for whoever is at the PC. This project adds the disk floor. Set
# here so every tool, and what it starts, has it (a cleaned environment drops it: such a child takes no slot of its own).
os.environ.setdefault("DKIT_SLOT_ADMIT", "presence:admit_slot")
os.environ.setdefault("DKIT_ROOM_STATE", "presence:room_state")
# The other two slot hooks: a runner's
# footprint from its kind's measured peaks (footprint.slot_size), and a wait marked so no bound above it
# counts the wait (waitmark.Mark).
os.environ.setdefault("DKIT_SLOT_SIZER", "footprint:slot_size")
os.environ.setdefault("DKIT_SLOT_WAITMARK", "waitmark:Mark")
# A selftest's planted runs (stand-in exes, python children through memcap) never size a real runner kind in the memory
# book (tools/footprint.py: run_selftest's fake ffcc.exe and childwait's planted children, 10-30 MB each,
# filled `runner game` within a minute of a checklist run). Every tool imports this module, so a `--selftest` process
# marks its whole tree; footprint.record_runner skips while the mark is set.
if "--selftest" in __import__("sys").argv:
    os.environ.setdefault("DKIT_FOOTPRINT_PLANTED", "1")


def test_window_env() -> dict:
    """{"FFCC_TEST_WINDOW": the mode} for an environment built without os.environ's FFCC_* variables, and the run
    journal's directory when a checker's row set one (tools/runjournal.py; every run of the exe
    records its switches there, so a run started from a cleaned environment must carry it too)."""
    return {"FFCC_TEST_WINDOW": os.environ.get("FFCC_TEST_WINDOW", TEST_WINDOW_DEFAULT), **journal_env()}


def journal_env() -> dict:
    """{"FFCC_RUN_JOURNAL": dir} when a checker's row set one (tools/runjournal.py), else {}: every environment built
    without os.environ's FFCC_* variables passes it on (tools/reach.py's selftest finds one that doesn't)."""
    j = os.environ.get("FFCC_RUN_JOURNAL")
    return {"FFCC_RUN_JOURNAL": j} if j else {}


@cache
def pins() -> dict:
    with open(PINS, "rb") as f:
        return tomllib.load(f)


@cache
def artifacts() -> Path:
    env = os.environ.get("FFCC_ARTIFACTS") or os.environ.get("DKIT_ARTIFACTS")
    if env:
        p = Path(env)
    else:
        try:
            common = subprocess.run(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"],
                                    cwd=ROOT, capture_output=True, text=True, check=True).stdout.strip()
            p = Path(common).parent / "artifacts"
        except (OSError, subprocess.CalledProcessError):
            p = ROOT / "artifacts"
    p.mkdir(parents=True, exist_ok=True)
    return p


def art(*parts: str) -> Path:
    """A path under the shared artifacts dir, its parent created."""
    p = artifacts().joinpath(*parts)
    p.parent.mkdir(parents=True, exist_ok=True)
    return p


PRIVATE_KEEP_S = 6 * 3600


def checkout_worker(prefix: str = "dev") -> str:
    """A default worker name of this checkout ("dev-<6 hex of its path>"): a suite that builds the
    game (picture_tests, pad_tests) must not share one "dev" build across worktrees. Measured
    2026-11-30: one checkout's tests ran on "dev" while another's rebuilt
    "dev" from its own tree, so the first run scored a build without the fixes it was
    checking (the dungeon rows at the shadow control's scores, 13-18). Persistent, so incremental
    builds stay fast; unlike private_dir, not one per run."""
    import hashlib
    return f"{prefix}-{hashlib.sha1(str(ROOT).lower().encode()).hexdigest()[:6]}"


def private_dir(*parts: str) -> Path:
    """A fresh directory of this process under <artifacts>/<parts>/run-<pid>-<time>/: a test suite's
    default build-and-run dir. The same suite may run several times at once; with
    one shared dir, one run relinks the exe and PDB the other is running and symbolising
    (measured: debug_tests 57/94, "site None:None" and "#0 None", with two runs 0.5 s
    apart in one dir; 94/94 apart). Sibling run-* dirs older than 6 h are removed (a suite takes
    minutes), so the latest failures stay for inspection and the dir doesn't grow without bound."""
    import shutil
    import time
    base = artifacts().joinpath(*parts)
    base.mkdir(parents=True, exist_ok=True)
    now = time.time()
    for old in base.glob("run-*"):
        try:
            if old.is_dir() and now - old.stat().st_mtime > PRIVATE_KEEP_S:
                shutil.rmtree(old, ignore_errors=True)
        except OSError:
            pass
    p = base / f"run-{os.getpid()}-{int(now * 1000)}"
    p.mkdir()
    return p


def write_atomic(path: Path, text: str) -> None:
    """Write a file other processes may be reading at the same moment: a private temp file, then
    os.replace, so a reader sees the old whole file or the new whole one, never a truncated one.
    Measured 2026-12-06: with the checklist's steps at once, gba_hw_tests and m4a_tests read
    <artifacts>/p4/gba/toolchain.json while another step's toolchain.py was rewriting it
    (JSONDecodeError at char 0, both failed in 1 s)."""
    import time
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.{os.getpid()}.tmp")
    tmp.write_text(text, encoding="utf-8")
    for i in range(50):   # Windows: a reader holding the file open makes replace fail for a moment
        try:
            os.replace(tmp, path)
            return
        except PermissionError:
            time.sleep(0.1)
    os.replace(tmp, path)


class dir_lock:
    """An exclusive lock on directory `d` (a `.lock` file in it, OS byte-range locked: released when
    the holder exits, crashes or is killed), held for a `with` block; waiters poll every half second
    and say once that they wait.

    Why: the merge checklist and the gate (tools/gate.py) run their steps at
    once, and several steps build the same worker (`build.py --worker W` first, then the test runs
    W's exe). Two builds in one worker dir race on the overlay, the junction, link.json and
    build.json; one waiting for the other finds nothing to do (a no-op build, no relink)."""

    def __init__(self, d: Path, what: str = "", log=None):
        self.path = Path(d) / ".lock"
        self.what = what or str(d)
        self.log = log
        self.f = None

    def __enter__(self):
        import sys
        import time
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.f = open(self.path, "a+b")
        said = False
        while True:
            try:
                if sys.platform == "win32":
                    import msvcrt
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(self.f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                return self
            except OSError:
                if not said and self.log:
                    self.log(f"[lock] waiting for {self.what} (another process holds it)")
                said = True
                time.sleep(0.5)

    def __exit__(self, *exc):
        import sys
        try:
            if sys.platform == "win32":
                import msvcrt
                self.f.seek(0)
                msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl
                fcntl.flock(self.f.fileno(), fcntl.LOCK_UN)
        except OSError:
            pass
        self.f.close()
        return False


class key_lock(dir_lock):
    """dir_lock for a directory that is deleted and built again (a content-keyed cache, a shared tree): the lock file
    sits beside it (`<d>.lock`), never in it, so deleting d never deletes the lock another process holds.

    Why: two checks at once both found no Linux Aurora build of one key and
    built it in one directory, each deleting it first (tools/linux/inwsl.py, no lock): the second's delete landed
    1 s before the first's ninja finished ("aurora: build rc 1"). The pattern: under this lock, check the stamp
    again (another process may have built it while this one waited), then delete and build. tools/port/
    cachelock_scan.py fails a delete-then-fill with neither a lock nor a `cachelock:` reason."""

    def __init__(self, d: Path, what: str = "", log=None):
        super().__init__(d, what, log)
        d = Path(d)
        self.path = d.with_name(d.name + ".lock")


def build_side(W: Path, name: str) -> dict:
    """A worker build's side record W/logs/<name>.json (aurora, mgba, netlibs), checked against its build.json: the
    record's key must be the one the build used (build.json[name]["key"]; netlibs: build.json["netplay"]["key"]).

    Why: a dir filled by build.py
    --from can hold records of its
    own earlier build, and the Linux
    build and the packages read Aurora's
    headers, DLLs and licences by them."""
    import json
    W = Path(W)
    side = json.loads((W / "logs" / f"{name}.json").read_text(encoding="utf-8"))
    bj = json.loads((W / "build.json").read_text(encoding="utf-8"))
    want = (bj.get("netplay") if name == "netlibs" else bj.get(name)) or {}
    if want.get("key") and side.get("key") != want["key"]:
        raise SystemExit(f"{W / 'logs' / (name + '.json')}: key {side.get('key')}, but {W / 'build.json'} was built with "
                         f"{name} key {want['key']} (a stale side record: rebuild {W.name})")
    return side


PORT_CLAIM_S = 3600


def loopback_ports(n: int = 1, lo: int = 20000, hi: int = 49000, tcp: bool = False, bind_check: bool = True) -> int:
    """A base port P whose P..P+n-1 no other process of this machine was handed in the last hour and (bind_check)
    that bind on 127.0.0.1 now (UDP; TCP too with tcp): a test session's ports.

    Why: the session harnesses drew their ports at random from overlapping ranges
    (net_tests 20000-49000, netwait, launcher_tests, online_tests, linux_tests 30000-49000). With sessions at once
    (the gate's session stage, 3 shards), the host counted 26 datagrams refused where alone it counts its 8
    planted ones: 18 reached it from another session's seats (refused by session id, so the verdict held). A port a
    live session holds is now never drawn again, and two processes never draw the same block within the hour (the
    claims: <artifacts>/cache/ports/claims.jsonl under a lock). Below Windows' dynamic range (49152 up), where
    Hyper-V / WSL reserve UDP blocks (net_tests, 2026-12-03)."""
    import json
    import random
    import socket
    import time
    d = artifacts() / "cache" / "ports"
    d.mkdir(parents=True, exist_ok=True)
    claims = d / "claims.jsonl"
    with dir_lock(d, "the port claims"):
        now = time.time()
        live = []
        if claims.exists():
            for line in claims.read_text(encoding="utf-8").splitlines():
                try:
                    c = json.loads(line)
                except ValueError:
                    continue
                if now - c.get("t", 0) < PORT_CLAIM_S:
                    live.append(c)
        for _ in range(200):
            p = random.randrange(lo, hi - n)
            if any(p < c["p"] + c["n"] and c["p"] < p + n for c in live):
                continue
            if bind_check:
                ok = True
                for q in range(p, p + n):
                    for kind in ((socket.SOCK_DGRAM, socket.SOCK_STREAM) if tcp else (socket.SOCK_DGRAM,)):
                        s = socket.socket(socket.AF_INET, kind)
                        try:
                            s.bind(("127.0.0.1", q))
                        except OSError:
                            ok = False
                        finally:
                            s.close()
                        if not ok:
                            break
                    if not ok:
                        break
                if not ok:
                    continue
            live.append({"p": p, "n": n, "t": now, "pid": os.getpid()})
            write_atomic(claims, "".join(json.dumps(c) + "\n" for c in live))
            return p
    return random.randrange(lo, hi - n)   # nothing found in 200 draws: the old draw (bind failures retried by callers)


def clone_complete_at(tree: Path, commit: str) -> bool:
    """Whether a local clone of <artifacts>/decomp (a blobless partial clone of upstream) holds every blob of
    `commit`'s tree. Its clones (tools/decomp/gate.py --tree, tools/p4/gba_toolchain.py) are `--local`
    copies of the shared checkout's objects at clone time and no promisors: after a pin bump they have the
    new commit and its trees (the shared checkout had fetched history blob-less) but not its changed blobs,
    which no fetch brings (the commit is already there), and `checkout --force` fails after moving HEAD.
    Measured at the first bump, cc13daa -> 7e83f88: both checklist steps failed in 1 s.
    A clone that fails this is removed and cloned again (`rmtree_force`)."""
    if not (tree / ".git").exists():
        return False
    ls = subprocess.run(["git", "-C", str(tree), "ls-tree", "-r", commit], capture_output=True, text=True)
    if ls.returncode:
        return False
    blobs = "".join(line.split()[2] + "\n" for line in ls.stdout.splitlines() if line.split()[1:2] == ["blob"])
    chk = subprocess.run(["git", "-C", str(tree), "cat-file", "--batch-check"], input=blobs, capture_output=True,
                         text=True)
    return chk.returncode == 0 and " missing" not in chk.stdout


def rmtree_force(p: Path) -> None:
    """Remove a cache directory whose files may be read-only (git's packs and loose objects on Windows)."""
    import shutil
    import stat

    def again(func, path, _exc):
        os.chmod(path, stat.S_IWRITE)
        func(path)
    shutil.rmtree(p, onerror=again)
