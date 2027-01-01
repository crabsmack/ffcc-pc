"""Build ffcc.exe: the game's units on Aurora, the port's own code, one link.

    python -I tools/port/build.py [--worker NAME] [--release | --config debug|release] [--clean | --touch PATH]
           [--jobs N] [--json OUT]

--release: -O2 -g -gcodeview -fno-strict-aliasing -fwrapv in place of the debug flags
below, everything else the same, in its own dir <artifacts>/port/<worker>-release/ (run.py
--worker <worker>-release runs it); build.json records "config" and "opt_flags".

Everything lives under <artifacts>/port/<worker>/ (default worker: this checkout's,
repo.checkout_worker(), "dev-<6 hex>"):
  src-overlay/   the 38 excluded files from the pin, patched (tools/port/overlay.py); game/ itself
                 compiles in place, so diagnostics name tracked files
  port/          a junction to the repo's port/ (an excluded file's `../../port/dm/...` resolves)
  fallback/      the decomp SDK headers Aurora doesn't have (game/include/dolphin minus Aurora's)
  build/         build.ninja, response files, objects, per-unit logs (obj/<unit>.obj + .log)
  bin/           ffcc.exe, ffcc.pdb, ffcc.map, Aurora's DLLs; ffcc-skeleton.exe (below)
  logs/          one log per stage (aurora, ninja, link, ...); result.json = the last --json

Stages, each timed and printed: toolchain (tools/toolchain.py), Aurora (tools/aurora/build.py
--json: include dirs, defines, flags, libraries, DLLs; nothing else of Aurora is read), mGBA
(tools/p3/mgba.py --json: the static core-only library at the [mgba] pin, content-keyed and
shared; its include dirs and defines go only to GBA_PORT = port/gba/core.cpp, its library and
ws2_32/shlwapi to both links; build.json "mgba": {commit, key, lib, cached, linked_objects,
gpl_objects (members the link map names whose source is GPL or unclassified: must be empty, else
ok is false), licences, notices}; providers gains "mgba", the externals port/ resolves from it), compat
(tools/port/gen_compat.py --check), overlay, fallback headers, build.ninja, ninja (-j <= 12),
link, analysis.

Compile: clang++ `--target=x86_64-pc-windows-msvc -std=gnu++20 -fms-extensions -fsigned-char
-Werror=return-type -Wno-register` + Aurora's cxxflags (its -O level dropped) and defines + W4's
debug flags (`-O1 -g -gcodeview -fno-optimize-sibling-calls`) + the decomp's USA defines
(VERSION_GCCE01, BUILD_VERSION=0, NDEBUG=1) and AVOID_UB=1; C units `-std=gnu11`. Game units force-include
port/compat/ffcc_compat.h; the include path is port/compat/include, Aurora's include dirs, the
fallback headers, game/include, game/ (`#include "src/x.inc"`), the overlay's include/ and root
(the excluded files); the decomp's
own include/dolphin is never on it (mixing header sets renames 29 functions). MSL units get
only the intrinsics. Units: tools/port/units.toml (275 game units in link order + the MSL/Runtime
units + the `sdk` units: the decomp SDK C files the port runs, the AX, compiled as C with the
game's include path and compat header, their cast warnings counted with the game's; JSON sdk_units,
sdk_failed). Each compile runs through tools/port/cc.py, which keeps its diagnostics and never fails:
a failing unit is reported in units.failed and the link runs over what compiled. Ninja depfiles
make one changed .cpp a recompile + relink. `linux`: each game unit again with -fsyntax-only
--target=x86_64-linux-gnu, counted only (no Linux sysroot here, so it measures what
parses against the host's MSVC headers in LP64 mode).

Link: clang++ -fuse-ld=lld (lld-link of the pinned toolchain) with /BASE:0x84000000 /DYNAMICBASE:NO (
netplay needs the image at one base on every PC), /DEBUG, a PDB,
a map, /errorlimit:0, never /FORCE. Analysis (llvm-nm of every object and Aurora library, cached by
path + size + mtime): each external a game object references is classified by provider: game,
msl, stub (port/sdk/stubs.cpp), port_sdk (the rest of port/), aurora (the Aurora key's libraries),
crt (resolved by the link from the MSVC/Windows SDK default libraries); unresolved and duplicate
names come from lld-link itself. forbidden = any linked input outside the overlay, port/, the
Aurora key dir, the toolchain and the MSVC/Windows SDK dirs. stubs.listed = the table in
port/sdk/stubs.cpp, stubs.linked = those some other object references. gxwgfifo_refs = game objects
referencing GXWGFifo (port/compat makes it an undefined extern so the writes show up in nm).
layout: types and asserts from tools/port/gen_layout_gate.py --json, failed = diagnostics carrying
GC_LAYOUT: across every game unit (12 include port/dm/gate/<unit>.inc) and port/dm/layout_gate.cpp
(compiled into the exe with the game's flags; game units use -ferror-limit=0). warnings: unique sites (file, line,
column) of -Wpointer-to-int-cast / -Wvoid-pointer-to-int-cast (ptr_to_int) and -Wint-to-pointer-cast /
-Wint-to-void-pointer-cast (int_to_ptr) over the game units that compiled.

netplay: tools/p6/netlibs.py --json (recomp-net + rbengine at their pins, static, content-
keyed, shared); their include dirs go only to port/p6/net.cpp (NET_PORT), their libraries and system
libraries to both links. build.json "features": ["netplay"] and "netplay": {"linked_objects",
"by_lib", "gpl_objects" (members the link map names that netlibs.py doesn't know or whose source names
the GPL: must be empty, else ok is false), "key", "libs", "pins", "notices"}. The facade runs only with
FFCC_NET set (port/p6/net.h).

ffcc-skeleton.exe: port/ alone with a stand-in game main (port/skeleton_game.cpp) that only runs
frames: the MEM1/disc/Aurora/status path testable before the game links (W7's ASLR boots, W8's
runner). Reported as `skeleton`.

`--json OUT`: {"ok", "exe", "pdb", "map", "kind": "clean"|"incremental"|"noop", "seconds",
"aurora": {"commit", "patches", "cached", "seconds", "clean_seconds"}, "units": {"total",
"compiled", "failed"}, "msl_units", "linux": {"total", "compiled"}, "warnings": {"ptr_to_int",
"int_to_ptr"}, "layout": {"types", "asserts", "failed"}, "link": {"ok", "unresolved", "duplicates",
"providers", "forbidden"}, "stubs": {"listed", "linked"}, "gxwgfifo_refs", "port": {"total",
"compiled", "failed"}, "skeleton", "stages": {name: seconds}, "failing": path of
units-failing.json}, "identity": {"inputs", "exes": {name: {"sha1", "canonical"}}} (tools/build_ids.py: the
exe keyed by what it was built from, null if the build failed). ok = every unit and port file compiled and the exe
linked.
"""
from __future__ import annotations

import argparse
import filecmp
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import tomllib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/
sys.path.insert(0, str(Path(__file__).resolve().parent))       # tools/port/
import build_ids  # noqa: E402
import overlay  # noqa: E402
import prune  # noqa: E402
import repo  # noqa: E402
import toolchain  # noqa: E402
import winres  # noqa: E402  (tools/port/winres.py)

sys.path.append(str(Path(__file__).resolve().parents[1] / "p8"))
import secp256k1  # noqa: E402  (tools/p8/secp256k1.py: the open game list's library at its pin)

ROOT = repo.ROOT
PORT = ROOT / "port"
COMPAT = PORT / "compat"
UNITS = Path(__file__).resolve().parent / "units.toml"
CC_WRAP = Path(__file__).resolve().parent / "cc.py"
VERSION = 1            # bump when build.ninja's shape changes (forces a regenerate)
MAX_JOBS = 12
BASE = "0x84000000"
EXE_NAME = "ffcc"

BASE_FLAGS = ["--target=x86_64-pc-windows-msvc", "-fms-extensions", "-fsigned-char", "-Werror=return-type",
              "-Wno-register", "-fno-color-diagnostics", "-fdiagnostics-absolute-paths"]
DEBUG_FLAGS = ["-O1", "-g", "-gcodeview", "-fno-optimize-sibling-calls"]
# a release -O2 build, PDB kept: the same flags otherwise. -fno-strict-aliasing and
# -fwrapv are this target's defaults already (the driver passes -relaxed-aliasing and -fwrapv for
# x86_64-pc-windows-msvc, clang 23.1.5, measured with -###); stated so -O2 can never start
# exploiting type punning or signed overflow in the GC code
RELEASE_FLAGS = ["-O2", "-g", "-gcodeview", "-fno-strict-aliasing", "-fwrapv"]
CONFIG_FLAGS = {"debug": DEBUG_FLAGS, "release": RELEASE_FLAGS}
# the decomp is built with MWCC -fp_contract on (configure.py cflags_base): a*b+c fused to fmadds,
# one rounding; x64 FMA3 (vfmadd*ss, needs a Haswell/Zen or later CPU) rounds the same way, so
# the game units contract too (dungeon equal 2,731 -> 4,337, no scenario lost a row)
# every local starts as 0: the game reads some it never wrote (the weapon trail's splines, pppYmTracer.cpp), and
# what the stack held differed between the Windows and the Linux build, an online desync
GAME_FP = ["-mfma", "-ffp-contract=on", "-ftrivial-auto-var-init=zero"]
# the decomp's SDK matrix units (configure.py's mtx library): -mfma for psmath.h's explicit fused models of the
# PS asm, but their plain C is NOT contracted. configure.py drops
# -fp_contract for the library (cflags_fmadd: `-fp fmadd`, mtx.c `-fp hardware`), and MWCC contracts only
# under -fp_contract on: the DOL's C_MTXLookAt, C_MTX44Inverse, C_VECReflect, C_QUAT* round every product and
# sum (fmuls, fadds; the only fused ops in mtx/*.s are the PS asm's). `-fp fmadd` was first read as
# contraction: the camera's view matrix (C_MTXLookAt) came out an ulp off, and on tas_water a miasma
# particle entered the chalice's circle a frame late. tools/port/fma_scan.py (the checklist) compares every
# function's fused ops with the DOL's, so a unit in the wrong mode fails there.
SDK_FP_PREFIX = "src/mtx/"
NOFMA_UNITS = {"src/mtx/mtx.c", "src/mtx/mtxvec.c", "src/mtx/mtx44.c", "src/mtx/mtx44vec.c", "src/mtx/vec.c",
               "src/mtx/quat.c"}
NOFMA_FP = ["-mfma", "-ffp-contract=off", "-ftrivial-auto-var-init=zero"]
# MSL's fdlibm (configure.py's runtime flags keep -fp_contract on): the DOL fuses its polynomials
# (__kernel_sin 9, __kernel_cos 9, atan 13, __ieee754_pow 20, ...: fma_scan.py); before this fix the port built
# MSL without -mfma, so every one rounded twice (the class)
MSL_FP = ["-mfma", "-ffp-contract=on", "-ftrivial-auto-var-init=zero"]   # = GAME_FP (a literal: tools/linux/inwsl.py reads these lines)
# AVOID_UB: the port's guards against the game's undefined behaviour, on
# (today the bounds checks at the GBA-fed indices of src/gbaque.cpp; the decomp's own build never
# defines it, so tools/decomp/gate.py's byte-identical USA build is unaffected)
DECOMP_DEFINES = ["VERSION_GCCE01", "BUILD_VERSION=0", "NDEBUG=1", "AVOID_UB=1"]
CAST_WARNINGS = {"-Wpointer-to-int-cast": "ptr_to_int", "-Wvoid-pointer-to-int-cast": "ptr_to_int",
                 "-Wint-to-pointer-cast": "int_to_ptr", "-Wint-to-void-pointer-cast": "int_to_ptr"}
WARN_FLAGS = list(CAST_WARNINGS)
PORT_SKIP = {"port/skeleton_game.cpp"}
# port files compiled with the game's flags: the stub file (the decomp's ax/axfx/axart headers) and
# W7's layout gate (it includes the game's headers)
GAME_FLAG_PORT = {"port/sdk/stubs.cpp", "port/audio/dsp.cpp", "port/dm/layout_gate.cpp", "port/runtime/game_rows.cpp",
                  "port/runtime/game_heap.cpp", "port/runtime/game_link.cpp", "port/p5/poses.cpp",
                  "port/runtime/game_hud.cpp", "port/p5/frame_rate_game.cpp", "port/p7/plugins_game.cpp",
                  "port/p7/seats_link.cpp", "port/p6/saves_game.cpp", "port/p7/npc_game.cpp",
                  "port/p5/camera.cpp", "port/p7/mog_game.cpp",
                  "port/p5/audio_listener.cpp",   # the per-seat listener (CSound's formula, RedSound's voices)
                  "port/p5/drawonly_game.cpp",   # P-W1: the draw-only fields, by the game's layout
                  "port/p5/photo_game.cpp",   # photo mode's read of the game's camera
                  "port/p5/ffwd_game.cpp",   # the fast-forward key's planted control (the game's RNG)
                  "port/hud/buttons_game.cpp",   # the button pictures, by the game's own rectangle
                  "port/achievements/ra_view.cpp"}   # RetroAchievements' view of the game's globals
# port files that read the game's globals: in ffcc.exe only, never in the skeleton (W12's trace rows;
# the game_link.cpp, the JoyBus observer; the render-only pose pass; the game_hud.cpp, the
# overlays' and C1's reads)
SKELETON_SKIP = {"port/dm/layout_gate.cpp", "port/runtime/game_rows.cpp", "port/runtime/game_heap.cpp",
                 "port/runtime/game_link.cpp", "port/p5/poses.cpp", "port/runtime/game_hud.cpp",
                 "port/p5/frame_rate_game.cpp", "port/p7/plugins_game.cpp", "port/p7/seats_link.cpp",
                 "port/p6/saves_game.cpp", "port/p7/npc_game.cpp", "port/p5/camera.cpp", "port/p7/mog_game.cpp",
                 "port/p5/audio_listener.cpp", "port/p5/drawonly_game.cpp", "port/p5/photo_game.cpp",
                 "port/p5/ffwd_game.cpp", "port/hud/buttons_game.cpp", "port/hud/buttons.cpp", "port/achievements/ra_view.cpp"}
# RetroAchievements in casual mode: rcheevos v12.5.0's
# rc_client, vendored unmodified in external/rcheevos (MIT; its README names the tarball and its SHA-256), built
# as C with its own flags (RC_FLAGS: its warnings off, nothing of the port's), in both links; the port files
# that include its headers (ACH_PORT) get its include dirs and stb_image's (external/stb); WinHTTP on Windows
# (the client's HTTPS, port/achievements/http.cpp; libcurl by dlopen on Linux)
RC_UNITS = ["external/rcheevos/src/rapi/rc_api_common.c", "external/rcheevos/src/rapi/rc_api_editor.c",
            "external/rcheevos/src/rapi/rc_api_info.c", "external/rcheevos/src/rapi/rc_api_runtime.c",
            "external/rcheevos/src/rapi/rc_api_user.c", "external/rcheevos/src/rc_client.c",
            "external/rcheevos/src/rc_client_external.c", "external/rcheevos/src/rc_compat.c",
            "external/rcheevos/src/rc_util.c", "external/rcheevos/src/rc_version.c",
            "external/rcheevos/src/rcheevos/alloc.c", "external/rcheevos/src/rcheevos/condition.c",
            "external/rcheevos/src/rcheevos/condset.c", "external/rcheevos/src/rcheevos/consoleinfo.c",
            "external/rcheevos/src/rcheevos/format.c", "external/rcheevos/src/rcheevos/lboard.c",
            "external/rcheevos/src/rcheevos/memref.c", "external/rcheevos/src/rcheevos/operand.c",
            "external/rcheevos/src/rcheevos/rc_validate.c", "external/rcheevos/src/rcheevos/richpresence.c",
            "external/rcheevos/src/rcheevos/runtime.c", "external/rcheevos/src/rcheevos/runtime_progress.c",
            "external/rcheevos/src/rcheevos/trigger.c", "external/rcheevos/src/rcheevos/value.c",
            "external/rcheevos/src/rhash/md5.c"]
RC_INCLUDES = ["external/rcheevos/include", "external/rcheevos/src", "external/stb"]
RC_FLAGS = ["-w"]
ACH_PORT = {"port/achievements/achievements.cpp", "port/achievements/ach_port.cpp"}
ACH_SYSTEM_LIBS = ["winhttp"]
# the open game list's libsecp256k1 (config/pins.toml [secp256k1]; tools/p8/secp256k1.py fetches, checks and unpacks it
# and names its units and defines), compiled as C with its own flags; SECP_PORT is the one port file with its headers
SECP_PORT = {"port/online/relay_crypto.cpp"}
SECP_GEN = "secp256k1/"
GAME = ROOT / "game"   # port files compiled with the game's flags (fallback SDK headers)
# port files that include mGBA (the embedded GBA cores), compiled with its include dirs and defines
# (its defines rename mGBA's GBAReset, so never the SDK's side); port/gba/*.c are C (mgba_glue.c:
# mGBA's C-only inline header). Both they and port/sdk/gba.cpp (the SDK's GBA calls) include Aurora's
# dolphin/gba.h, whose `#include <types.h>` needs Aurora's include/dolphin last on the path.
GBA_PORT = {"port/gba/core.cpp", "port/gba/mgba_glue.c"}
GBA_SDK = {"port/sdk/gba.cpp"}
# P6: the netplay facade, the one port file that includes recomp-net's and rbengine's headers
# (tools/p6/netlibs.py: and the launcher's room, port/online/room.cpp, for recomp_net/host_relay.h);
# both libraries and their system libraries go to ffcc.exe's link ("features":
# ["netplay"]); the facade does nothing unless FFCC_NET is set
NET_PORT = {"port/p6/net.cpp", "port/online/room.cpp"}
FEATURES = ["netplay"]
# P4 (A2(c)): the native GBA's C: the wasm2c runtime part (port/gba/native/wasm_rt_min.c) and the
# programs translated by tools/p4/gba_build.py (in <artifacts>, virtual paths under port/gba/native/gen/),
# with WABT's wasm-rt.h and the runtime's configuration; generated code at -O2 and without warnings
NATIVE_GEN = "port/gba/native/gen/"
NATIVE_C = {"port/gba/native/wasm_rt_min.c"}
NATIVE_PROGRAMS = ["cli", "mgr"]
W2C_DEFINES = ["WASM_RT_USE_MMAP=0", "WASM_RT_MEMCHECK_GUARD_PAGES=0", "WASM_RT_MEMCHECK_BOUNDS_CHECK=1",
               "WASM_RT_NONCONFORMING_UNCHECKED_STACK_EXHAUSTION=1", "WASM_RT_USE_SEGUE=0",
               "WASM_RT_SKIP_SIGNAL_RECOVERY=1"]


def gba_native_build(worker: str) -> dict:
    """The native GBA programs (tools/p4/gba_build.py: wasm32 -> wasm2c; needs the disc's GBA images
    once, cached in <artifacts>/disc/gba/) and WABT's runtime header."""
    sys.path.insert(0, str(ROOT / "tools" / "p4"))
    import gba_build
    import wabt
    out = {"programs": {}, "wabt": wabt.ensure(), "assets": {"from_disc": True, "files": 0}}
    for prog in NATIVE_PROGRAMS:
        r = gba_build.build(prog, worker)
        if not r.get("ok"):
            raise SystemExit(f"tools/p4/gba_build.py --program {prog}: failed ({r.get('failed') or r.get('link_error') or r.get('error')})")
        # the pointer-width class of warnings: each listed with why it is harmless
        # (gba_build.POINTER_WIDTH_WHY); one without a reason counts as unlisted
        pw = [{"site": s.split(": ", 1)[0], "why": gba_build.POINTER_WIDTH_WHY.get(s.split(": ", 1)[0], "")}
              for s in r.get("pointer_width_warnings", [])]
        out["programs"][prog] = {"objects": r.get("units"), "ptr_warnings": pw, "unlisted": sum(1 for x in pw if not x["why"]),
                                 **{k: r.get(k) for k in ("gen", "wasm_bytes", "data_end", "warnings")}}
        out["assets"]["files"] += sum(1 for _ in r.get("assets", {}))
    return out


def say(msg: str) -> None:
    print(msg, flush=True)


# --- small helpers --------------------------------------------------------------------------------
def nesc(p) -> str:
    """A path for a ninja build line."""
    return str(p).replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


def q(a: str) -> str:
    """One argument, quoted for a Windows-style response file / command line."""
    return subprocess.list2cmdline([str(a)])


def rq(a) -> str:
    """One argument for a clang response file (GNU quoting, also on Windows)."""
    return '"' + str(a).replace("\\", "\\\\").replace('"', '\\"') + '"'


def flat(rel: str) -> str:
    return rel.replace("/", "__").replace("\\", "__")


def norm(p) -> str:
    return os.path.normcase(os.path.realpath(str(p)))


def load_units() -> dict:
    with open(UNITS, "rb") as f:
        return tomllib.load(f)


def junction(link_path: Path, target: Path) -> None:
    """link_path -> target as a directory junction (no admin rights needed), made once.

    A junction left pointing at another worktree (the checker's `phase1` dir is shared by every
    worktree that runs it) is re-pointed: os.rmdir on a junction removes the link, never what it
    points to. A real directory in its place still refuses."""
    if link_path.exists() or os.path.isjunction(link_path):
        if norm(link_path) == norm(target):
            return
        if not os.path.isjunction(link_path):
            raise SystemExit(f"{link_path} exists and is not a junction to {target}")
        os.rmdir(link_path)
    link_path.parent.mkdir(parents=True, exist_ok=True)
    r = subprocess.run(["cmd", "/c", "mklink", "/J", str(link_path), str(target)], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"mklink /J {link_path} {target}: {r.stdout}{r.stderr}")


def write_if_changed(path: Path, text: str) -> bool:
    b = text.encode("utf-8")
    if path.exists() and path.read_bytes() == b:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b)
    return True


class Stages:
    def __init__(self, logdir: Path):
        self.t: dict[str, float] = {}
        self.logdir = logdir

    def run(self, name: str, fn, *a, **kw):
        t0 = time.perf_counter()
        try:
            return fn(*a, **kw)
        finally:
            self.t[name] = round(time.perf_counter() - t0, 2)
            say(f"[build] {name}: {self.t[name]:.2f} s")


# --- inputs ---------------------------------------------------------------------------------------
def aurora_build(logs: Path, jobs: int) -> dict:
    out = logs / "aurora.json"
    with open(logs / "aurora.log", "w", encoding="utf-8") as f:
        subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "aurora" / "build.py"), "--jobs", str(jobs),
                        "--json", str(out)], stdout=f, stderr=subprocess.STDOUT, cwd=ROOT)
    d = json.loads(out.read_text(encoding="utf-8")) if out.exists() else {"ok": False, "error": "no JSON"}
    if not d.get("ok"):
        raise SystemExit(f"tools/aurora/build.py failed: {d.get('error')} (see {logs / 'aurora.log'})")
    return d


def mgba_build(logs: Path, jobs: int) -> dict:
    """mGBA at the [mgba] pin (tools/p3/mgba.py: content-keyed in <artifacts>/p3/mgba/keys/, shared)."""
    out = logs / "mgba.json"
    with open(logs / "mgba.log", "w", encoding="utf-8") as f:
        subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "p3" / "mgba.py"), "--jobs", str(jobs),
                        "--json", str(out)], stdout=f, stderr=subprocess.STDOUT, cwd=ROOT)
    d = json.loads(out.read_text(encoding="utf-8")) if out.exists() else {"ok": False, "error": "no JSON"}
    if not d.get("ok"):
        raise SystemExit(f"tools/p3/mgba.py failed: {d.get('error')} (see {logs / 'mgba.log'})")
    return d


def netlibs_build(logs: Path, jobs: int) -> dict:
    """recomp-net + rbengine at their pins (tools/p6/netlibs.py: content-keyed, shared)."""
    out = logs / "netlibs.json"
    with open(logs / "netlibs.log", "w", encoding="utf-8") as f:
        subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "p6" / "netlibs.py"), "--jobs", str(jobs),
                        "--json", str(out)], stdout=f, stderr=subprocess.STDOUT, cwd=ROOT)
    d = json.loads(out.read_text(encoding="utf-8")) if out.exists() else {"ok": False, "error": "no JSON"}
    if not d.get("ok"):
        raise SystemExit(f"tools/p6/netlibs.py failed: {d.get('error') or d.get('licence_problems')} (see {logs / 'netlibs.log'})")
    return d


def netlibs_linked(mp: str | None, nl: dict) -> dict:
    """The netplay library members the link map names (`recomp_net.lib:x.obj`), each checked against
    netlibs.py's per-object record (a member it doesn't know, or one whose source names the GPL, is a
    gpl_object: R12's link map check)."""
    by_lib: dict[str, dict[str, str]] = {}
    for name, l in nl["libs"].items():
        stem = Path(l["lib"]).stem
        by_lib[stem] = {Path(m).name: o["licence"] for m, o in l["objects"].items()}
    linked: dict[str, set[str]] = {s: set() for s in by_lib}
    if mp and Path(mp).exists():
        text = Path(mp).read_text(encoding="utf-8", errors="replace")
        for stem in by_lib:
            linked[stem] = set(re.findall(rf"\s{re.escape(stem)}(?:\.lib)?:(\S+\.obj)\b", text, re.I))
    gpl = sorted(f"{s}:{n}" for s, ns in linked.items() for n in ns if by_lib[s].get(n, "unknown") != "own")
    return {"linked_objects": sum(len(v) for v in linked.values()), "by_lib": {s: sorted(v) for s, v in linked.items()},
            "gpl_objects": gpl, "key": nl["key"], "libs": nl["lib_paths"], "cached": nl.get("cached"),
            "pins": {n: {"commit": i["commit"], "licence": i["licence"]} for n, i in nl["pins"].items()},
            "notices": nl.get("notices")}


def mgba_linked(mp: str | None, mg: dict) -> dict:
    """The mGBA library members the link map names, each checked against mgba.py's licence record
    (members are basenames; where two sources share one, every candidate must be non-GPL)."""
    by_name: dict[str, set[str]] = {}
    for member, o in mg.get("objects", {}).items():
        by_name.setdefault(Path(member).name, set()).add(o["licence"])
    linked: set[str] = set()
    if mp and Path(mp).exists():
        text = Path(mp).read_text(encoding="utf-8", errors="replace")
        # lld-link's map names a library member as `mgba:member.obj` (measured)
        linked = set(re.findall(r"\smgba(?:\.lib)?:(\S+\.obj)\b", text, re.I))
    gpl = sorted(n for n in linked if "GPL" in by_name.get(n, {"unknown"}) or n not in by_name)
    return {"commit": mg["commit"], "key": mg["key"], "lib": mg["lib"], "cached": mg.get("cached"),
            "linked_objects": len(linked), "gpl_objects": gpl, "licences": mg.get("licences"),
            "notices": [{k: n[k] for k in ("name", "licence", "sha256")} for n in mg.get("notices", [])]}


def fallback_headers(dest: Path, src_inc: Path, aurora_inc: Path) -> dict:
    """The decomp SDK headers (overlay include/dolphin) whose path Aurora's include/dolphin lacks."""
    aur = {p.relative_to(aurora_inc / "dolphin").as_posix().lower()
           for p in (aurora_inc / "dolphin").rglob("*") if p.is_file()}
    want = {}
    base = src_inc / "dolphin"
    for p in base.rglob("*"):
        if p.is_file():
            rel = p.relative_to(base).as_posix()
            if rel.lower() not in aur and not (COMPAT / "include" / "dolphin" / rel).exists():   # compat replaces it
                want[rel] = p.read_bytes()
    out = dest / "dolphin"
    removed = 0
    for p in list(out.rglob("*")) if out.is_dir() else []:
        if p.is_file() and p.relative_to(out).as_posix() not in want:
            p.unlink()
            removed += 1
    written = 0
    for rel, b in want.items():
        p = out / rel
        if not p.exists() or p.read_bytes() != b:
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(b)
            written += 1
    return {"files": len(want), "written": written, "removed": removed}


def port_sources() -> list[str]:
    out = []
    for p in sorted([*PORT.rglob("*.cpp"), *(PORT / "gba").glob("*.c")]):
        rel = p.relative_to(ROOT).as_posix()
        # port/launcher/: the release front door ffcc-pc.exe, its own program built by
        # tools/port/package.py, never part of ffcc.exe; port/compat/linux/: the Linux build's platform
        # layer (tools/linux/inwsl.py)
        if rel.startswith(("port/tests/", "port/gba/native/tests/", "port/launcher/", "port/compat/linux/")) \
                or rel in PORT_SKIP:
            continue
        out.append(rel)
    return out


# --- build.ninja ----------------------------------------------------------------------------------
def flags(au: dict, tc: dict, ovl: Path, fallback: Path, config: str = "debug", mg: dict | None = None,
          nat: dict | None = None, nl: dict | None = None) -> dict[str, list[str]]:
    aflags = [f for f in au["cxxflags"] if not re.match(r"-O\d|-Os|-Oz|-DNDEBUG$|-std=", f)]
    defs = [f"-D{d}".replace(chr(92) + chr(34), chr(34)) for d in au["defines"] if d != "NDEBUG"] + [f"-D{d}" for d in DECOMP_DEFINES]
    inc = [f"-I{COMPAT / 'include'}", *[f"-I{i}" for i in au["include_dirs"]], f"-I{fallback}", f"-I{GAME / 'include'}",
           f"-I{GAME}", f"-I{ovl / 'include'}", f"-I{ovl}"]
    common = [*BASE_FLAGS, *aflags, *CONFIG_FLAGS[config], *defs, *WARN_FLAGS,
              f"-fmacro-prefix-map={ROOT}{os.sep}=", f"-fmacro-prefix-map={ovl}=game"]   # __FILE__ without this machine's folders
    # every unit the DOL holds (game, MSL, the decomp's SDK C) puts its writable data and its
    # initializers in the sections the soft reset restores and re-runs (ffcc_reset_sections.h)
    resec = ["-include", str(COMPAT / "ffcc_reset_sections.h")]
    game_tail = ["-include", str(COMPAT / "ffcc_compat.h"), *inc]
    game = ["-x", "c++", "-std=gnu++20", *common, *GAME_FP, "-ferror-limit=0", *resec, *game_tail]
    # the port files compiled with the game's flags (GAME_FLAG_PORT) are the port's: no resec, so
    # their state goes on across the soft reset
    gameport = ["-x", "c++", "-std=gnu++20", *common, *GAME_FP, "-ferror-limit=0", *game_tail]
    msl = ["-x", "c", "-std=gnu11", *common, *MSL_FP, *resec, "-include", str(COMPAT / "ffcc_intrinsics.h"), *inc]
    # the decomp's SDK C units the port runs (the PPC-side AX): C like MSL, the game's
    # include path and forced compat header (ATTRIBUTE_ALIGN after the declarator), its cast
    # warnings counted with the game's
    sdk_c = ["-x", "c", "-std=gnu11", *common, *resec, "-include", str(COMPAT / "ffcc_compat.h"), *inc]
    # the SDK units MWCC builds with fused multiply-adds (configure.py: mtx's `-fp fmadd`), SDK_FP_UNITS:
    # their plain C (C_MTXLookAt, C_QUATSlerp, ...) contracts as the game's does
    sdkfp = ["-x", "c", "-std=gnu11", *common, *GAME_FP, *resec, "-include", str(COMPAT / "ffcc_compat.h"), *inc]
    sdknofma = ["-x", "c", "-std=gnu11", *common, *NOFMA_FP, *resec, "-include", str(COMPAT / "ffcc_compat.h"), *inc]
    port = ["-x", "c++", "-std=gnu++20", *common, f"-I{PORT}", f"-I{PORT / 'sdk'}", f"-I{PORT / 'debug'}",
            f"-I{COMPAT / 'include'}", *[f"-I{i}" for i in au["include_dirs"]],
            # the disc pin main.cpp checks (config/pins.toml [disc])
            f'-DFFCC_PIN_DISC_SHA1="{repo.pins()["disc"]["sha1"]}"', f"-DFFCC_PIN_DISC_SIZE={repo.pins()['disc']['size']}ULL",
            # the GBA BIOS pin port/sdk/gba.cpp checks FFCC_GBA_BIOS against (config/pins.toml [gba_bios])
            f'-DFFCC_PIN_GBA_BIOS_SHA1="{repo.pins()["gba_bios"]["sha1"]}"']
    # recorded only: LP64 syntax check against the host's MSVC + UCRT headers (no sysroot)
    msvc, sdk = Path(tc["msvc"]["dir"]), Path(tc["windows_sdk"]["dir"])
    sv = tc["windows_sdk"]["version"]
    sysinc = [msvc / "include", sdk / "Include" / sv / "ucrt", sdk / "Include" / sv / "shared", sdk / "Include" / sv / "um"]
    lin_common = [f for f in common if not f.startswith(("--target=", "-g", "-Xclang", "--dependent-lib")) and f != "-gcodeview"
                  and f not in ("-D_DLL", "-D_MT")]
    linux = ["-x", "c++", "-std=gnu++20", "--target=x86_64-linux-gnu", "-fms-extensions", "-fms-compatibility-version=19.41",
             *lin_common, "-include", str(COMPAT / "ffcc_compat.h"), *inc, *[f"-isystem{s}" for s in sysinc]]
    # the files that include mGBA (GBA_PORT): the port's flags + mGBA's include dirs and defines
    gba_h = [f"-idirafter{Path(au['include_dirs'][0]) / 'dolphin'}"]
    gba_extra = [*[f"-I{i}" for i in (mg or {}).get("include_dirs", [])], *[f"-D{d}" for d in (mg or {}).get("defines", [])],
                 *gba_h, "-Wno-deprecated-declarations"]
    portgba = [*port, *gba_extra, "-DFFCC_GBA_BACKENDS"]   # core.cpp as the emulated backend (port/gba/backend.cpp)
    portgbac = ["-x", "c", "-std=gnu11", *port[3:], *gba_extra]
    portgbasdk = [*port, *gba_h]
    nat_inc = [f"-I{PORT / 'gba' / 'native'}"] + ([f"-I{nat['wabt']['include']}"] if nat else [])
    portnativec = ["-x", "c", "-std=gnu11", *port[3:], *nat_inc, *[f"-D{d}" for d in W2C_DEFINES], "-w", "-O2"]
    portnet = [*port, *[f"-I{i}" for i in (nl or {}).get("include_dirs", [])]]
    rc_inc = [f"-I{ROOT / d}" for d in RC_INCLUDES]
    portach = [*port, *rc_inc]
    rcheevos = ["-x", "c", "-std=gnu11", *common, *rc_inc, *RC_FLAGS]
    secp_tree = secp256k1.tree()
    secp = ["-x", "c", "-std=gnu11", *common, "-w", "-O2", f"-I{secp_tree / 'include'}", *[f"-D{d}" for d in secp256k1.DEFINES]]
    portsecp = [*port, f"-I{secp_tree / 'include'}", "-DSECP256K1_STATIC"]
    return {"secp": secp, "portsecp": portsecp, "game": game, "gameport": gameport, "msl": msl, "sdk": sdk_c, "sdkfp": sdkfp, "sdknofma": sdknofma, "port": port, "portgba": portgba,
            "portgbac": portgbac, "portgbasdk": portgbasdk, "portnativec": portnativec, "portnet": portnet,
            "portach": portach, "rcheevos": rcheevos, "linux": linux}


def write_ninja(bdir: Path, tc: dict, fl: dict, units: list[tuple[str, str, Path]], linux: list[tuple[str, Path]],
                stamp: Path) -> bool:
    """units: (kind game|msl|port, rel, source path). Returns True if build.ninja changed."""
    for k, v in fl.items():
        write_if_changed(bdir / f"{k}.rsp", "\n".join(rq(a) for a in v) + "\n")
    py = q(sys.executable)
    wrap = q(CC_WRAP)
    cxx = q(tc["llvm"]["clangxx"])
    lines = [f"# generated by tools/port/build.py v{VERSION}; do not edit", "ninja_required_version = 1.10", "",
             f"rule cc", f"  command = {py} -I {wrap} $log $dep $obj -- {cxx} @$rsp -MD -MF $dep -c $in -o $obj",
             "  deps = gcc", "  depfile = $dep", "  description = CC $in", "",
             f"rule syn", f"  command = {py} -I {wrap} $out - - -- {cxx} @$rsp -fsyntax-only $in",
             "  description = SYNTAX $in", ""]
    for kind, rel, src in units:
        o = bdir / "obj" / flat(rel)
        log, dep, obj = f"{o}.log", f"{o}.d", f"{o}.obj"
        rk = "gameport" if rel in GAME_FLAG_PORT else kind   # the stub file needs the game's SDK headers
        if rel in GBA_PORT:
            rk = "portgbac" if rel.endswith(".c") else "portgba"
        elif rel in GBA_SDK:
            rk = "portgbasdk"
        elif rel in NET_PORT:
            rk = "portnet"
        elif rel in ACH_PORT:
            rk = "portach"
        elif rel in RC_UNITS:
            rk = "rcheevos"
        elif rel in SECP_PORT:
            rk = "portsecp"
        elif rel.startswith(SECP_GEN):
            rk = "secp"
        elif rel in NATIVE_C or rel.startswith(NATIVE_GEN):
            rk = "portnativec"
        if kind == "sdk" and rel.startswith(SDK_FP_PREFIX):
            rk = "sdknofma" if rel in NOFMA_UNITS else "sdkfp"
        lines += [f"build {nesc(log)}: cc {nesc(src)} | {nesc(bdir / (rk + '.rsp'))} {nesc(stamp)}",
                  f"  log = {q(log)}", f"  dep = {q(dep)}", f"  obj = {q(obj)}", f"  rsp = {q(bdir / (rk + '.rsp'))}"]
    for rel, src in linux:
        log = bdir / "linux" / f"{flat(rel)}.log"
        lines += [f"build {nesc(log)}: syn {nesc(src)} | {nesc(bdir / 'linux.rsp')} {nesc(stamp)}",
                  f"  rsp = {q(bdir / 'linux.rsp')}"]
    (bdir / "obj").mkdir(parents=True, exist_ok=True)
    (bdir / "linux").mkdir(parents=True, exist_ok=True)
    return write_if_changed(bdir / "build.ninja", "\n".join(lines) + "\n")


def read_log(path: Path) -> tuple[int | None, str]:
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None, ""
    head, _, rest = text.partition("\n")
    try:
        return json.loads(head)["rc"], rest
    except (json.JSONDecodeError, KeyError):
        return None, text


ERR_RE = re.compile(r"^(.*?):(\d+):(\d+): (?:fatal )?error: (.*)$", re.M)
WARN_RE = re.compile(r"^(.*?):(\d+):(\d+): warning: .*\[(-W[\w-]+)(?:,[^\]]*)?\]$", re.M)


# --- nm analysis ----------------------------------------------------------------------------------
GUARD_RE = re.compile(r"^\?\$(TSS\d+|S\d+)@")


def reset_guards(nm: str, objs: list[Path], cache_path: Path, jobs: int) -> dict:
    """The soft reset's blind spot (port/compat/ffcc_reset_sections.h): a function-local static with a
    dynamic initializer keeps its guard variable (?$TSSn / ?$Sn, a local .bss symbol) outside .gbss, so
    after a reset the static would read as constructed with its storage zeroed. Lists every DOL-side
    object defining one; any is a build failure (hoist the static to file scope under TARGET_PC)."""
    try:
        cache = json.loads(cache_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        cache = {}

    def key(p: Path) -> str:
        s = p.stat()
        return f"{norm(p)}|{s.st_size}|{s.st_mtime_ns}"

    def scan(p: Path) -> list[str]:
        r = subprocess.run([nm, "-P", "--no-sort", str(p)], capture_output=True, text=True, errors="replace")
        return sorted({ln.split()[0] for ln in r.stdout.splitlines() if ln.split() and GUARD_RE.match(ln.split()[0])})

    keys = {str(p): key(p) for p in objs}
    todo = [p for p in objs if keys[str(p)] not in cache]
    if todo:
        with ThreadPoolExecutor(jobs) as ex:
            for p, res in zip(todo, ex.map(scan, todo)):
                cache[keys[str(p)]] = res
    cache = {k: v for k, v in cache.items() if k in set(keys.values())}
    cache_path.write_text(json.dumps(cache), encoding="utf-8")
    hits = [{"object": Path(p).name, "guards": cache[k]} for p, k in keys.items() if cache[k]]
    return {"objects": len(objs), "guarded_statics": hits}


class Symbols:
    """Defined / undefined external names per object or library, cached by path + size + mtime."""

    def __init__(self, nm: str, cache: Path):
        self.nm = nm
        self.cache_path = cache
        try:
            self.cache = json.loads(cache.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            self.cache = {}

    def key(self, p: Path) -> str:
        st = p.stat()
        return f"{norm(p)}|{st.st_size}|{st.st_mtime_ns}"

    def scan(self, p: Path) -> tuple[list[str], list[str]]:
        r = subprocess.run([self.nm, "-g", "-P", "--no-sort", str(p)], capture_output=True, text=True, errors="replace")
        defined, undef = set(), set()
        for ln in r.stdout.splitlines():
            parts = ln.split()
            if len(parts) < 2 or ln.endswith(":"):
                continue
            name, kind = parts[0], parts[1]
            if kind in ("U", "w", "v"):
                undef.add(name)
            elif kind not in ("?",):
                defined.add(name)
        return sorted(defined), sorted(undef - defined)

    def get(self, paths: list[Path], jobs: int) -> dict[str, tuple[set, set]]:
        keys = {str(p): self.key(p) for p in paths}
        todo = [p for p in paths if keys[str(p)] not in self.cache]
        if todo:
            with ThreadPoolExecutor(jobs) as ex:
                for p, res in zip(todo, ex.map(self.scan, todo)):
                    self.cache[keys[str(p)]] = res
        live = {keys[str(p)] for p in paths}
        self.cache = {k: v for k, v in self.cache.items() if k in live or not k.endswith(".obj")}
        self.cache_path.write_text(json.dumps(self.cache), encoding="utf-8")
        return {str(p): (set(self.cache[keys[str(p)]][0]), set(self.cache[keys[str(p)]][1])) for p in paths}


def strip_imp(n: str) -> str:
    return n[6:] if n.startswith("__imp_") else n


def stub_table(path: Path) -> list[str]:
    if not path.exists():
        return []
    t = path.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"FFCC_STUB_TABLE_BEGIN(.*?)FFCC_STUB_TABLE_END", t, re.S)
    return sorted(set(re.findall(r'STUB_ENTRY\(\s*(\w+)', m.group(1)))) if m else []


# --- link -----------------------------------------------------------------------------------------
def link(tc: dict, au: dict, objs: list[Path], out: Path, logs: Path, name: str, mg: dict | None = None,
         nl: dict | None = None, res: bytes = b"") -> dict:
    out.parent.mkdir(parents=True, exist_ok=True)
    pdb, mp = out.with_suffix(".pdb"), out.with_suffix(".map")
    rsp = logs / f"{name}.rsp"
    mlibs = ([mg["lib"]] if mg else []) + (list(nl["lib_paths"]) if nl else [])
    msys = (list(mg.get("system_libs", [])) if mg else []) + (list(nl.get("system_libs", [])) if nl else []) + ACH_SYSTEM_LIBS
    if res:   # the version details and the manifest (tools/port/winres.py)
        out.with_suffix(".res").write_bytes(res)
    args = [*map(str, objs), *([str(out.with_suffix(".res"))] if res else []), *au["libs"], *mlibs, *[f for f in au["link_flags"] if f != "-fuse-ld=lld"],
            *[f"-l{s[:-4] if s.lower().endswith('.lib') else s}" for s in dict.fromkeys(au["system_libs"] + msys)], "-ldbghelp",
            "-o", str(out), "-Xlinker", f"/BASE:{BASE}", "-Xlinker", "/DEBUG", "-Xlinker", f"/PDB:{pdb}", "-Xlinker", f"/PDBALTPATH:{pdb.name}",   # beside the exe, no folder of this machine
            # no ASLR, the image always at BASE: the game's objects in MEM1 hold 64-bit pointers
            # into the image (vtables, statics; 14 words at boot), so peers on different PCs (or two copies
            # of the package: Windows randomizes a base per image file) differed at netplay's boot digest
            "-Xlinker", "/DYNAMICBASE:NO",
            "-Xlinker", f"/MAP:{mp}", "-Xlinker", "/errorlimit:0", "-Xlinker", "/demangle:no",
            # the game's data sections (port/compat/ffcc_reset_sections.h) all writable: LLVM gives a
            # unit's .gdata read-only flags when the first global it puts there is one it proved constant
            "-Xlinker", "/SECTION:.gdata,RW", "-Xlinker", "/SECTION:.gbss,RW"]
    rsp.write_text("\n".join(rq(a) for a in args) + "\n", encoding="utf-8")
    for f in (out, pdb, mp):
        f.unlink(missing_ok=True)
    t0 = time.perf_counter()
    p = subprocess.run([tc["llvm"]["clangxx"], "--target=x86_64-pc-windows-msvc", "-fuse-ld=lld", "-g", f"@{rsp}"],
                       capture_output=True, text=True, errors="replace", env=toolchain.env(tc))
    text = p.stdout + p.stderr
    (logs / f"{name}.log").write_text(text, encoding="utf-8")
    undef = sorted(set(re.findall(r"undefined symbol: (\S+)", text)))
    dup = sorted(set(re.findall(r"duplicate symbol: (\S+)", text)))
    ok = p.returncode == 0 and out.exists()
    if ok:
        for d in au["dlls"]:
            dst = out.parent / Path(d).name
            if not dst.exists() or not filecmp.cmp(d, dst, shallow=False):   # by its bytes: a rebuilt one can have the same size
                shutil.copy2(d, dst)
    return {"ok": ok, "rc": p.returncode, "exe": str(out) if ok else None, "pdb": str(pdb) if ok else None,
            "map": str(mp) if mp.exists() else None, "unresolved": undef, "duplicates": dup,
            "seconds": round(time.perf_counter() - t0, 2), "log": str(logs / f"{name}.log")}


def map_inputs(mp: Path) -> set[str]:
    """Every input file named in lld-link's map (object or library member)."""
    out = set()
    try:
        text = mp.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return out
    for m in re.finditer(r"\s([A-Za-z]:[\\/][^\s:()]+?\.(?:obj|lib|o|a|res))", text):
        out.add(m.group(1))
    return out


# --- main -----------------------------------------------------------------------------------------
def worker_dir(worker: str, config: str = "debug") -> str:
    """The worker's dir name under <artifacts>/port/: a release build is the worker "<W>-release", so
    run.py --worker <W>-release runs it and its runs never share a dir with the debug build's."""
    return worker if config == "debug" or worker.endswith("-release") else f"{worker}-release"


def decomp_fetch() -> None:
    """The pinned decompilation in <artifacts>/decomp (tools/decomp/gate.py's fetch step): the first build clones it."""
    sys.path.insert(0, str(ROOT / "tools" / "decomp"))
    import gate
    why = gate.Gate(repo.art("decomp-logs", "fetch.log")).fetch()
    if why:
        raise SystemExit(f"decomp: {why}")


def build(a) -> dict:
    t_all = time.perf_counter()
    W = repo.art("port", worker_dir(a.worker, a.config), "x").parent
    logs, bdir, bindir = W / "logs", W / "build", W / "bin"
    logs.mkdir(parents=True, exist_ok=True)
    st = Stages(logs)
    jobs = max(1, min(a.jobs, MAX_JOBS))
    if a.clean:
        for d in (bdir, bindir, W / "src-overlay", W / "fallback"):
            shutil.rmtree(d, ignore_errors=True)
    tc = st.run("toolchain", toolchain.ensure)
    if not tc["ok"]:
        raise SystemExit(f"toolchain: {tc['problems']}")
    au = st.run("aurora", aurora_build, logs, jobs)
    mg = st.run("mgba", mgba_build, logs, jobs)
    st.run("decomp", decomp_fetch)
    nat = st.run("gba_native", gba_native_build, a.worker if a.config == "debug" else f"{a.worker}-release")
    nl = st.run("netlibs", netlibs_build, logs, jobs)
    comp =st.run("compat", lambda: subprocess.run(
        [sys.executable, "-I", str(Path(__file__).parent / "gen_compat.py"), "--check", "--aurora-include",
         au["include_dirs"][0]], capture_output=True, text=True))
    compat_ok = comp.returncode == 0
    if not compat_ok:
        say(f"[build] compat: {comp.stdout.strip()} (run tools/port/gen_compat.py)")
    ovl_dir = W / "src-overlay"
    ov = st.run("overlay", overlay.materialize, ovl_dir, only_excluded=True)
    if not ov.get("ok"):
        raise SystemExit(f"overlay: patch errors {ov.get('patch_errors')}")
    fb = st.run("fallback", fallback_headers, W / "fallback", GAME / "include", Path(au["include_dirs"][0]))
    # excluded files compile from the overlay; their relative includes of port/ (`../../port/dm/...`,
    # as game/'s files have them) resolve through a junction <worker>/port -> the repo's port/
    junction(W / "port", PORT)
    excluded = set(overlay.vendor.excluded())

    def src_of(u: str) -> Path:
        return ovl_dir / u if u in excluded else GAME / u

    if a.touch:
        rel = Path(a.touch).as_posix()
        rel = rel[len("game/"):] if rel.startswith("game/") else rel
        target = (ovl_dir / rel) if rel in excluded else ROOT / a.touch
        if not target.exists():
            raise SystemExit(f"--touch {a.touch}: no such file in the overlay or the repo")
        os.utime(target, None)
        if (ROOT / a.touch).exists():
            os.utime(ROOT / a.touch, None)

    us = load_units()
    units: list[tuple[str, str, Path]] = [("game", u, src_of(u)) for u in us["game"]]
    units += [("msl", u, src_of(u)) for u in us["msl"]]
    us.setdefault("sdk", [])
    units += [("sdk", u, src_of(u)) for u in us["sdk"]]
    units += [("port", u, ROOT / u) for u in port_sources()]
    units += [("port", u, ROOT / u) for u in sorted(NATIVE_C)]
    units += [("port", u, ROOT / u) for u in RC_UNITS]   # rcheevos: in both links
    units += [("port", SECP_GEN + u, secp256k1.tree() / u) for u in secp256k1.UNITS]   # in both links
    for prog, pr in nat["programs"].items():
        units += [("port", f"{NATIVE_GEN}{prog}.c", Path(pr["gen"]["c"])),
                  ("port", f"{NATIVE_GEN}{prog}_glue.c", Path(pr["gen"]["glue"]))]
    skel_src = PORT / "skeleton_game.cpp"
    if skel_src.exists():
        units.append(("port", "port/skeleton_game.cpp", skel_src))
    layout_src = PORT / "dm" / "layout_gate.cpp"
    fl = flags(au, tc, ovl_dir, W / "fallback", a.config, mg, nat, nl)
    # a stamp every edge depends on: the flags, the compat headers, Aurora's key (a header edit there
    # changes the key, not the files' mtimes in a way depfiles track across keys)
    sig = hashlib.sha256(json.dumps({"v": VERSION, "fl": fl, "key": au["key"], "mgba": mg["key"], "netlibs": nl["key"],
                                     "compat": sorted((p.relative_to(COMPAT).as_posix(), p.stat().st_size, p.stat().st_mtime_ns)
                                                      for p in COMPAT.rglob("*.h"))}).encode()).hexdigest()
    stamp = bdir / "config.stamp"
    write_if_changed(stamp, sig + "\n")
    st.run("ninja-gen", write_ninja, bdir, tc, fl, units, [(u, src_of(u)) for u in us["game"]], stamp)

    # a timing run on this machine asks for quiet: the compile waits (a noop build doesn't: ninja -n says)
    import presence

    def has_work() -> bool:
        r = subprocess.run([tc["ninja"]["exe"], "-C", str(bdir), "-n"], capture_output=True, text=True,
                           env=toolchain.env(tc))
        return "no work to do" not in r.stdout
    waited = presence.compile_turn(f"build.py {a.worker}", say, has_work=has_work)
    if waited:
        st.t["quiet_wait"] = round(waited, 1)
    t0 = time.perf_counter()
    with open(logs / "ninja.log", "w", encoding="utf-8") as f:
        p = subprocess.run([tc["ninja"]["exe"], "-C", str(bdir), f"-j{jobs}", "-k", "0"], stdout=f,
                           stderr=subprocess.STDOUT, env=toolchain.env(tc))
    st.t["ninja"] = round(time.perf_counter() - t0, 2)
    ninja_out = (logs / "ninja.log").read_text(encoding="utf-8", errors="replace")
    no_work = "no work to do" in ninja_out
    say(f"[build] ninja: {st.t['ninja']:.2f} s ({'no work' if no_work else 'rc ' + str(p.returncode)})")

    # --- per-unit results
    compiled: dict[str, list[str]] = {"game": [], "msl": [], "sdk": [], "port": []}
    failed: dict[str, list[str]] = {"game": [], "msl": [], "sdk": [], "port": []}
    first_err: dict[str, dict] = {}
    warn_sites = {"ptr_to_int": set(), "int_to_ptr": set()}
    objs: dict[str, Path] = {}
    for kind, rel, src in units:
        o = bdir / "obj" / flat(rel)
        rc, text = read_log(Path(f"{o}.log"))
        obj = Path(f"{o}.obj")
        if rc == 0 and obj.exists():
            compiled[kind].append(rel)
            objs[rel] = obj
            if kind in ("game", "sdk"):
                for m in WARN_RE.finditer(text):
                    cat = CAST_WARNINGS.get(m.group(4))
                    if cat:
                        warn_sites[cat].add((os.path.normcase(m.group(1)), m.group(2), m.group(3)))
        else:
            failed[kind].append(rel)
            m = ERR_RE.search(text)
            errs = ERR_RE.findall(text)
            first_err[rel] = {"kind": kind, "errors": len(errs),
                              "first": (f"{Path(m.group(1)).name}:{m.group(2)}: {m.group(4)}" if m else
                                        (text.strip().splitlines() or ["(no log)"])[-1][:300]),
                              "file": m.group(1) if m else None}
    lin_ok = sum(1 for u in us["game"] if read_log(bdir / "linux" / f"{flat(u)}.log")[0] == 0)
    layout = {"types": 0, "asserts": 0, "failed": None}
    gen = Path(__file__).parent / "gen_layout_gate.py"
    if layout_src.exists() and gen.exists():
        gj = logs / "layout-gate.json"
        subprocess.run([sys.executable, "-I", str(gen), "--json", str(gj)], capture_output=True, cwd=ROOT)
        g = json.loads(gj.read_text(encoding="utf-8")) if gj.exists() else {}
        fails, where = 0, {}
        for kind, rel, _ in units:
            if kind == "game" or rel in GAME_FLAG_PORT:
                n = sum(1 for m in ERR_RE.finditer(read_log(Path(f"{bdir / 'obj' / flat(rel)}.log"))[1])
                        if "GC_LAYOUT:" in m.group(4))
                if n:
                    fails += n
                    where[rel] = n
        gate_rc = read_log(Path(f"{bdir / 'obj' / flat('port/dm/layout_gate.cpp')}.log"))[0]
        layout = {"types": g.get("types", 0), "asserts": g.get("asserts", 0),
                  # a unit that carries gate asserts but doesn't compile can't vouch for them: unknown
                  "failed": fails if gate_rc == 0 else (fails or None), "by_unit": where,
                  "gate_compiled": gate_rc == 0}

    # --- link
    game_objs = [objs[u] for u in us["game"] if u in objs]
    msl_objs = [objs[u] for u in us["msl"] if u in objs]
    sdk_objs = [objs[u] for u in us["sdk"] if u in objs]
    port_rels = [r for k, r, _ in units if k == "port" and r != "port/skeleton_game.cpp"]
    port_objs = [objs[r] for r in port_rels if r in objs]
    exe = bindir / f"{EXE_NAME}.exe"
    link_inputs = [*game_objs, *msl_objs, *sdk_objs, *port_objs]
    res = winres.res(f"{EXE_NAME}.exe", room=winres.ROOM)
    lsig = hashlib.sha256(json.dumps([[str(p), p.stat().st_size, p.stat().st_mtime_ns] for p in link_inputs]
                                     + [au["key"], mg["key"], nl["key"], BASE, "gdata-rw", "nodynbase", hashlib.sha256(res).hexdigest()]).encode()).hexdigest()   # + the link flags
    lstamp = bdir / "link.json"
    prev = json.loads(lstamp.read_text(encoding="utf-8")) if lstamp.exists() else {}
    if prev.get("sig") == lsig and (not prev.get("ok") or exe.exists()):
        lk = prev["result"]
        relinked = False
        say("[build] link: unchanged inputs, skipped")
    else:
        lk = st.run("link", link, tc, au, link_inputs, exe, logs, "link", mg, nl, res)
        lstamp.write_text(json.dumps({"sig": lsig, "ok": lk["ok"], "result": lk}), encoding="utf-8")
        relinked = True
    skel = None
    skel_rels = [r for r in port_rels if r not in SKELETON_SKIP]
    skel_objs = [objs[r] for r in skel_rels if r in objs]
    if "port/skeleton_game.cpp" in objs and len(skel_objs) == len(skel_rels):
        sexe = bindir / f"{EXE_NAME}-skeleton.exe"
        ssig = hashlib.sha256(json.dumps([[str(p), p.stat().st_size, p.stat().st_mtime_ns]
                                          for p in [*skel_objs, objs["port/skeleton_game.cpp"], *msl_objs]]
                                         + [au["key"], mg["key"], nl["key"]]).encode()).hexdigest()
        sst = bdir / "skeleton.json"
        sprev = json.loads(sst.read_text(encoding="utf-8")) if sst.exists() else {}
        if sprev.get("sig") == ssig and sexe.exists():
            skel = sprev["result"]
        else:
            skel = st.run("link-skeleton", link, tc, au, [*skel_objs, objs["port/skeleton_game.cpp"], *msl_objs],
                          sexe, logs, "link-skeleton", mg, nl)
            sst.write_text(json.dumps({"sig": ssig, "result": skel}), encoding="utf-8")

    # --- analysis
    t0 = time.perf_counter()
    syms = Symbols(tc["llvm"]["llvm_nm"], W / "build" / "nm-cache.json")
    aur_libs = [Path(x) for x in au["libs"]]
    mg_lib = Path(mg["lib"])
    allsyms = syms.get([*game_objs, *msl_objs, *sdk_objs, *port_objs, *aur_libs, mg_lib], jobs)
    stubs_obj = objs.get("port/sdk/stubs.cpp")
    defined_by: dict[str, str] = {}
    def mark(paths, cat):
        for p in paths:
            for n in allsyms[str(p)][0]:
                defined_by.setdefault(n, cat)
    mark(game_objs, "game")
    mark(msl_objs, "msl")
    mark(sdk_objs, "sdk")
    if stubs_obj:
        mark([stubs_obj], "stub")
    mark([p for p in port_objs if p != stubs_obj], "port_sdk")
    mark(aur_libs, "aurora")
    mark([mg_lib], "mgba")
    unresolved = set(lk["unresolved"])
    providers: dict[str, int] = {}
    ext_seen: dict[str, str] = {}
    game_defined = set().union(*(allsyms[str(p)][0] for p in game_objs)) if game_objs else set()
    gxw = []
    for p in game_objs:
        d, u = allsyms[str(p)]
        if "GXWGFifo" in u:
            gxw.append(p.name)
        for n in u:
            n0 = strip_imp(n)
            if n0 in ext_seen or n in ext_seen:
                continue
            if n in unresolved or n0 in unresolved:
                cat = "unresolved"
            else:
                cat = defined_by.get(n) or defined_by.get(n0) or "crt"
            ext_seen[n0] = cat
    for cat in ext_seen.values():
        if cat != "unresolved":
            providers[cat] = providers.get(cat, 0) + 1
    # mgba: the externals port/ resolves from mGBA's library (only port/gba/core.cpp uses it;
    # the game never references mGBA). A provider category of its own so the link record shows it.
    mg_defined = allsyms[str(mg_lib)][0]
    mg_used = set()
    for p in port_objs:
        mg_used |= {strip_imp(n) for n in allsyms[str(p)][1] if strip_imp(n) in mg_defined or n in mg_defined}
    if mg_used:
        providers["mgba"] = len(mg_used)
    listed = stub_table(PORT / "sdk" / "stubs.cpp")
    referenced = set()
    for p in [*game_objs, *msl_objs, *sdk_objs, *(x for x in port_objs if x != stubs_obj)]:
        referenced |= {strip_imp(n) for n in allsyms[str(p)][1]}
    linked = sorted(n for n in listed if n in referenced)
    # forbidden inputs: anything linked from outside the allowed roots
    allowed = [norm(x) for x in (W, PORT, Path(au["dir"]), Path(mg["dir"]), Path(nl["dir"]), Path(tc["llvm"]["bin"]).parent,
                                 tc["msvc"]["dir"], tc["windows_sdk"]["dir"])]
    inputs = {str(x) for x in link_inputs} | set(au["libs"]) | {mg["lib"]} | set(nl["lib_paths"])
    if lk.get("map"):
        inputs |= map_inputs(Path(lk["map"]))
    forbidden = sorted(x for x in inputs if not any(norm(x).startswith(r) for r in allowed))
    mgrec = mgba_linked(lk.get("map"), mg)
    netrec = netlibs_linked(lk.get("map"), nl)
    reset = reset_guards(tc["llvm"]["llvm_nm"], [*game_objs, *msl_objs, *sdk_objs], W / "build" / "guard-cache.json", jobs)
    st.t["analysis"] = round(time.perf_counter() - t0, 2)
    say(f"[build] analysis: {st.t['analysis']:.2f} s")

    # --- the failing-units list for the fan-out
    failing = {"generated": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "worker": a.worker,
               "failed": len(failed["game"]) + len(failed["msl"]) + len(failed["sdk"]) + len(failed["port"]),
               "units": [{"unit": u, **first_err[u]} for k in ("game", "msl", "sdk", "port") for u in failed[k]]}
    (W / "units-failing.json").write_text(json.dumps(failing, indent=1), encoding="utf-8")

    any_work = not no_work or relinked or bool(a.touch)
    kind = "clean" if a.clean else ("incremental" if any_work else "noop")
    ok = (not failed["game"] and not failed["msl"] and not failed["sdk"] and not failed["port"] and lk["ok"] and compat_ok
          and not forbidden and not reset["guarded_statics"] and not mgrec["gpl_objects"] and not netrec["gpl_objects"])
    rec = {
        "ok": ok, "exe": lk.get("exe"), "pdb": lk.get("pdb"), "map": lk.get("map"), "kind": kind,
        "seconds": round(time.perf_counter() - t_all, 1),
        "aurora": {"commit": au["commit"], "patches": au["patches"], "cached": au.get("cached"),
                   "seconds": au.get("seconds"), "clean_seconds": au.get("clean_seconds"), "key": au["key"]},
        "mgba": mgrec,
        "features": FEATURES, "netplay": netrec,
        "gba_native": {"route": "wasm2c", "wabt": nat["wabt"]["version"], "programs": nat["programs"], "assets": nat["assets"]},
        "units": {"total": len(us["game"]), "compiled": len(compiled["game"]),
                  "failed": failed["game"] + failed["msl"] + failed["sdk"]},
        "msl_units": compiled["msl"], "msl_failed": failed["msl"],
        "sdk_units": compiled["sdk"], "sdk_failed": failed["sdk"],
        "linux": {"total": len(us["game"]), "compiled": lin_ok},
        "warnings": {k: len(v) for k, v in warn_sites.items()},
        "layout": layout,
        "link": {"ok": lk["ok"], "unresolved": lk["unresolved"], "duplicates": lk["duplicates"],
                 "providers": providers, "forbidden": forbidden, "unresolved_count": len(lk["unresolved"]),
                 "log": lk.get("log"), "seconds": lk.get("seconds")},
        "stubs": {"listed": listed, "linked": linked},
        "gxwgfifo_refs": sorted(gxw),
        "reset": reset,
        "port": {"total": len(port_rels), "compiled": len([r for r in port_rels if r in objs]), "failed": failed["port"]},
        "compat": {"ok": compat_ok, "detail": comp.stdout.strip()},
        "overlay": {k: ov.get(k) for k in ("kind", "files", "patched", "written")}, "fallback": fb,
        "skeleton": (skel or {}).get("exe"), "skeleton_link": skel and {k: skel[k] for k in ("ok", "unresolved", "duplicates")},
        "stages": st.t, "jobs": jobs, "worker": a.worker, "dir": str(W), "failing": str(W / "units-failing.json"),
        "config": a.config, "opt_flags": CONFIG_FLAGS[a.config],
    }
    return rec


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--worker", default=repo.checkout_worker())
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--clean", action="store_true", help="delete the worker's build first")
    g.add_argument("--touch", metavar="PATH", help="mark one source changed (game/src/x.cpp or port/...) and rebuild")
    ap.add_argument("--jobs", type=int, default=MAX_JOBS)
    ap.add_argument("--config", choices=sorted(CONFIG_FLAGS), default="debug",
                    help="debug (-O1, the default) or release (-O2, PDB kept; dir <worker>-release)")
    ap.add_argument("--release", dest="config", action="store_const", const="release", help="= --config release")
    ap.add_argument("--from", dest="src", metavar="WORKER",
                    help="copy WORKER's build (same config) when it is this tree's, instead of compiling (tools/gate.py: "
                         "one build per gate); a later plain build of the copy is a noop while the tree holds")
    ap.add_argument("--json", type=Path)
    a = ap.parse_args(argv)
    if a.worker.endswith("-release"):   # the release dir is always the release config (corpus.py --worker W-release)
        a.config = "release"
    prune.start_auto()   # workers whose checkout is gone, at most once a day, in the background (prune.py)
    # one build of a worker dir at a time (several test steps may
    # build the same worker first): the second waits, then finds nothing to do
    with repo.dir_lock(repo.art("port", worker_dir(a.worker, a.config), "x").parent,
                       f"the build of {worker_dir(a.worker, a.config)}", say):
        return _main_locked(a)


# --from: a worker's dir as a
# copy of an already built one,
# instead of compiling the same tree again.
# logs/ too: its aurora/mgba/netlibs.json name the libraries the copied exe was linked with, and
# tools/linux/build.py and the packages read them. Left out, a dir
# kept the logs of
# its own earlier build. Readers check the record's key against build.json (repo.build_side).
COPIED = ("bin", "build", "src-overlay", "fallback", "logs")


def _rewrite(x, pairs):
    if isinstance(x, str):
        for old, new in pairs:
            x = x.replace(old, new)
        return x
    if isinstance(x, list):
        return [_rewrite(v, pairs) for v in x]
    if isinstance(x, dict):
        return {k: _rewrite(v, pairs) for k, v in x.items()}
    return x


def _gba_dir(worker_dirname: str) -> Path:
    return repo.art("p4", "gba", worker_dirname, "x").parent   # gba_build.py's: the native GBA programs


def copy_from(a) -> dict | None:   # cachelock: main() holds the destination worker dir's dir_lock (the source is read)
    """The source worker's build, copied (bin/, build/, the overlay, the fallback headers, logs/, its native GBA
    programs) when it is this tree's (build_ids.current), with its build.json's and logs' JSON paths rewritten; None when
    it isn't (then build)."""
    t0 = time.perf_counter()
    sw, dw = worker_dir(a.src, a.config), worker_dir(a.worker, a.config)
    if build_ids.current(sw) is None:
        say(f"[build] --from {sw}: not built from this tree; building {dw} itself")
        return None
    S, D = repo.art("port", sw, "x").parent, repo.art("port", dw, "x").parent
    for sub in COPIED:
        shutil.rmtree(D / sub, ignore_errors=True)
        if (S / sub).is_dir():
            shutil.copytree(S / sub, D / sub, symlinks=True)
    gs, gd = _gba_dir(sw), _gba_dir(dw)
    shutil.rmtree(gd, ignore_errors=True)
    if gs.is_dir():
        shutil.copytree(gs, gd, symlinks=True)
    junction(D / "port", PORT)
    pairs = []
    for s, d in ((S, D), (gs, gd)):
        pairs += [(str(s), str(d)), (s.as_posix(), d.as_posix())]
    for js in sorted((D / "logs").glob("*.json")):
        try:
            js.write_text(json.dumps(_rewrite(json.loads(js.read_text(encoding="utf-8")), pairs), indent=1),
                          encoding="utf-8")
        except ValueError:
            pass
    rec = _rewrite(json.loads((S / "build.json").read_text(encoding="utf-8")), pairs)
    if (S / "units-failing.json").exists():
        (D / "units-failing.json").write_text((S / "units-failing.json").read_text(encoding="utf-8"), encoding="utf-8")
    rec.update(worker=a.worker, dir=str(D), kind="copied", copied_from=sw, seconds=round(time.perf_counter() - t0, 1))
    return rec


def copied_current(a) -> dict | None:
    """A copied worker dir (build.json "copied_from") whose exe is this tree's: its record, nothing to build. A copy
    that isn't (the tree moved on) is emptied first, so ninja never runs on the source's build files."""
    dw = worker_dir(a.worker, a.config)
    D = repo.art("port", dw, "x").parent
    try:
        rec = json.loads((D / "build.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if not rec.get("copied_from"):
        return None
    if rec.get("ok") and build_ids.current(dw) is not None:
        return {**rec, "kind": "noop", "seconds": 0.0}
    say(f"[build] {dw}: a copy of {rec['copied_from']} from another tree; emptied, building it itself")
    for sub in COPIED:
        shutil.rmtree(D / sub, ignore_errors=True)
    shutil.rmtree(_gba_dir(dw), ignore_errors=True)
    (D / "build.json").unlink(missing_ok=True)
    return None


def _main_locked(a) -> int:
    rec = None
    if a.src and not a.clean and not a.touch:
        rec = copy_from(a)
    elif not a.clean and not a.touch:
        rec = copied_current(a)
    if rec is not None:   # copied, or a copy that is still this tree's: written as a build's record
        W = Path(rec["dir"])
        (W / "build.json").write_text(json.dumps(rec, indent=1), encoding="utf-8")
        if a.json:
            a.json.parent.mkdir(parents=True, exist_ok=True)
            a.json.write_text(json.dumps(rec, indent=1), encoding="utf-8")
        say(f"[build] {'OK' if rec['ok'] else 'FAIL'} {rec['kind']} {rec['seconds']} s"
            + (f" (a copy of {rec['copied_from']}, its exe this tree's)" if rec.get("copied_from") else ""))
        return 0 if rec["ok"] else 1
    rec = build(a)
    # the exe keyed by its inputs, not its bytes (tools/build_ids.py; a noop build registers too)
    rec["identity"] = build_ids.register(rec) if rec["ok"] else None
    W = Path(rec["dir"])
    if rec["ok"] and rec.get("map") and rec.get("exe"):
        # the section table's statics beside the exe (port/p6/netcli.cpp hands bin/ffcc.ranges to an online
        # session's rollback, as in the packages)
        subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "p6" / "mapstate.py"), "--map", rec["map"], "--ranges",
                        str(Path(rec["exe"]).parent / "ffcc.ranges"), "--top", "0"], capture_output=True, text=True)
    (W / "logs" / "result.json").write_text(json.dumps(rec, indent=1), encoding="utf-8")
    # run.py finds the worker's exe (bin/ffcc.exe) and PDB through this file
    (W / "build.json").write_text(json.dumps(rec, indent=1), encoding="utf-8")
    if a.json:
        a.json.parent.mkdir(parents=True, exist_ok=True)
        a.json.write_text(json.dumps(rec, indent=1), encoding="utf-8")
    u, ln = rec["units"], rec["link"]
    say(f"[build] {'OK' if rec['ok'] else 'FAIL'} {rec['kind']} {rec['seconds']} s: units {u['compiled']}/{u['total']} "
        f"(+{len(rec['msl_units'])} MSL, {len(rec['msl_failed'])} failing), port {rec['port']['compiled']}/"
        f"{rec['port']['total']}, linux {rec['linux']['compiled']}/{rec['linux']['total']}; link "
        f"{'ok' if ln['ok'] else 'failed'}: {len(ln['unresolved'])} unresolved, {len(ln['duplicates'])} duplicates, "
        f"providers {ln['providers']}, {len(ln['forbidden'])} forbidden; stubs {len(rec['stubs']['linked'])}/"
        f"{len(rec['stubs']['listed'])}; gxwgfifo {len(rec['gxwgfifo_refs'])}; warnings {rec['warnings']}; "
        f"layout {rec['layout']}")
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
