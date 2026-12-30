"""Time a process tree spends waiting its turn (a machine slot, an away window): marked, so no bound counts it.

    import waitmark
    with waitmark.Mark("a machine slot") as m:      # tools/slots.py, tools/presence.py wait_window
        while not free():
            m.begin()                                # the first real wait opens the mark (a free slot writes nothing)
            time.sleep(0.5)
    waitmark.status(tags, since)                     # tools/childwait.py: (seconds waited since, waiting now, last end)

Why: slot admission holds a new runner while
free memory would fall under the reserve.
Game runs waited there and tools/childwait.py killed them after 400-600 s "with no progress
in the last 60 s": a wait for a turn read as a hang. pad_tests' and shadow_tests' run.py calls hit their callers'
3,600 s bounds the same way (named as flakes). run.py's own bound already started after its slot (its
"slot_wait_seconds"); the callers' bounds around it did not know.

How: tools/childwait.py's popen() gives every child a tag (CHILDWAIT_TAGS, inherited by what it starts; a nested
childwait appends its own). A waiter in the tree writes one mark per tag under %TEMP%/ffcc-waitmarks/<tag>/ while it
waits ({"pid", "start", "end"}), so each bound above it, however deep, adds the time to itself and treats a tree
waiting now as alive. A mark whose process is gone ends at the mark's last write (a killed waiter never holds a bound
open). Not an FFCC_* variable: no stored result keys on it. Stdlib only .
"""
from __future__ import annotations

import json
import os
import shutil
import sys
import tempfile
import time
from pathlib import Path

ENV = "CHILDWAIT_TAGS"
OFF_ENV = "WAITMARK_OFF"   # =1: no marks (the control: a wait counts against the bound again, as before)


def root() -> Path:
    return Path(tempfile.gettempdir()) / "ffcc-waitmarks"


def tags(env=None) -> list[str]:
    return [t for t in (os.environ if env is None else env).get(ENV, "").split(",") if t]


def _alive(pid: int) -> bool:
    if pid == os.getpid():
        return True
    if sys.platform == "win32":
        import ctypes
        k = ctypes.windll.kernel32
        h = k.OpenProcess(0x1000, False, pid)   # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            return False
        code = ctypes.c_ulong()
        ok = k.GetExitCodeProcess(h, ctypes.byref(code))
        k.CloseHandle(h)
        return bool(ok) and code.value == 259   # STILL_ACTIVE
    try:
        os.kill(pid, 0)   # POSIX: signal 0 only checks
        return True
    except OSError:
        return False


class Mark:
    """A wait of this process, marked under each of its tags from begin() to the end of the block."""

    def __init__(self, what: str, env=None):
        self.what, self.tags, self.files, self.start = what, tags(env), [], None
        if (os.environ if env is None else env).get(OFF_ENV) == "1":   # the control (childwait's selftest)
            self.tags = []

    def __enter__(self) -> "Mark":
        return self

    def _write(self, end: float | None) -> None:
        for f in self.files:
            try:
                tmp = f.with_suffix(".tmp")
                tmp.write_text(json.dumps({"pid": os.getpid(), "what": self.what, "start": self.start, "end": end,
                                           "seen": time.time()}), encoding="utf-8")
                os.replace(tmp, f)
            except OSError:
                pass

    def begin(self) -> None:
        """The wait is real: open the mark (idempotent)."""
        if self.start is not None or not self.tags:
            return
        self.start = time.time()
        for t in self.tags:
            d = root() / t
            try:
                d.mkdir(parents=True, exist_ok=True)
                self.files.append(d / f"{os.getpid()}-{time.time_ns()}.json")
            except OSError:
                pass
        self._write(None)

    def end(self) -> None:
        if self.start is not None and self.files:
            self._write(time.time())
        self.files = []

    def __exit__(self, *exc) -> None:
        self.end()


def status(tag_list, since: float, now: float | None = None) -> tuple[float, bool, float | None]:
    """(seconds waited in [since, now] by the tree of any of these tags, whether it waits now, when its last wait
    ended or None). A mark still open whose process is gone counts to its last write."""
    now = time.time() if now is None else now
    spans: list[tuple[float, float]] = []
    waiting, last_end = False, None
    for t in tag_list:
        d = root() / t
        if not d.is_dir():
            continue
        for f in d.glob("*.json"):
            try:
                m = json.loads(f.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                continue
            s, e = float(m.get("start") or 0), m.get("end")
            if e is None:
                if _alive(int(m.get("pid") or 0)):
                    waiting, e = True, now
                else:
                    e = float(m.get("seen") or s)
            e = float(e)
            if e < now:
                last_end = e if last_end is None else max(last_end, e)
            spans.append((max(s, since), min(e, now)))
    # the union of the spans (two waiters of one tree at once count once)
    total, cur_s, cur_e = 0.0, None, None
    for s, e in sorted(x for x in spans if x[1] > x[0]):
        if cur_e is None or s > cur_e:
            if cur_e is not None:
                total += cur_e - cur_s
            cur_s, cur_e = s, e
        else:
            cur_e = max(cur_e, e)
    if cur_e is not None:
        total += cur_e - cur_s
    return total, waiting, last_end


def forget(tag: str) -> None:
    """A tag's marks removed (its bound is done)."""
    shutil.rmtree(root() / tag, ignore_errors=True)   # cachelock: a tag is one childwait's own, never filled again


def new_tag() -> str:
    return f"{os.getpid()}-{time.time_ns()}"


def child_env(env: dict | None, tag: str) -> dict:
    """env (or this process's) with tag appended to CHILDWAIT_TAGS."""
    e = dict(os.environ if env is None else env)
    e[ENV] = ",".join(tags(e) + [tag])
    return e


def selftest() -> dict:
    """Planted marks (no processes waited on): a closed wait counted over its overlap with the bound, two at once
    counted once, an open mark of a live process waits now, one of a dead process ends at its last write."""
    import subprocess
    tag = "selftest-" + new_tag()
    d = root() / tag
    d.mkdir(parents=True, exist_ok=True)
    t = time.time()
    p = subprocess.Popen([sys.executable, "-c", "pass"])
    p.wait()
    dead = p.pid
    marks = [{"pid": 1, "start": t - 100, "end": t - 60, "seen": t - 60},          # 40 s, 30 of them after since
             {"pid": 1, "start": t - 80, "end": t - 70, "seen": t - 70},           # inside the first: counted once
             {"pid": dead, "start": t - 50, "end": None, "seen": t - 45}]          # a dead waiter: 5 s
    for i, m in enumerate(marks):
        (d / f"m{i}.json").write_text(json.dumps(m), encoding="utf-8")
    w, now_waiting, last = status([tag], since=t - 90, now=t)
    live = Mark("selftest", env={ENV: tag})
    live.begin()
    _, live_waiting, _ = status([tag], since=t - 90)
    live.end()
    forget(tag)
    # wall: planted times compared with each other (status(now=t)), no clock elapses in the comparison
    cases = {"overlap_union_dead": abs(w - (30 + 5)) < 0.01 and not now_waiting and abs(last - (t - 45)) < 0.01,
             "live_waits_now": live_waiting,
             "no_tag_no_files": Mark("x", env={}).tags == [],
             "child_env_appends": child_env({ENV: "a"}, "b")[ENV] == "a,b"}
    return {"ok": all(cases.values()), "cases": cases}


if __name__ == "__main__":
    r = selftest()
    print(json.dumps(r))
    raise SystemExit(0 if r["ok"] else 1)
