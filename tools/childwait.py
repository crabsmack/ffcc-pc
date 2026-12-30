"""Waits on child processes that survive I/O starvation: past its bound, a child still making progress is waited for.

    import childwait
    r = childwait.run([exe, ...], capture_output=True, text=True, timeout=600)   # as subprocess.run
    p = childwait.popen([exe, ...]); rc = childwait.wait(p, 600)                  # as Popen + p.wait(timeout=600)
    dl = childwait.Deadline(600, [p]); while p.poll() is None and not dl.expired(): ...   # a polling loop

    uv run python -I tools/childwait.py --selftest

Why: every tool here runs at low I/O priority (tools/repo.py),
and a normal-priority disk writer elsewhere (another program,
a virtual machine) starves our reads and writes by 100x or more: the exe's start-up disc hash read 48-80
MiB a minute under 2 x 128 MiB writers (1,318 s for a 6.4 s step). A wall-clock bound on such a child is a
false failure under that load: card_tests' game runs and gba_hw_tests' JOY-log replay (5 s of CPU in 35 minutes,
twice) were. This is the fix for every such site.

The rule: a child is never killed before its bound (callers keep their numbers). At the bound, and every WINDOW_S
after it, the child's progress over the last window (at the bound: the bound's last window, or its second half when
the bound is shorter than two windows) is judged: read + write bytes of at least MIN_IO_BPS x the
window (1 MiB a minute), or hard page faults of at least MIN_FAULTS_PS x the window (6 a minute: pages read in by
faults, which the I/O counters miss), or CPU time of at least MIN_CPU_FRAC x the window (1 s a minute;
`cpu=False` turns it off, for the game, whose audio and render threads spin while a deadlocked game thread makes
nothing). Progress: another
window, up to CAP_S past the bound (an hour: a child progressing forever is stopped too). None: the bound fires as
it always did (subprocess.TimeoutExpired). So a silent hang is killed at its bound, exactly as before; a starved
child waits; a busy hang (a loop spinning, or printing) is killed at the cap.

What is counted: the child and every process it starts (a Windows job object for accounting only, no limits, made
before the child runs: `popen()` starts it suspended, assigns it, resumes it; a job a caller already has, such as
tools/memcap.py's, can be given instead). A process in a nested job (memcap's game under a tool's run.py) counts in
every job above it. Where no job can be made (or not Windows), the child's own counters (/proc on Linux, with its
descendants).
"""
from __future__ import annotations

import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import waitmark  # noqa: E402  (tools/waitmark.py: a tree's waits for a slot or an away window, never counted)

WINDOW_S = 60.0                # the span progress is judged over, at the bound and after it
CAP_S = 3600.0                  # the most a wait adds past its bound
MIN_IO_BPS = (1 << 20) / 60.0   # read + write bytes a second that count as progress (1 MiB a minute)
MIN_CPU_FRAC = 1.0 / 60.0       # CPU seconds a second that count as progress (1 s a minute)
# hard page faults a second that count as progress (6 a minute): a page read in by a fault (code,
# a mapped file) is paging I/O, which no process's I/O counters count, so a child starved at a page-in under a
# normal-priority writer showed 0 bytes and ~0 CPU while it faulted 1-2 pages a second in (four game seats at one
# page of the GPU driver's compiler, 3.5 min). Counted per process (SystemProcessInformation's HardFaultCount; Linux:
# majflt), over the same tree as the rest.
MIN_FAULTS_PS = 6.0 / 60.0

if sys.platform == "win32":
    import ctypes
    from ctypes import wintypes

    _k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _k32.CreateJobObjectW.restype = wintypes.HANDLE
    _k32.CreateJobObjectW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p]
    _k32.QueryInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD,
                                               ctypes.c_void_p]
    _k32.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    _k32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    _k32.TerminateJobObject.argtypes = [wintypes.HANDLE, wintypes.UINT]
    _k32.CloseHandle.argtypes = [wintypes.HANDLE]
    _k32.GetProcessIoCounters.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
    _k32.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.c_void_p] * 4

    class _IO(ctypes.Structure):
        _fields_ = [(n, ctypes.c_uint64) for n in ("ReadOps", "WriteOps", "OtherOps", "ReadBytes", "WriteBytes",
                                                    "OtherBytes")]

    class _BasicAcct(ctypes.Structure):
        _fields_ = [("TotalUserTime", ctypes.c_int64), ("TotalKernelTime", ctypes.c_int64),
                    ("ThisPeriodTotalUserTime", ctypes.c_int64), ("ThisPeriodTotalKernelTime", ctypes.c_int64),
                    ("TotalPageFaultCount", wintypes.DWORD), ("TotalProcesses", wintypes.DWORD),
                    ("ActiveProcesses", wintypes.DWORD), ("TotalTerminatedProcesses", wintypes.DWORD)]

    class _BasicAndIo(ctypes.Structure):
        _fields_ = [("Basic", _BasicAcct), ("Io", _IO)]

    class _BasicLimit(ctypes.Structure):
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
                    ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
                    ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD),
                    ("SchedulingClass", wintypes.DWORD)]

    _JOB_BASIC_AND_IO_ACCOUNTING = 8
    _JOB_BASIC_PROCESS_ID_LIST = 3
    _JOB_BASIC_LIMIT = 2
    _LIMIT_BREAKAWAY_OK = 0x800      # a descendant that asks to leave the job may (never a new failure mode)
    _CREATE_SUSPENDED = 0x4


def hard_faults(pids=None) -> dict[int, int]:
    """{pid: hard page faults so far} for pids (None: every process). Windows: SystemProcessInformation's
    HardFaultCount; Linux: /proc/PID/stat's majflt. Missing processes are left out; {} where unknown."""
    out: dict[int, int] = {}
    if sys.platform == "win32":
        import struct
        q = ctypes.WinDLL("ntdll").NtQuerySystemInformation
        size = 1 << 21
        for _ in range(5):
            buf = ctypes.create_string_buffer(size)
            got = ctypes.c_ulong()
            st = q(5, buf, size, ctypes.byref(got)) & 0xFFFFFFFF
            if st == 0xC0000004:   # STATUS_INFO_LENGTH_MISMATCH
                size = max(size, got.value) * 2
                continue
            if st:
                return {}
            raw, at = buf.raw, 0
            while at + 88 <= len(raw):   # x64: NextEntryOffset +0, HardFaultCount +16, UniqueProcessId +80
                nxt, = struct.unpack_from("<I", raw, at)
                hard, = struct.unpack_from("<I", raw, at + 16)
                pid, = struct.unpack_from("<Q", raw, at + 80)
                if pids is None or pid in pids:
                    out[pid] = hard
                if not nxt:
                    break
                at += nxt
            return out
        return {}
    for p in (pids if pids is not None else [int(d) for d in os.listdir("/proc") if d.isdigit()]):
        try:
            st = open(f"/proc/{p}/stat").read()
            out[p] = int(st[st.rindex(")") + 2:].split()[9])
        except (OSError, ValueError, IndexError):
            pass
    return out


def _job_pids(job) -> list[int]:
    """The process ids in a Windows job (JobObjectBasicProcessIdList)."""
    n = 512

    class _Ids(ctypes.Structure):
        _fields_ = [("Assigned", wintypes.DWORD), ("InList", wintypes.DWORD), ("Ids", ctypes.c_size_t * n)]
    ids = _Ids()
    if not _k32.QueryInformationJobObject(job, _JOB_BASIC_PROCESS_ID_LIST, ctypes.byref(ids), ctypes.sizeof(ids), None):
        return []
    return [int(ids.Ids[i]) for i in range(min(ids.InList, n))]


class Watch:
    """A child's progress counters: (read + write bytes, CPU seconds, hard page faults) of it and what it starts."""

    def __init__(self, proc: subprocess.Popen, job=None, make_job: bool = True):
        self.proc, self.job, self.own_job, self.how = proc, job, False, "process"
        if sys.platform == "win32":
            if job:
                self.how = "job (given)"
            elif make_job:
                self.job = self._make_job()
                self.own_job = bool(self.job)
                self.how = "job" if self.job else "process"

    def _make_job(self):
        handle = int(getattr(self.proc, "_handle", 0) or 0)
        if not handle:
            return None
        job = _k32.CreateJobObjectW(None, None)
        if not job:
            return None
        lim = _BasicLimit()
        lim.LimitFlags = _LIMIT_BREAKAWAY_OK
        _k32.SetInformationJobObject(job, _JOB_BASIC_LIMIT, ctypes.byref(lim), ctypes.sizeof(lim))
        if _k32.AssignProcessToJobObject(job, handle):
            return job
        _k32.CloseHandle(job)
        return None

    def sample(self) -> tuple[int, float, int] | None:
        """(bytes read + written, CPU seconds, hard page faults of the live processes) so far, or None where unknown."""
        if sys.platform == "win32":
            if self.job:
                info = _BasicAndIo()
                if _k32.QueryInformationJobObject(self.job, _JOB_BASIC_AND_IO_ACCOUNTING, ctypes.byref(info),
                                                  ctypes.sizeof(info), None):
                    pids = set(_job_pids(self.job)) or {self.proc.pid}
                    return (int(info.Io.ReadBytes + info.Io.WriteBytes),
                            (info.Basic.TotalUserTime + info.Basic.TotalKernelTime) / 1e7,
                            sum(hard_faults(pids).values()))
            handle = int(getattr(self.proc, "_handle", 0) or 0)
            if not handle:
                return None
            io = _IO()
            t = [ctypes.c_int64() for _ in range(4)]
            if not _k32.GetProcessIoCounters(handle, ctypes.byref(io)):
                return None
            cpu = (t[2].value + t[3].value) / 1e7 if _k32.GetProcessTimes(handle, *map(ctypes.byref, t)) else 0.0
            return int(io.ReadBytes + io.WriteBytes), cpu, sum(hard_faults({self.proc.pid}).values())
        return _proc_tree_sample(self.proc.pid)

    def kill(self) -> None:
        """Kill the child and, with a job of our own, every process it started (only those)."""
        if self.own_job and self.job:
            _k32.TerminateJobObject(self.job, 1)
        try:
            self.proc.kill()
        except OSError:
            pass

    def close(self) -> None:
        if self.own_job and self.job:
            _k32.CloseHandle(self.job)
        self.job = None
        self.own_job = False
        tag = getattr(self.proc, "_childwait_tag", None)
        if tag and self.proc.poll() is not None:
            waitmark.forget(tag)


def _proc_tree_sample(pid: int) -> tuple[int, float, int] | None:
    """Linux: rchar + wchar, utime + stime (+ waited children's) and majflt of pid and its live descendants."""
    try:
        tick = os.sysconf("SC_CLK_TCK")
        kids: dict[int, list[int]] = {}
        for d in os.listdir("/proc"):
            if d.isdigit():
                try:
                    st = open(f"/proc/{d}/stat").read()
                    kids.setdefault(int(st[st.rindex(")") + 2:].split()[1]), []).append(int(d))
                except (OSError, ValueError, IndexError):
                    pass
        io, cpu, faults, todo, seen = 0, 0.0, 0, [pid], set()
        while todo:
            p = todo.pop()
            if p in seen:
                continue
            seen.add(p)
            try:
                for line in open(f"/proc/{p}/io").read().splitlines():
                    if line.startswith(("rchar:", "wchar:")):
                        io += int(line.split()[1])
                st = open(f"/proc/{p}/stat").read()
                f = st[st.rindex(")") + 2:].split()
                cpu += sum(int(x) for x in f[11:15]) / tick
                faults += int(f[9])   # majflt
            except (OSError, ValueError, IndexError):
                if p == pid:
                    return None
            todo += kids.get(p, [])
        return io, cpu, faults
    except OSError:
        return None


def track(proc: subprocess.Popen, job=None) -> Watch:
    """The proc's Watch (made once; `job`: a job handle the caller already put it in, e.g. memcap's)."""
    w = getattr(proc, "_childwait", None)
    if w is None:
        w = Watch(proc, job)
        proc._childwait = w
    return w


def popen(*args, **kwargs) -> subprocess.Popen:
    """subprocess.Popen, with the child in an accounting job from its first instruction (Windows: started suspended,
    assigned, resumed), so what it starts is counted too. The child gets a wait tag (tools/waitmark.py): what its tree
    waits at a machine slot or for an away window never counts toward a bound here."""
    tag = waitmark.new_tag()
    kwargs["env"] = waitmark.child_env(kwargs.get("env"), tag)
    if sys.platform != "win32":
        p = subprocess.Popen(*args, **kwargs)
        p._childwait_tag = tag
        track(p)
        return p
    kwargs["creationflags"] = kwargs.get("creationflags", 0) | _CREATE_SUSPENDED
    p = subprocess.Popen(*args, **kwargs)
    p._childwait_tag = tag
    try:
        track(p)
    finally:
        if ctypes.WinDLL("ntdll").NtResumeProcess(wintypes.HANDLE(int(p._handle))) != 0:
            p.kill()
            p.wait()
            raise OSError(f"childwait: could not resume pid {p.pid}")
    return p


def progressed(a: tuple | None, b: tuple | None, span: float, cpu: bool = True) -> str | None:
    """Why the counters a -> b over `span` seconds are progress ("12 MiB" / "40 pages faulted in" / "3.1 s CPU"),
    or None. a, b: Watch.sample()'s (bytes, CPU s[, hard faults])."""
    if a is None or b is None:
        return None
    span = max(span, 1e-3)
    io, c = b[0] - a[0], b[1] - a[1]
    if io >= MIN_IO_BPS * span:
        return f"{io / 2**20:.1f} MiB read/written"
    # a process that exited between the samples takes its faults with it: a drop is no progress, never negative
    faults = max(0, b[2] - a[2]) if len(a) > 2 and len(b) > 2 else 0
    if faults >= MIN_FAULTS_PS * span:
        return f"{faults} pages faulted in"
    if cpu and c >= MIN_CPU_FRAC * span:
        return f"{c:.1f} s of CPU"
    return None


def _say(msg: str) -> None:
    print(f"childwait: {msg}", file=sys.stderr, flush=True)


def _tag(proc: subprocess.Popen, what: str) -> str:
    if what:
        return what
    a = proc.args if isinstance(proc.args, (list, tuple)) else [proc.args]
    head = os.path.basename(str(a[0])) if a else "?"
    rest = " ".join(str(x) for x in a[1:] if "\n" not in str(x))
    return f"{head} {rest}"[:120].strip()


def _bounded(proc: subprocess.Popen, step, timeout: float, window: float, cap: float, cpu: bool, what: str):
    """Call step(t) (blocks up to t s, raises TimeoutExpired if the child isn't done) under the rule above."""
    w = track(proc)
    proc._childwait_added = 0.0
    t0 = time.monotonic()
    wall0 = time.time()
    tags = [proc._childwait_tag] if getattr(proc, "_childwait_tag", None) else []
    deadline = t0 + timeout
    # the span judged at the bound: its last window, or its second half when it is shorter than two (a short bound's
    # start-up reads, the interpreter's or the exe's, are not progress past it)
    first = max(0.0, timeout - window, timeout / 2)
    try:
        return step(first)
    except subprocess.TimeoutExpired:
        pass
    s0, ts0 = w.sample(), time.monotonic()
    while True:
        try:
            return step(max(0.0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            pass
        now = time.monotonic()
        # the tree's waits for a machine slot or an away window are not the child's time (tools/waitmark):
        # the bound moves on by them, a tree waiting now is waited for, and progress is judged only over a window
        # after its last wait
        waited, waiting, last_end = waitmark.status(tags, wall0) if tags else (0.0, False, None)
        since_wait = time.time() - last_end if last_end is not None else None
        if now < deadline and not waiting and not waited:
            continue   # the step woke a little early (a wait's timeout): no wait to account for, the same window
        if waiting or now < t0 + timeout + waited or (since_wait is not None and since_wait < window):
            deadline = max(t0 + timeout + waited, now + (window if waiting else 0.0),
                           now + (window - since_wait if since_wait is not None and since_wait < window else 0.0))
            s0, ts0 = w.sample(), now
            if waiting and not getattr(proc, "_childwait_said_wait", False):
                proc._childwait_said_wait = True
                _say(f"{_tag(proc, what)}: waiting its turn (a machine slot or an away window, {waited:.0f} s so far): "
                     f"not counted in its {timeout:g} s bound")
            continue
        s1 = w.sample()
        why = progressed(s0, s1, now - ts0, cpu)
        added = now - t0 - timeout - waited
        if why is None or added >= cap:
            proc._childwait_added = added
            _say(f"{_tag(proc, what)}: past its {timeout:g} s bound " + (f"+ the {cap:g} s cap" if why else
                 f"with no progress in the last {now - ts0:.1f} s") + f" (pid {proc.pid}, counted by {w.how})")
            raise subprocess.TimeoutExpired(proc.args, now - t0)
        _say(f"{_tag(proc, what)}: past its {timeout:g} s bound but still progressing ({why} in {now - ts0:.1f} s): "
             f"waiting (+{added:.0f} s)")
        s0, ts0 = s1, now
        deadline = now + window
        proc._childwait_added = added


def wait(proc: subprocess.Popen, timeout: float | None, *, window: float = WINDOW_S, cap: float = CAP_S,
         cpu: bool = True, what: str = "") -> int:
    """Popen.wait(timeout) under the rule: the return code, or subprocess.TimeoutExpired (the child is left running,
    as Popen.wait leaves it). added(proc) is the time waited past the bound."""
    if timeout is None:
        return proc.wait()
    return _bounded(proc, lambda t: proc.wait(timeout=t), timeout, window, cap, cpu, what)


def communicate(proc: subprocess.Popen, input=None, timeout: float | None = None, *, window: float = WINDOW_S,
                cap: float = CAP_S, cpu: bool = True, what: str = ""):
    """Popen.communicate(input, timeout) under the rule: (stdout, stderr), or subprocess.TimeoutExpired (the child is
    left running, as Popen.communicate leaves it)."""
    if timeout is None:
        return proc.communicate(input)
    sent = [False]

    def step(t):
        if sent[0]:
            return proc.communicate(timeout=t)
        sent[0] = True
        return proc.communicate(input, timeout=t)
    return _bounded(proc, step, timeout, window, cap, cpu, what)


def added(proc: subprocess.Popen) -> float:
    """Seconds the last wait on proc ran past its bound (0 when it ended inside it)."""
    return float(getattr(proc, "_childwait_added", 0.0))


def run(*popenargs, input=None, capture_output: bool = False, timeout: float | None = None, check: bool = False,
        window: float = WINDOW_S, cap: float = CAP_S, cpu: bool = True, what: str = "", **kwargs):
    """subprocess.run under the rule. On a timeout the child and what it started are killed and TimeoutExpired is
    raised with the output so far, as subprocess.run does."""
    if capture_output:
        if kwargs.get("stdout") is not None or kwargs.get("stderr") is not None:
            raise ValueError("stdout and stderr arguments may not be used with capture_output.")
        kwargs["stdout"] = kwargs["stderr"] = subprocess.PIPE
    if input is not None:
        if kwargs.get("stdin") is not None:
            raise ValueError("stdin and input arguments may not both be used.")
        kwargs["stdin"] = subprocess.PIPE
    with popen(*popenargs, **kwargs) as proc:
        w = track(proc)
        try:
            out, err = communicate(proc, input, timeout, window=window, cap=cap, cpu=cpu, what=what)
        except subprocess.TimeoutExpired as exc:
            w.kill()
            exc.stdout, exc.stderr = proc.communicate()
            w.close()
            raise
        except BaseException:
            w.kill()
            w.close()
            raise
        w.close()
        rc = proc.poll()
        if check and rc:
            raise subprocess.CalledProcessError(rc, proc.args, output=out, stderr=err)
    return subprocess.CompletedProcess(proc.args, rc, out, err)


def call(*popenargs, timeout: float | None = None, **kwargs) -> int:
    """subprocess.call under the rule (the child killed on a timeout, then TimeoutExpired)."""
    return run(*popenargs, timeout=timeout, **kwargs).returncode


class Deadline:
    """A polling loop's bound under the rule: expired() is False until `timeout` s have passed, then True only when
    the procs (summed) made no progress over the last window; each window of progress moves it on, up to `cap`."""

    def __init__(self, timeout: float, procs=(), *, window: float = WINDOW_S, cap: float = CAP_S, cpu: bool = True,
                 what: str = ""):
        self.t0 = time.monotonic()
        self.wall0 = time.time()
        self.timeout, self.window, self.cap, self.cpu, self.what = timeout, window, cap, cpu, what
        self.end = self.t0 + timeout
        self.procs = list(procs)
        self.hist: list[tuple[float, tuple[int, float] | None]] = []
        self.added = 0.0
        self._sample()

    def add(self, proc: subprocess.Popen) -> None:
        """Count another child (started after the deadline was made)."""
        self.procs.append(proc)

    def _sum(self) -> tuple[int, float, int] | None:
        got = [track(p).sample() for p in self.procs]
        got = [g for g in got if g is not None]
        if not got:
            return None
        return sum(g[0] for g in got), sum(g[1] for g in got), sum(g[2] for g in got if len(g) > 2)

    def _sample(self) -> None:
        now = time.monotonic()
        if not self.hist or now - self.hist[-1][0] >= min(self.window, max(self.timeout, 0.1)) / 4:
            self.hist.append((now, self._sum()))
            self.hist = [h for h in self.hist if now - h[0] <= 2 * self.window] or self.hist[-1:]

    def remaining(self) -> float:
        return self.end - time.monotonic()

    def expired(self) -> bool:
        self._sample()
        now = time.monotonic()
        if now < self.end:
            return False
        # the procs' waits for a slot or an away window moved the bound on (as _bounded)
        tags = [p._childwait_tag for p in self.procs if getattr(p, "_childwait_tag", None)]
        waited, waiting, last_end = waitmark.status(tags, self.wall0) if tags else (0.0, False, None)
        since_wait = time.time() - last_end if last_end is not None else None
        if waiting or now < self.t0 + self.timeout + waited or (since_wait is not None and since_wait < self.window):
            self.end = max(self.t0 + self.timeout + waited, now + (self.window if waiting else 0.0),
                           now + (self.window - since_wait if since_wait is not None and since_wait < self.window
                                  else 0.0))
            self.hist = [(now, self._sum())]
            return False
        # the span judged: the last window, or the second half of a bound shorter than two windows (as _bounded)
        span = min(self.window, (now - self.t0) / 2)
        older = [h for h in self.hist if now - h[0] > min(span / 4, 0.05)]
        within = [h for h in older if now - h[0] <= span * 1.25]
        base = within[0] if within else older[-1] if older else self.hist[0]
        why = progressed(base[1], self._sum(), now - base[0], self.cpu)
        added = now - self.t0 - self.timeout - waited
        if why is None or added >= self.cap:
            self.added = added
            _say(f"{self.what or 'a wait'}: past its {self.timeout:g} s bound " +
                 (f"+ the {self.cap:g} s cap" if why else f"with no progress in the last {now - base[0]:.1f} s"))
            return True
        _say(f"{self.what or 'a wait'}: past its {self.timeout:g} s bound but still progressing ({why} in "
             f"{now - base[0]:.1f} s): waiting (+{added:.0f} s)")
        self.end = now + self.window
        self.added = added
        return False


# --- self-test -----------------------------------------------------------------------------------------------------
READER = ("import sys, time\nf = open(sys.argv[1], 'rb', buffering=0)\nfor _ in range(int(sys.argv[2])):\n"
          "    f.seek(0)\n    while f.read(1 << 20): pass\n    time.sleep(0.3)\n")
# the plant writes through the cache (no fsync): the case is that write bytes count as progress, which the process's
# I/O counters show at the write call; an fsync made it wait on the disk, and under two soaks' writes one fsync starved
# a whole 3 s window (flakes.jsonl: a plant measures the mechanism, not the machine)
WRITER = ("import os, sys, time\nb = os.urandom(1 << 20)\nfor _ in range(int(sys.argv[2])):\n"
          "    with open(sys.argv[1], 'wb') as f:\n        for _ in range(4): f.write(b)\n"
          "        f.flush()\n    time.sleep(0.3)\n")
SPINNER = "import sys, time\nt = time.monotonic()\nwhile time.monotonic() - t < float(sys.argv[1]): pass\n"
SLEEPER = "import time\ntime.sleep(60)\n"
# a child that only faults pages in: it maps a file that is in no cache and touches one byte a MiB, 0.2 s
# apart (each a hard fault: paging I/O, which its I/O counters do not count; ~0 CPU)
FAULTER = ("import mmap, sys, time\nf = open(sys.argv[1], 'rb')\nm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)\n"
           "s = 0\nfor off in range(0, len(m), 1 << 20):\n    s += m[off]\n    time.sleep(0.2)\n")


def uncached_file(path, mib: int) -> None:
    """A file of `mib` MiB whose pages are in no cache: written unbuffered (Windows) or dropped after (Linux)."""
    if sys.platform == "win32":
        _k32.CreateFileW.restype = wintypes.HANDLE
        _k32.CreateFileW.argtypes = [ctypes.c_wchar_p, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD,
                                     wintypes.DWORD, wintypes.HANDLE]
        _k32.VirtualAlloc.restype = ctypes.c_void_p
        _k32.VirtualAlloc.argtypes = [ctypes.c_void_p, ctypes.c_size_t, wintypes.DWORD, wintypes.DWORD]
        _k32.VirtualFree.argtypes = [ctypes.c_void_p, ctypes.c_size_t, wintypes.DWORD]
        _k32.WriteFile.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p, ctypes.c_void_p]
        h = _k32.CreateFileW(str(path), 0x40000000, 0, None, 2, 0x20000000 | 0x80000000, None)   # NO_BUFFERING|THROUGH
        if not h or h == wintypes.HANDLE(-1).value:
            raise OSError(ctypes.get_last_error(), f"CreateFileW {path}")
        buf = _k32.VirtualAlloc(None, 1 << 20, 0x3000, 0x04)   # page-aligned, as unbuffered writes need
        ctypes.memset(buf, 0x5A, 1 << 20)
        n = wintypes.DWORD()
        for _ in range(mib):
            _k32.WriteFile(h, buf, 1 << 20, ctypes.byref(n), None)
        _k32.VirtualFree(buf, 0, 0x8000)
        _k32.CloseHandle(h)
        return
    with open(path, "wb") as f:
        f.write(b"\x5a" * (mib << 20))
        f.flush()
        os.fsync(f.fileno())
        os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)


# a parent that does nothing itself; its child (in a job of its own, as memcap puts the game) does the reads
PARENT = ("import subprocess, sys\nsys.path.insert(0, sys.argv[3])\nimport memcap\n"
          "p = subprocess.Popen([sys.executable, '-I', '-c', sys.argv[4], sys.argv[1], sys.argv[2]])\n"
          "cap = memcap.contain(p, 'game')\np.wait()\n")


def selftest() -> dict:
    import tempfile
    from pathlib import Path
    py = getattr(sys, "_base_executable", sys.executable)   # a venv's python.exe is a launcher (a child does the work)
    tools = str(Path(__file__).resolve().parent)
    cases = []

    def case(name, ok, detail=""):
        cases.append({"case": name, "ok": bool(ok), "detail": detail})
        print(f"{'PASS' if ok else 'FAIL'}  {name}: {detail}", flush=True)

    with tempfile.TemporaryDirectory(prefix="childwait-") as tmp:
        blob = Path(tmp) / "blob.bin"
        blob.write_bytes(os.urandom(32 << 20))
        out = Path(tmp) / "out.bin"
        W = 1.0   # windows of a second, so the cases take seconds
        # bounds of 3 s, the children working well past them: an interpreter starting under load took over 0.5 s to
        # make its first read (run_selftest's twin case, 0.5 s, failed so in a loaded run)
        B = 3.0
        # the cases where a child must be WAITED FOR judge progress over 3 s windows: in 5 checklists under
        # load (12-08..12-11) one of them went red with 1 s windows (the page-faulting child, then the grandchild's
        # reads), each child starved past one window, green alone each time; the cases where a child must be KILLED
        # keep 1 s (a starved child only makes them slower to pass, never wrong)
        WP = 3.0

        def timed(fn):
            t = time.monotonic()
            try:
                r = fn()
                return r, None, time.monotonic() - t
            except subprocess.TimeoutExpired as e:
                return None, e, time.monotonic() - t

        # 1. a reader past its bound is waited for (the starved disc hash)
        r, e, s = timed(lambda: run([py, "-I", "-c", READER, str(blob), "30"], timeout=B, window=WP))
        case("a reader past its bound is waited for", e is None and r.returncode == 0, f"{s:.1f} s")
        # 2. a writer (the card drain: write bytes count, not only reads)
        r, e, s = timed(lambda: run([py, "-I", "-c", WRITER, str(out), "25"], timeout=B, window=WP))
        case("a writer past its bound is waited for", e is None and r.returncode == 0, f"{s:.1f} s")
        # 3. CPU counts, unless cpu=False
        r, e, s = timed(lambda: run([py, "-I", "-c", SPINNER, "8"], timeout=B, window=WP))
        case("a computing child past its bound is waited for", e is None and r.returncode == 0, f"{s:.1f} s")
        r, e, s = timed(lambda: run([py, "-I", "-c", SPINNER, "12"], timeout=B, window=W, cpu=False))
        case("with cpu=False, a spinning child is killed at its bound (+ one window at most)", e is not None and s < B + 2.5,
             f"{s:.1f} s")
        # 4. a silent hang is killed at its bound, as before: no window added (a 2 s bound, a 1 s window: the judged
        # span is the bound's last second, after the interpreter's start-up reads)
        r, e, s = timed(lambda: run([py, "-I", "-c", SLEEPER], timeout=2.0, window=W))
        # wall: 2 s bound, 60 s sleeper: killed at 2.0-2.5 s measured; 10 s is 4x, a slow start can't reach it
        case("a silent hang is killed at its bound", e is not None and s < 10, f"{s:.1f} s")
        # 5. a busy hang is stopped at the cap
        r, e, s = timed(lambda: run([py, "-I", "-c", SPINNER, "60"], timeout=0.5, window=W, cap=2.0))
        case("a busy hang is killed at the cap", e is not None and s < 10, f"{s:.1f} s")
        # 6. the work in a grandchild in a nested job (run.py's game under memcap) counts for the outer wait
        r, e, s = timed(lambda: run([py, "-I", "-c", PARENT, str(blob), "30", tools, READER], timeout=B, window=WP))
        case("a grandchild's reads (in memcap's nested job) count", e is None and r.returncode == 0, f"{s:.1f} s")
        # its control: the parent's own counters (no job) don't see them (a venv launcher, run.py's game: the same)
        p = subprocess.Popen([py, "-I", "-c", PARENT, str(blob), "12", tools, READER])
        own = Watch(p, make_job=False)
        a = own.sample()
        p.wait()
        b = own.sample()
        moved = (b[0] - a[0]) if a and b else None
        case("control: the parent's own counters miss the grandchild's reads", moved is not None and moved < 8 << 20,
             f"{(moved or 0) / 2**20:.1f} MiB by the parent itself (the grandchild read 384 MiB)")
        # 7. output and return code as subprocess.run
        r = run([py, "-I", "-c", "import sys; print(sys.stdin.read().upper()); sys.exit(3)"], input="abc",
                capture_output=True, text=True, timeout=60)
        case("run: input, output and return code as subprocess.run", r.returncode == 3 and r.stdout.strip() == "ABC",
             repr(r.stdout))
        # 8. wait() on a popen, and Deadline in a polling loop
        p = popen([py, "-I", "-c", READER, str(blob), "30"])
        r, e, s = timed(lambda: wait(p, B, window=WP))
        case("wait: a reader past its bound is waited for", e is None and r == 0, f"{s:.1f} s, added {added(p):.1f}")
        p = popen([py, "-I", "-c", SLEEPER])
        r, e, s = timed(lambda: wait(p, 2.0, window=W))
        p.kill()
        p.wait()
        # wall: as case 4
        case("wait: a silent hang raises TimeoutExpired at its bound", e is not None and s < 10, f"{s:.1f} s")
        p = popen([py, "-I", "-c", READER, str(blob), "30"])
        dl = Deadline(B, [p], window=WP)
        while p.poll() is None and not dl.expired():
            time.sleep(0.05)
        case("Deadline: a reader past its bound keeps the loop going", p.poll() == 0, f"added {dl.added:.1f} s")
        p = popen([py, "-I", "-c", SLEEPER])
        t = time.monotonic()
        dl = Deadline(2.0, [p], window=W)
        while p.poll() is None and not dl.expired():
            time.sleep(0.05)
        s = time.monotonic() - t
        p.kill()
        p.wait()
        # wall: as case 4
        case("Deadline: a silent hang expires at its bound", p.returncode != 0 and s < 10, f"{s:.1f} s")
        # 9: a child that only faults pages in (no I/O counted, ~0 CPU) is waited for, with cpu=False as
        # for the game; its control: the same child with faults not counted is killed at its bound
        global MIN_FAULTS_PS
        mapped = Path(tmp) / "mapped.bin"
        uncached_file(mapped, 48)   # 48 touches, 0.2 s apart: ~10 s
        # (judged over WP windows)
        r, e, s = timed(lambda: run([py, "-I", "-c", FAULTER, str(mapped)], timeout=B, window=WP, cpu=False))
        case("a child faulting pages in (paging I/O, no CPU) is waited for", e is None and r.returncode == 0, f"{s:.1f} s")
        uncached_file(mapped, 48)   # cached by the first run: written again, in no cache
        keep, MIN_FAULTS_PS = MIN_FAULTS_PS, float("inf")
        try:
            r, e, s = timed(lambda: run([py, "-I", "-c", FAULTER, str(mapped)], timeout=B, window=W, cpu=False))
        finally:
            MIN_FAULTS_PS = keep
        # wall: as case 4
        case("control: faults not counted, the same child is killed at its bound", e is not None and s < 10, f"{s:.1f} s")
        # 10: a child waiting at a held machine slot (tools/slots.py, a private one-slot dir) past its
        # bound is waited for, and its bound counts from the slot; the control (WAITMARK_OFF=1: the wait unmarked, as
        # before) is killed at its bound as a silent hang. The holder keeps the slot HOLD_S, the waiter's bound is B
        sdir = Path(tmp) / "slots-home"
        senv = {k: v for k, v in os.environ.items() if k not in ("DKIT_SLOT_ADMIT", "DKIT_SLOT_HELD")}
        # the wait mark is the shared DKIT_SLOT_WAITMARK hook since tools/slots.py became the shared copy again: every
        # real slot-taker gets it from tools/repo.py; these planted children import slots alone, so it is set here
        senv.update({"LOCALAPPDATA": str(sdir), "DKIT_ROOM": "0", "DKIT_SLOTS": "1", "DKIT_SLOT_WAITMARK": "waitmark:Mark"})
        hold_s = 8.0
        holder_src = (f"import sys, time\nsys.path.insert(0, {tools!r})\nimport slots\nwith slots.slot():\n"
                      f"    open(sys.argv[1], 'w').close()\n    time.sleep({hold_s})\n")
        waiter_src = f"import sys\nsys.path.insert(0, {tools!r})\nimport slots\nwith slots.slot():\n    print('granted')\n"
        wm = waitmark.selftest()
        case("waitmark: overlapping and dead waiters, a live one waits now", wm["ok"], str(wm["cases"]))
        for control in (False, True):
            ready = Path(tmp) / f"held-{int(control)}"
            holder = subprocess.Popen([py, "-I", "-c", holder_src, str(ready)], env=senv)
            t = time.monotonic()
            while not ready.exists() and time.monotonic() - t < 60:   # wall: the holder's start; a broken one fails below
                time.sleep(0.05)
            wenv = {**senv, **({"WAITMARK_OFF": "1"} if control else {})}
            r, e, s = timed(lambda: run([py, "-I", "-c", waiter_src], timeout=B, window=W, capture_output=True, text=True,
                                        env=wenv))
            holder.wait()
            if not control:
                case("a child waiting at a held slot past its bound is waited for (the wait not counted)",
                     ready.exists() and e is None and r.returncode == 0 and "granted" in r.stdout, f"{s:.1f} s")
            else:
                # wall: as case 4 (the holder keeps it 8 s; killed near the 3 s bound)
                case("control: the wait unmarked, the same child is killed at its bound", e is not None and s < hold_s,
                     f"{s:.1f} s")
    return {"ok":all(c["ok"] for c in cases), "cases": cases, "passed": sum(c["ok"] for c in cases),
            "total": len(cases)}


if __name__ == "__main__":
    import json
    if "--selftest" not in sys.argv:
        print(__doc__)
        sys.exit(2)
    res = selftest()
    print(f"childwait selftest: {res['passed']}/{res['total']} {'OK' if res['ok'] else 'FAIL'}")
    if "--json" in sys.argv:
        from pathlib import Path
        Path(sys.argv[sys.argv.index("--json") + 1]).write_text(json.dumps(res, indent=1), encoding="utf-8")
    sys.exit(0 if res["ok"] else 1)
