"""Play the port: build the release exe (incremental) and launch it in a window for a person.

usage: python -I tools/port/play.py [--disc ISO] [--card RAW | --new-card] [--window WxH] [--fullscreen]
           [--backend auto|d3d12|vulkan|d3d11] [--vsync] [--watchdog S] [--worker NAME] [--no-build]
           [--dir DIR] [--no-keyboard] [--no-starter] [--players N | --gba-ports LIST] [--no-panes]
           [--gba-volume PCT] [--gba-mute LIST] [--no-gba-sound] [--option NAME=VALUE ...]
           [--smoke [--frames N] [--timeout S]] [--env NAME=VALUE ...] [--mods DIR | --no-mods]
       python -I tools/port/play.py --options [--dir DIR] [--option NAME=VALUE ...] [--mods DIR | --no-mods] [--json OUT]

Mods (Q-a; port/p7/mods.h): when the play dir's mods/ folder exists
(<artifacts>/play/mods by default) the exe gets it as FFCC_MODS: one subfolder per mod mirroring the
disc (mods/<mod>/dvd/cft/param.cfd), the load order in mods/order.txt (else name order), a later
mod's file wins. --mods DIR names another folder, --no-mods leaves them out. --options reports it as
"mods" (the folder, or null).

the options (port/options.h; docs/PLAY.md "Options"): play applies each option's play default from
the registry (port/options.cpp, read by tools/port/options.py: presentation
options that passed their checks on, controls off), an option with a play_if path only when that path
exists in the play dir's user/ (texture_pack: user/textures/GCCE01/), then --option overrides;
the exe gets them through their env vars. --options prints play's effective values and exits (no
build, no game): {"ok", "options": {name: value}, "user_dir"}.

Free play: a window (FFCC_HEADLESS=0), the real-time pacer (on by default in free play, port/pacer.h),
no pad or load replay, no trace, live input from Aurora's SDL3 layer. The checklist for a G8
session is docs/PLAY.md.

The window: SDL3 (Aurora at the pin) sizes and places windows in physical pixels on Windows (measured
at
175% scaling), and the window's pixel size is the internal
resolution. So by default the window's client area fills the primary display's work area (the
screen less the taskbar; this process reads it per-monitor DPI aware) inside a normal frame
(AdjustWindowRectExForDpi at the display's DPI), placed there with FFCC_WINDOW_POS. --window WxH
asks for a size in pixels instead (SDL places it); --fullscreen is SDL's borderless desktop
fullscreen at the display's resolution (FFCC_FULLSCREEN; quit with Alt+F4 there).

The build: tools/port/build.py --worker <W> --release (default W "play", so the exe lives in
<artifacts>/port/play-release/bin/; -O2, PDB kept for crash reports), skipped with --no-build.

The play dir (--dir, default <artifacts>/play/), kept between sessions:
  user/                    FFCC_USER_DIR: Aurora's user/cache dir (pipeline caches, the exe's disc-hash
                           cache, input.json) and the live memory card user/MemoryCardA.USA.raw: the
                           only card the port ever writes. Never your Dolphin
                           card folder: a --card image is copied here by this script, the port never
                           sees the source path.
  card-in.raw              the staged copy handed to the exe as FFCC_CARD (the port copies FFCC_CARD
                           over user/MemoryCardA.USA.raw at boot and mounts it raw, port/runtime)
  backups/card-*.raw       the live card before each launch when it changed since the last backup
                           (last 10 kept); a broken save is one copy away from undone
  sessions/<UTC>/          per launch: stdout.log (stdout + stderr), status.json, crash.json (only on
                           a crash), null_reads.json; the last 30 kept
  settings.json            the disc path that passed the check, so later launches need no --disc
  starter/                 initial_pipeline_cache.db: the corpus runs' pipeline configs on this machine
                           (tools/port/pipeline_seed.py; rebuilt when a corpus seed is newer; never in
                           git), handed to the exe as FFCC_PIPELINE_SEED; --no-starter leaves it out

The picture: in the window the game's 4:3 picture is centred at 4:3 with black bars
(Aurora patch 0019; it was stretched to the window before). Shaders: Aurora skips a draw
until its pipeline compiles (pop-in); at start it pre-compiles in the background every pipeline
user/pipeline_cache.db remembers (kept across sessions: the exe flushes it at exit, Aurora patch
0020) plus the starter's. status.json counts the draws skipped (pipeline_skipped_draws). the
pipeline_warmup option (play's default on) hands the starter and holds the boot until that
background queue drains, so a start whose pipelines are known draws everything from its first
frame; while it holds (port/hud/warmup.h) the window shows a centred panel "Preparing shaders
(first start only)" with a bar and "N of M" (and the window title the count left); the window moves
and closes as usual (closing keeps what compiled). Each start's hold is a "[play] shaders" line at
the end and in status.json (pipeline_hold, _ms, _configs, _compiled, _left,
_indicator_frames, _max_gap_ms); --smoke checks it ("warm-up"). pipeline_warmup=off: no starter,
no hold.

The card: --card RAW seeds the live card from a raw image (copied; RAW is only read), --new-card a
blank formatted 2043-block card (tools/corpus/card.py's GCMemcard::Format); either replaces an
existing live card after backing it up. With neither and no live card, a blank one is made.

The disc: --disc, else $FFCC_ISO, else settings.json's; tools/disccheck.py refuses anything but the
pinned USA dump.

Input (Aurora's lib/input at the pin, read 2026-11-30): pad port 1 takes the first SDL gamepad
(port 1's preference is "auto"; ports 2-4 none) with Aurora's default bindings, plus a keyboard
profile for port 1. The port has the same keys as its own defaults since 2026-12-26
(port/runtime/pad_defaults.cpp); from before that, this script writes a small default into user/input.json's keyboard[0] when
that profile has no bindings (--no-keyboard: leave input.json alone). Edit input.json to rebind;
an existing keyboard profile is never overwritten. KEYBOARD below is that default. Measured
(Return/Space posted to the window over 1,500 title rows):
the game latched START on 91 rows and A on 89; with no keyboard profile (the control), on 0.

Multiplayer (docs/PLAY.md "Controls: the GBA keys (multiplayer)"): --players N (2-4) puts an
embedded Game Boy Advance on controller ports 1..N (FFCC_GBA_PORTS), --gba-ports LIST on exactly
those ports (e.g. 2 for single player with a companion GBA). In multiplayer the GBAs are the
controllers, as on the console: each GBA port's host controller (the SDL gamepad Aurora assigns to
that port, and the port's keyboard profile) drives that player's GBA keys (port/runtime/gba_pads.h:
the mapping, an 8-way stick, each player keeping their pad across an unplug); the GameCube pad the
game reads on a GBA port is "no controller". The port's own GBAJoyBoot sends the disc's GBA client
(no BIOS needed) and the connection-race fix is on (port/sdk/gba.cpp's default).
With the user's GBA BIOS in <artifacts> ([gba_bios], SHA-1 checked) every GBA maps it (its
sound, the minigame's HardReset through the BIOS) and the client still loads fast;
--gba-real-boot JoyBoots it through the BIOS as a console does, --no-gba-bios leaves the BIOS out;
the GBA screens show in corner panes where the pane compositor is built (--no-panes:
FFCC_GBA_PANES=0). Player 1's keyboard is the profile below; player 2 gets the numeric keypad
(the port's default for port 2, Aurora's keyboard defaults; input.json's keyboard[1] overrides it).
GBA sound (docs/PLAY.md "GBA sound"): the client's sound driver lives in the GBA BIOS,
so with the user's pinned BIOS present ([gba_bios], <artifacts>/bios/; FFCC_GBA_BIOS, the port
checks its SHA-1) each player's GBA is mixed into the game's output at --gba-volume percent of the
GBA's own level (default GBA_VOLUME = 50), --gba-mute LIST mutes players, --no-gba-sound turns it off;
the GameCube's own audio is unchanged either way. Without the BIOS the GBAs are silent.
--players 5-8 (docs/PLAY.md "5-8 players"): the option max_players=8, GBAs on ports 1..N (players 5-8 on
the second JoyBus), the S2 scripts mod (tools/p7/players_s2.py; built into <artifacts>/p7/s2/mods when
missing, or a players8 mod in your own mods folder); players 5-8's controllers are the SDL gamepads after the
four Aurora ports hold (port/runtime/gba_pads.h "Players 5-8"), their screens beside players 1-4's.
With --smoke the GBA ports must also be live (status gba_pad_live, gba_ports) and linked
(gba_link_pN_connected 0xFF) when the run reaches 600 frames.

Quit: close the window (Aurora's exit event: the port flushes the card and writes status.json).
Ctrl+C in this console posts WM_CLOSE to the game's window (the child runs in its own process
group, so the console's Ctrl+C never kills it mid-write); after 20 s it kills that PID only.

--smoke (a non-interactive self-check): FFCC_ROWS=--frames (default 600) so the exe exits by itself,
FFCC_FRAME_TIMES for Aurora's window/EFB sizes; checks exit 0 with exit_reason "rows", the frames
reached, a visible top-level window owned by the exe's PID, the pacer on with fields delivered,
the card mounted from the play dir and present, no crash report, the 4:3 picture (status
display_aspect), the pipeline cache kept (flushed at exit, user/pipeline_cache.db with configs), no
audio-out error, no "Unable to load input.json". Prints PASS/FAIL per check; exit 0 when all pass.
Exit codes: 0 a clean exit (or smoke pass), 1 a crash / non-zero exit (or smoke fail), 2 tool error.
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from ctypes import wintypes
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tools" / "corpus"))
sys.path.insert(0, str(ROOT / "tools" / "port"))
os.environ["FFCC_PRIORITY"] = "normal"   # a person plays this: not in the background (tools/repo.py)
sys.path.insert(0, str(ROOT / "tools" / "port"))
import disccheck  # noqa: E402
import options as optreg  # noqa: E402  (tools/port/options.py: port/options.cpp's registry)
import repo  # noqa: E402
import childwait  # noqa: E402  (tools/childwait.py: waits that survive I/O starvation; --smoke's bound only)

# port/test_window.h: play shows its windows, so repo's default for checks goes again
# unless this run's caller set it (a check that runs play.py --smoke: pipeline_tests, warmup_tests)
if not repo.TEST_WINDOW_INHERITED:
    os.environ.pop("FFCC_TEST_WINDOW", None)

PY = sys.executable
BUILD = ROOT / "tools" / "port" / "build.py"
LIVE_CARD = "MemoryCardA.USA.raw"   # Aurora's raw slot-A image for region USA (port/runtime mount_card)
KEEP_BACKUPS = 10
KEEP_SESSIONS = 30
BACKENDS = ("auto", "d3d12", "vulkan", "d3d11")


def key(k: str, scale: float = 1.0) -> dict:
    b = {"type": "key", "key": k}
    if scale != 1.0:
        b["scale"] = scale
    return b


# The default keyboard profile for pad port 1 (Aurora input.json control names, key tokens as
# Aurora serializes them: letters, "space", "lshift", "return", "up", ...). An axis bound to two
# keys sums them (W+S = 0).
KEYBOARD = {
    "aurora.pad.left_x": [key("d"), key("a", -1.0)],
    "aurora.pad.left_y": [key("w"), key("s", -1.0)],
    "aurora.pad.right_x": [key("l"), key("j", -1.0)],
    "aurora.pad.right_y": [key("i"), key("k", -1.0)],
    "aurora.pad.up": key("up"),
    "aurora.pad.down": key("down"),
    "aurora.pad.left": key("left"),
    "aurora.pad.right": key("right"),
    "aurora.pad.a": key("space"),
    "aurora.pad.b": key("lshift"),
    "aurora.pad.x": key("f"),
    "aurora.pad.y": key("r"),
    "aurora.pad.z": key("c"),
    "aurora.pad.l": key("q"),
    "aurora.pad.r": key("e"),
    "aurora.pad.start": key("return"),
}
KEYBOARD_TEXT = ("keyboard: move W/A/S/D, D-pad arrows, A Space, B Left Shift, X F, Y R, Z C, L Q, R E, "
                 "Start Enter, C-stick I/J/K/L")
PAD_TEXT = ("controller (SDL gamepad, Aurora's defaults; Xbox layout): left stick = stick, right stick = "
            "C-stick, D-pad, A=A, B=B, X=X, Y=Y, LB/RB or LT/RT=L/R, Start=Start, Back shows and hides the map")
GBA_TEXT = ("GBA keys (multiplayer; Xbox layout): A=A, X or B=B, Y=Select, Start=Start, D-pad or left "
            "stick (past half way, 8-way)=D-pad, LB/RB or LT/RT=L/R; one controller per player, in the order SDL finds them")
GBA_KEYBOARD_TEXT = ("GBA keys from the keyboard: player 1 W/A/S/D or arrows, A Space, B Left Shift, Select C, "
                     "Start Enter, L/R Q/E; player 2 keypad 8/4/5/6, A 0, B ., Select +, Start Enter, L/R 7/9")
SMOKE_LINK_FRAMES = 600   # the GBAs link at row 424 in play mode (pad_tests, 2026-11-30)


def gba_bios(a: argparse.Namespace) -> Path | None:
    """Your GBA BIOS ([gba_bios] in config/pins.toml, under <artifacts>) when it is there and
    its SHA-1 is the pin's; None with --no-gba-bios or without one (the GBAs then run as before, with
    no sound and the modelled minigame reset). --gba-real-boot needs it."""
    if a.no_gba_bios:
        if a.gba_real_boot:
            raise PlayError("--gba-real-boot needs the GBA BIOS (drop --no-gba-bios)")
        return None
    pin = repo.pins()["gba_bios"]
    p = repo.artifacts() / pin["path"]
    ok = p.exists() and hashlib.sha1(p.read_bytes()).hexdigest() == pin["sha1"]
    if not ok:
        if a.gba_real_boot:
            raise PlayError(f"--gba-real-boot: no GBA BIOS with the pinned SHA-1 at {p}")
        if p.exists():
            print(f"[play] {p} is not the pinned GBA BIOS: ignored", flush=True)
        return None
    print(f"[play] GBA BIOS: {'the real JoyBoot (~16 s per GBA)' if a.gba_real_boot else 'mapped (fast load)'}",
          flush=True)
    return p


def gba_ports(a: argparse.Namespace) -> list[int]:
    """The controller ports (1-8) holding a GBA: --players N -> 1..N (N >= 2; 5-8 with max_players=8), else
    --gba-ports (1-4)."""
    if a.players:
        return list(range(1, a.players + 1)) if a.players >= 2 else []
    if a.gba_ports:
        ports = sorted({int(p) for p in a.gba_ports.split(",") if p.strip()})
        if not ports or any(p < 1 or p > 4 for p in ports):
            raise PlayError(f"--gba-ports {a.gba_ports}: want ports 1-4, e.g. 1,2")
        return ports
    return []


class PlayError(Exception):
    pass


S2_MODS = ("p7", "s2", "mods")   # tools/p7/players_s2.py build's mods folder (one mod: players8)


def players8(a: argparse.Namespace) -> str | None:
    """--players 5-8: the option max_players=8 (players 5-8 on GBA ports 5-8) and the scripts' players
    5-8 (the S2 mod, tools/p7/players_s2.py: without it the field has no character for them). The mod is
    built into <artifacts>/p7/s2/mods when missing (~4 minutes, once); with a mods folder of your own
    (--mods, or the play dir's mods/) the S2 mod must be one of its mods (a players8 subfolder)."""
    for o in a.option:
        if o.replace(" ", "").startswith("max_players=") and o.split("=", 1)[1].strip() != "8":
            return f"--players {a.players} needs max_players=8 (got --option {o})"
    if not any(o.replace(" ", "").startswith("max_players=") for o in a.option):
        a.option.append("max_players=8")
    if a.no_mods:
        return f"--players {a.players} needs the S2 scripts mod (drop --no-mods)"
    if a.mods_dir:
        if not (Path(a.mods_dir) / "players8").is_dir():
            print(f"[play] warning: {a.mods_dir} has no players8 mod (the S2 scripts: tools/p7/players_s2.py build "
                  f"--out <that folder>): players 5-8 will have no character in the field", flush=True)
        return None
    mods = repo.artifacts().joinpath(*S2_MODS)
    if len(list((mods / "players8" / "dvd" / "cft").glob("*.cft"))) != 132:
        print(f"[play] building the S2 scripts mod for players 5-8 into {mods} (once, ~4 minutes)", flush=True)
        r = subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "p7" / "players_s2.py"), "build", "--out", str(mods)])
        if r.returncode:
            return f"tools/p7/players_s2.py build failed (exit {r.returncode})"
    a.mods_dir = str(mods)
    print(f"[play] players 5-8: max_players=8, the S2 scripts mod {mods}; controllers 5-8 are the gamepads after "
          f"the first four (docs/PLAY.md \"5-8 players\")", flush=True)
    return None


NPC_MODS = ("p7", "npc", "mods")   # tools/p7/npc_talk.py build's default folder (one mod: npc_talk)


def npc_talk_mod(a: argparse.Namespace) -> str | None:
    """--option npc_talk=concurrent: the exe loads the npc_talk scripts mod only with
    the option on and refuses the option without it. The mod is built from this PC's disc (seconds) into
    the mods folder in use (the play dir's mods/, --mods, the S2 folder at 5-8 players), over the scripts of
    the mods already there (`npc_talk.py build --base`, so it composes with players8), and put last in its
    order.txt; or into <artifacts>/p7/npc/mods when there is no mods folder."""
    if a.option_values.get("npc_talk") != "concurrent":
        return None
    if a.no_mods:
        return "npc_talk=concurrent needs its scripts mod (drop --no-mods)"
    root = Path(a.mods_dir) if a.mods_dir else repo.artifacts().joinpath(*NPC_MODS)
    root.mkdir(parents=True, exist_ok=True)
    order_txt = root / "order.txt"
    if order_txt.exists():
        names = [ln.split("#")[0].strip() for ln in order_txt.read_text(encoding="utf-8").splitlines()]
        names = [n for n in names if n]
    else:
        names = sorted(p.name for p in root.iterdir() if p.is_dir())
    names = [n for n in names if n != "npc_talk"]
    bases = [str(root / n) for n in names if (root / n / "dvd" / "cft").is_dir()]
    stamp = root / "npc_talk" / "build.json"
    try:
        old = json.loads(stamp.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        old = {}
    if not (old.get("ok") and old.get("bases") == bases):
        print(f"[play] building the npc_talk scripts mod into {root} (over {len(bases)} mod(s); seconds)", flush=True)
        args = [sys.executable, "-I", str(ROOT / "tools" / "p7" / "npc_talk.py"), "build", "--out", str(root), "--json", str(stamp)]
        for b in bases:
            args += ["--base", b]
        r = subprocess.run(args)
        if r.returncode:
            return f"tools/p7/npc_talk.py build failed (exit {r.returncode})"
    if names or order_txt.exists():   # npc_talk after the mods it was built over (later wins)
        order_txt.write_text("\n".join(names + ["npc_talk"]) + "\n", encoding="utf-8")
    a.mods_dir = str(root)
    return None


MOG_MODS = ("p7", "mog")   # tools/p7/mog_s2.py build's folders: mods (1-3 players + Mog), mods-s2 (4 + Mog)


def mog_mod(a: argparse.Namespace, user: Path) -> str | None:
    """--option mog_multiplayer=on: Mog in multiplayer needs his scripts mod (the
    exe puts nobody in his seat without it). 1-3 players: the mod over the disc's scripts; 4 players: Mog takes
    seat 4 on the seat tables, so max_players=8 and the mod built over the S2 scripts (`--with-s2`). Built into
    <artifacts>/p7/mog/ when missing (~4 minutes, once). A mods folder of your own (--mods, the play dir's mods/)
    must hold a `mog` mod; 5-8 players + Mog is not built."""
    if a.option_values.get("mog_multiplayer") != "on" or not a.players or a.players < 2:
        return None
    if a.players > 4:
        return f"mog_multiplayer=on with {a.players} players: Mog joins 1-4 players only "
    if a.no_mods:
        return "mog_multiplayer=on needs Mog's scripts mod (drop --no-mods)"
    four = a.players == 4
    if four and a.option_values.get("max_players") != "8":
        a.option.append("max_players=8")   # seat 4 is a P7 side seat
        a.option_values = optreg.play_values(user, optreg.parse(a.option))
    if a.mods_dir:
        if not (Path(a.mods_dir) / "mog").is_dir():
            print(f"[play] warning: {a.mods_dir} has no mog mod (tools/p7/mog_s2.py build {'--with-s2 ' if four else ''}"
                  f"--out <that folder>): Mog's seat stays empty", flush=True)
        return None
    mods = repo.artifacts().joinpath(*MOG_MODS, "mods-s2" if four else "mods")
    if len(list((mods / "mog" / "dvd" / "cft").glob("*.cft"))) != 132:
        print(f"[play] building Mog's scripts mod into {mods} (once, ~4 minutes)", flush=True)
        args = [sys.executable, "-I", str(ROOT / "tools" / "p7" / "mog_s2.py"), "build", "--out", str(mods)]
        r = subprocess.run(args + (["--with-s2"] if four else []))
        if r.returncode:
            return f"tools/p7/mog_s2.py build failed (exit {r.returncode})"
    a.mods_dir = str(mods)
    print(f"[play] Mog in multiplayer: his scripts mod {mods}" + (" (4 players: max_players=8, Mog in seat 4)" if four else ""),
          flush=True)
    return None


def netplay_args(a: argparse.Namespace) -> list[str]:
    """the online flags for the exe (port/p6/netcli.h turns them into FFCC_NET_*); [] offline."""
    if not a.netplay:
        return []
    out = ["--netplay", a.netplay] + (["--spectate"] if a.spectate else ["--seat", str(a.seat)]) + ["--seats", str(a.seats)]
    for flag, v in (("--bind", a.bind), ("--peer", a.peer), ("--input-delay", a.input_delay)):
        if v is not None:
            out += [flag, str(v)]
    return out + (["--lockstep"] if a.lockstep else [])


def stamp() -> str:
    return datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")


def sha1(p: Path) -> str:
    return hashlib.sha1(p.read_bytes()).hexdigest()


def read_json(p: Path) -> dict | None:
    try:
        return json.loads(p.read_text(encoding="utf-8", errors="replace"))
    except (OSError, ValueError):
        return None


# --- the disc ---------------------------------------------------------------------------------
def resolve_disc(a: argparse.Namespace, settings: dict) -> Path:
    cand = a.disc or os.environ.get(disccheck.expected().get("env", "FFCC_ISO")) or settings.get("disc")
    if not cand:
        raise PlayError("no disc: pass --disc PATH (your USA dump) or set FFCC_ISO; it is remembered after that")
    try:
        return disccheck.verify(cand, log=lambda m: print(f"[play] {m}"))
    except disccheck.DiscError as e:
        raise PlayError(f"disc check: {e}") from e


# --- the build --------------------------------------------------------------------------------
def build(worker: str, play: Path, skip: bool) -> Path:
    rel = repo.artifacts() / "port" / f"{worker}-release"
    if not skip:
        log = play / "build.log"
        print(f"[play] building {worker}-release (incremental; the first build takes a few minutes) ...", flush=True)
        t0 = time.perf_counter()
        with open(log, "w", encoding="utf-8") as f:
            rc = subprocess.call([PY, "-I", str(BUILD), "--worker", worker, "--release", "--json", str(play / "build.json")],
                                 cwd=ROOT, stdout=f, stderr=subprocess.STDOUT)
        if rc != 0:
            raise PlayError(f"build.py --worker {worker} --release failed (rc {rc}); see {log}")
        print(f"[play] built in {time.perf_counter() - t0:.0f} s", flush=True)
    bj = read_json(rel / "build.json")
    if not bj or not bj.get("exe"):
        raise PlayError(f"no {rel / 'build.json'}: run without --no-build first")
    if bj.get("config") != "release":
        raise PlayError(f"{rel / 'build.json'} is not a release build (config {bj.get('config')})")
    exe = Path(bj["exe"])
    if not exe.exists():
        raise PlayError(f"no exe {exe}")
    return exe


# --- the card ---------------------------------------------------------------------------------
def card_summary(p: Path) -> str:
    import card as cardmod
    try:
        info = cardmod.parse(p.read_bytes())
    except (OSError, ValueError) as e:
        return f"unreadable ({e})"
    ffcc = [f for f in info["files"] if f["gamecode"] == "GCCE"]
    bad = f", errors: {'; '.join(info['errors'])}" if info["errors"] else ""
    return f"{len(info['files'])} file(s), {len(ffcc)} FFCC save(s){bad}"


def backup(live: Path, play: Path) -> Path | None:
    """Copy the live card to backups/ unless the newest backup already has its bytes."""
    bdir = play / "backups"
    bdir.mkdir(exist_ok=True)
    olds = sorted(bdir.glob("card-*.raw"))
    h = sha1(live)
    if olds and sha1(olds[-1]) == h:
        return None
    dst = bdir / f"card-{stamp()}.raw"
    shutil.copyfile(live, dst)
    for o in sorted(bdir.glob("card-*.raw"))[:-KEEP_BACKUPS]:
        o.unlink(missing_ok=True)
    return dst


def prepare_card(a: argparse.Namespace, play: Path, user: Path) -> tuple[Path, str]:
    """The live card in the play dir, seeded or made as asked; returns (live, what happened)."""
    import card as cardmod
    live = user / LIVE_CARD
    what = "kept"
    if a.card or a.new_card:
        if a.card:
            src = Path(a.card).resolve()
            if not src.is_file():
                raise PlayError(f"--card {src}: no such file")
            data = src.read_bytes()
            try:
                info = cardmod.parse(data)
            except ValueError as e:
                raise PlayError(f"--card {src}: {e}") from e
            if info["errors"]:
                raise PlayError(f"--card {src}: not a sound raw card ({'; '.join(info['errors'])})")
        else:
            data = cardmod.build([])
        if live.exists():
            b = backup(live, play)
            print(f"[play] replacing the live card (backed up{' to ' + str(b) if b else ': a backup already holds it'})")
        tmp = live.with_name(live.name + ".tmp")
        tmp.write_bytes(data)
        os.replace(tmp, live)
        what = f"seeded from {a.card}" if a.card else "a new blank card"
    elif not live.exists():
        tmp = live.with_name(live.name + ".tmp")
        tmp.write_bytes(cardmod.build([]))
        os.replace(tmp, live)
        what = "a new blank card (none yet; --card RAW seeds one from an image)"
    else:
        backup(live, play)
    return live, what


# --- input ------------------------------------------------------------------------------------
def ensure_keyboard(user: Path) -> str:
    """Write the default keyboard profile for pad port 1 into user/input.json when it has none."""
    p = user / "input.json"
    if p.exists():
        j = read_json(p)
        if j is None or j.get("$version") != 1:
            return f"left {p} alone (not a version-1 JSON Aurora would read)"
    else:
        j = {"$version": 1}
    kb = j.get("keyboard")
    if not isinstance(kb, list):
        kb = []
    while len(kb) < 4:
        kb.append({})
    if not isinstance(kb[0], dict):
        kb[0] = {}
    if kb[0].get("bindings"):
        return f"keyboard bindings from {p} (yours; not changed)"
    kb[0]["bindings"] = KEYBOARD
    j["keyboard"] = kb
    tmp = p.with_name(p.name + ".tmp")
    tmp.write_text(json.dumps(j, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, p)
    return f"default keyboard bindings written to {p}"


# --- windows of the child (ctypes, user32) ----------------------------------------------------
user32 = ctypes.WinDLL("user32", use_last_error=True) if os.name == "nt" else None
WM_CLOSE = 0x0010
EnumProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)


def windows_of(pid: int) -> list[dict]:
    """Visible top-level windows owned by pid: [{"hwnd", "title", "client": (w, h)}]."""
    out: list[dict] = []
    if user32 is None:
        return out

    def cb(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid and user32.IsWindowVisible(hwnd):
            n = user32.GetWindowTextLengthW(hwnd)
            buf = ctypes.create_unicode_buffer(n + 1)
            user32.GetWindowTextW(hwnd, buf, n + 1)
            rc = wintypes.RECT()
            user32.GetClientRect(hwnd, ctypes.byref(rc))
            origin = wintypes.POINT(0, 0)
            user32.ClientToScreen(hwnd, ctypes.byref(origin))
            out.append({"hwnd": hwnd, "title": buf.value, "client": (rc.right - rc.left, rc.bottom - rc.top),
                        "at": (origin.x, origin.y)})
        return True

    user32.EnumWindows(EnumProc(cb), 0)
    return out


WS_OVERLAPPEDWINDOW = 0x00CF0000
MONITOR_DEFAULTTOPRIMARY = 1
FALLBACK_WINDOW = (1920, 1080)


class MONITORINFO(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD), ("rcMonitor", wintypes.RECT), ("rcWork", wintypes.RECT),
                ("dwFlags", wintypes.DWORD)]


def display() -> dict | None:
    """The primary display in physical pixels (this process made per-monitor DPI aware first, so
    nothing is scaled): {"monitor": (x, y, w, h), "work": (x, y, w, h), "dpi": n, "frame": (l, t, r, b)}
    where frame = a normal window's borders and title bar at that DPI (AdjustWindowRectExForDpi)."""
    if user32 is None:
        return None
    try:
        user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))   # PER_MONITOR_AWARE_V2 (fails if already set)
        mon = user32.MonitorFromPoint(wintypes.POINT(0, 0), MONITOR_DEFAULTTOPRIMARY)
        mi = MONITORINFO()
        mi.cbSize = ctypes.sizeof(MONITORINFO)
        if not mon or not user32.GetMonitorInfoW(mon, ctypes.byref(mi)):
            return None
        dpi = 96
        try:
            dx, dy = wintypes.UINT(), wintypes.UINT()
            if ctypes.WinDLL("shcore").GetDpiForMonitor(mon, 0, ctypes.byref(dx), ctypes.byref(dy)) == 0:
                dpi = dx.value
        except OSError:
            pass
        rc = wintypes.RECT(0, 0, 0, 0)
        if not user32.AdjustWindowRectExForDpi(ctypes.byref(rc), WS_OVERLAPPEDWINDOW, False, 0, dpi):
            user32.AdjustWindowRectEx(ctypes.byref(rc), WS_OVERLAPPEDWINDOW, False, 0)
    except (AttributeError, OSError):
        return None
    m, w = mi.rcMonitor, mi.rcWork
    return {"monitor": (m.left, m.top, m.right - m.left, m.bottom - m.top),
            "work": (w.left, w.top, w.right - w.left, w.bottom - w.top), "dpi": dpi,
            "frame": (-rc.left, -rc.top, rc.right, rc.bottom)}


def default_window(d: dict | None) -> tuple[int, int, int, int] | None:
    """The default window: its client area filling the primary display's work area (the screen less
    the taskbar) inside a normal frame, in physical pixels: (w, h, x, y) of the client area. The
    window's size is also the internal resolution (Aurora's EFB follows it)."""
    if not d:
        return None
    wx, wy, ww, wh = d["work"]
    left, top, right, bottom = d["frame"]
    w, h = ww - left - right, wh - top - bottom
    if w < 640 or h < 480:
        return None
    return w, h, wx + left, wy + top


def close_windows(pid: int) -> int:
    ws = windows_of(pid)
    for w in ws:
        user32.PostMessageW(w["hwnd"], WM_CLOSE, 0, 0)
    return len(ws)


# --- GBA sound (port/gba/audio.h) ------------------------------------------
GBA_VOLUME = 50   # percent of each GBA's own level: its songs peak at 3-9 k of 32 k, so ~1.5-4.5 k in the mix


def gba_bios_path() -> Path | None:
    """Your GBA BIOS ([gba_bios] in config/pins.toml) when it is there: the port checks
    its SHA-1 itself (FFCC_GBA_BIOS; a wrong file is refused and the GBAs run without one)."""
    pin = repo.pins().get("gba_bios")
    if not pin:
        return None
    p = repo.art(pin["path"])
    return p if p.is_file() else None


def gba_mute(a: argparse.Namespace) -> list[int]:
    if not a.gba_mute:
        return []
    try:
        players = sorted({int(x) for x in a.gba_mute.replace(" ", "").split(",") if x})
    except ValueError:
        raise PlayError(f"--gba-mute {a.gba_mute}: want player numbers, e.g. 2 or 1,3")
    if any(p < 1 or p > 8 for p in players):
        raise PlayError(f"--gba-mute {a.gba_mute}: players are 1-8")
    return players


def gba_volume(a: argparse.Namespace) -> int:
    v = 0 if a.no_gba_sound else a.gba_volume
    if v < 0 or v > 200:
        raise PlayError(f"--gba-volume {v}: 0..200")
    return v


def gba_sound_env(a: argparse.Namespace) -> dict:
    env = {"FFCC_GBA_VOLUME": str(gba_volume(a))}
    mute = gba_mute(a)
    if mute:
        env["FFCC_GBA_MUTE"] = ",".join(map(str, mute))
    bios = gba_bios_path()
    if bios:
        env["FFCC_GBA_BIOS"] = str(bios)   # the GBAs' sound driver is in the BIOS: silent without it (X2)
    return env


def gba_sound_text(a: argparse.Namespace) -> str:
    v, mute = gba_volume(a), gba_mute(a)
    if gba_bios_path() is None:
        return "GBA sound off: no GBA BIOS at the [gba_bios] pin's path (the client's sound driver is in the BIOS)"
    if v == 0:
        return "GBA sound off (--no-gba-sound / --gba-volume 0)"
    return (f"each GBA mixed in at {v}% (--gba-volume)" + (f"; muted: player(s) {', '.join(map(str, mute))}" if mute
                                                          else "; --gba-mute N mutes a player"))


# --- the session ------------------------------------------------------------------------------
def cache_rows(db: Path) -> int | None:
    """Configs in Aurora's pipeline_cache.db (read-only, the WAL included; after the exe exited)."""
    import sqlite3
    if not db.exists():
        return None
    try:
        con = sqlite3.connect(f"file:{db.as_posix()}?mode=ro", uri=True)
        try:
            return con.execute("SELECT COUNT(*) FROM pipeline_cache").fetchone()[0]
        finally:
            con.close()
    except sqlite3.Error:
        return None


def prepare_starter(play: Path) -> tuple[Path | None, str]:
    """The pipeline starter (tools/port/pipeline_seed.py): <play>/starter/initial_pipeline_cache.db, the
    corpus runs' pipeline configs on this machine, rebuilt when a worker seed is newer. Aurora merges
    it into user/pipeline_cache.db at start and pre-compiles them in the background, so areas never
    played here do not pop in. Never blocks play: no seeds or an error is reported and skipped."""
    import pipeline_seed
    try:
        seeds = pipeline_seed.seed_files()
        if not seeds:
            return None, "no starter (no corpus run has left a pipeline cache on this machine)"
        out = play / "starter" / pipeline_seed.NAME
        newest = max(s.stat().st_mtime for s in seeds)
        if not out.exists() or out.stat().st_mtime < newest:
            r = pipeline_seed.build(out.parent)
            if not r["ok"]:
                return None, "no starter (the corpus seeds held no configs)"
        return out.parent, f"starter {cache_rows(out)} pipeline configs from {len(seeds)} corpus seeds"
    except Exception as e:  # noqa: BLE001 - a missing starter only means more compiling
        return None, f"no starter ({type(e).__name__}: {e})"


def prune(d: Path, keep: int) -> None:
    for o in sorted(p for p in d.iterdir() if p.is_dir())[:-keep]:
        shutil.rmtree(o, ignore_errors=True)


def launch(a: argparse.Namespace, exe: Path, disc: Path, play: Path, user: Path, live: Path,
           gba: list[int] | None = None, starter: Path | None = None) -> dict:
    sess = play / "sessions" / stamp()
    sess.mkdir(parents=True)
    staged = play / "card-in.raw"
    shutil.copyfile(live, staged)
    env = {k: v for k, v in os.environ.items()
           if not k.upper().startswith("FFCC_") and k.upper() not in ("_NT_SYMBOL_PATH", "_NT_ALT_SYMBOL_PATH")}
    env.update(repo.journal_env())   # the run journal passes on
    env.update({"FFCC_DISC": str(disc), "FFCC_USER_DIR": str(user), "FFCC_HEADLESS": "0", "FFCC_WINDOW": a.window,
                "FFCC_CARD": str(staged), "FFCC_STATUS_JSON": str(sess / "status.json"),
                "FFCC_CRASH_JSON": str(sess / "crash.json"), "FFCC_NULL_JSON": str(sess / "null_reads.json")})
    if starter:
        env["FFCC_PIPELINE_SEED"] = str(starter)   # Aurora's resourcesPath: initial_pipeline_cache.db
    if a.backend != "auto":
        env["FFCC_BACKEND"] = a.backend
    if a.window_pos:
        env["FFCC_WINDOW_POS"] = a.window_pos
    if a.fullscreen:
        env["FFCC_FULLSCREEN"] = "1"
    if a.vsync:
        env["FFCC_VSYNC"] = "1"
    if a.watchdog:
        env["FFCC_WATCHDOG"] = str(a.watchdog)
    if gba:
        env["FFCC_GBA_PORTS"] = ",".join(str(p) for p in gba)   # play mode: the port's GBAJoyBoot, race fix on
        if a.no_panes:
            env["FFCC_GBA_PANES"] = "0"
        env.update(gba_sound_env(a))   # M10's mix; it passes the pinned BIOS when present
        bios = gba_bios(a)   # SHA-1 checked here too; --no-gba-bios leaves it out
        if bios:
            env["FFCC_GBA_BIOS"] = str(bios)
            if a.gba_real_boot:
                env["FFCC_GBA_BOOT"] = "real"   # the SDK's real JoyBoot through the BIOS
        else:
            env.pop("FFCC_GBA_BIOS", None)
    if a.smoke:
        env["FFCC_ROWS"] = str(a.frames)
        env["FFCC_FRAME_TIMES"] = str(sess / "frame_times.csv")
    # port/test_window.h: play shows its window; a check that runs play.py (--smoke from
    # pipeline_tests, warmup_tests) set FFCC_TEST_WINDOW itself and its window stays off the screen
    if "FFCC_TEST_WINDOW" in os.environ:
        env["FFCC_TEST_WINDOW"] = os.environ["FFCC_TEST_WINDOW"]
    env.update(optreg.env_of(a.option_values))   # the options: play's defaults and --option
    if a.mods_dir:   # the play dir's mods/ (or --mods DIR)
        env["FFCC_MODS"] = a.mods_dir
    if a.netplay and a.spectate:   # spectators are held from release 1; play.py is a tester's tool: the switch
        env["FFCC_SPECTATORS"] = "1"
    for kv in a.env:   # checks only (e.g. warmup_tests.py's FFCC_WARMUP_SHOT): the shell's FFCC_* never pass
        k, _, v = kv.partition("=")
        env[k] = v
    before = sha1(live)
    seen: list[dict] = []
    t0 = time.perf_counter()
    code: int | str
    net_args = netplay_args(a)
    with open(sess / "stdout.log", "wb") as log:
        proc = subprocess.Popen([str(exe), *net_args], env=env, cwd=sess, stdout=subprocess.PIPE if net_args else log,
                                stderr=subprocess.STDOUT,
                                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW)
        if net_args:   # online: the game's output to the log, its "[netplay]" lines here too
            import threading

            def tee() -> None:
                for line in proc.stdout:
                    log.write(line)
                    log.flush()
                    if line.startswith(b"[netplay]"):
                        print(line.decode("utf-8", "replace").rstrip(), flush=True)
            teer = threading.Thread(target=tee, daemon=True)
            teer.start()
        print(f"[play] running (PID {proc.pid}); close the game window to quit", flush=True)
        # --smoke's bound (a check's), under tools/childwait.py's rule: past it, the game is waited for while it
        # still reads or writes (a starved disc or cache); a normal run has none
        smoke_dl = childwait.Deadline(max(1.0, t0 + a.timeout - time.perf_counter()), [proc], cpu=False,
                                      what="play.py --smoke") if a.smoke else None
        closing_since = None
        while True:
            try:
                code = proc.wait(timeout=0.5)   # wall: one poll of the loop (the bound is `smoke_dl`)
                break
            except subprocess.TimeoutExpired:
                pass
            except KeyboardInterrupt:
                n = close_windows(proc.pid)
                print(f"\n[play] Ctrl+C: asked the game's window to close ({n} window(s)); waiting ...", flush=True)
                closing_since = closing_since or time.perf_counter()
                continue
            if a.smoke and not seen:
                seen = windows_of(proc.pid)
            now = time.perf_counter()
            # wall: the user's Ctrl+C: their window closed, the game gets 20 s to leave (not a check's bound)
            if closing_since and now - closing_since > 20:
                proc.kill()   # only the PID this script started
                proc.wait()
                code = "killed"
                break
            if smoke_dl is not None and smoke_dl.expired():
                proc.kill()
                proc.wait()
                code = "timeout"
                break
        if net_args:
            teer.join(10)
    secs = time.perf_counter() - t0
    if isinstance(code, int):
        code &= 0xFFFFFFFF
    status = read_json(sess / "status.json") or {}
    crash = read_json(sess / "crash.json")
    after = sha1(live) if live.exists() else None
    prune(play / "sessions", KEEP_SESSIONS)
    return {"session": str(sess), "user": str(user), "exit": code, "seconds": round(secs, 1), "status": status, "crash": crash,
            "card_changed": after is not None and after != before, "card_present": live.exists(),
            "windows": [{"title": w["title"], "client": list(w["client"]), "at": list(w["at"])} for w in seen],
            "log": (sess / "stdout.log").read_text(encoding="utf-8", errors="replace")}


def crash_text(crash: dict | None) -> str:
    if not crash:
        return ""
    top = next((f for f in crash.get("frames", []) if f.get("function")), {})
    where = f" in {top.get('function')}" + (f" ({top.get('file')}:{top.get('line')})" if top.get("file") else "") if top else ""
    return f"{crash.get('name')} at {crash.get('pc')}{where}"


def gba_checks(st: dict, gba: list[int], frames: int) -> list[tuple[bool, str, str]]:
    """Multiplayer smoke: the GBA ports live and, from SMOKE_LINK_FRAMES frames on, linked."""
    mask = sum(1 << (p - 1) for p in gba)
    out = [(st.get("gba_ports") == mask and st.get("gba_pad_live") == 1, "gba ports",
            f"gba_ports {st.get('gba_ports')} (want {mask}), gba_pad_live {st.get('gba_pad_live')}")]
    if frames >= SMOKE_LINK_FRAMES:
        linked = {p: st.get(f"gba_link_p{p}_connected") for p in gba}
        out.append((all(v == 0xFF for v in linked.values()), "gba link",
                    f"connected {linked}, rows {[st.get(f'gba_link_p{p}_row') for p in gba]}"))
    return out


def picture_check(st: dict, w: dict | None) -> tuple[bool, str, str]:
    """The picture's shape the run's widescreen option asks for: 4:3 off (FIX3's pillarbox), 16:9 /
    21:9 as named, the window's own shape for `auto` (play's default). Was 4:3
    only, which failed every smoke on play's defaults once widescreen=auto became one."""
    ws = (st.get("options") or {}).get("widescreen", "off")
    want = {"off": 4 / 3, "16:9": 16 / 9, "21:9": 21 / 9}.get(ws)
    if ws == "auto" and w:
        want = w["client"][0] / max(1, w["client"][1])
    try:
        got = float(st.get("display_aspect"))
    except (TypeError, ValueError):
        got = None
    ok = want is not None and got is not None and abs(got - want) < 0.01
    return (ok, "picture", f"display_aspect {st.get('display_aspect')}, widescreen {ws} wants "
                           f"{want and round(want, 6)} (black bars outside it)")


def hold_text(st: dict) -> str:
    """The boot's shader hold as the exe reported it (port/main.cpp pipeline_warmup_hold)."""
    h = st.get("pipeline_hold")
    if h in (None, "off"):
        return "no hold (pipeline_warmup=off)"
    if h == "none":
        return "nothing to prepare (no hold)"
    return (f"{h} {(st.get('pipeline_hold_ms') or 0) / 1000:.1f} s before the game: {st.get('pipeline_hold_compiled')} of "
            f"{st.get('pipeline_hold_configs')} pipelines compiled, {st.get('pipeline_hold_left')} left; the progress "
            f"panel drawn in {st.get('pipeline_hold_indicator_frames')} frames, longest event gap "
            f"{st.get('pipeline_hold_max_gap_ms')} ms")


def hold_check(a: argparse.Namespace, st: dict) -> tuple[bool, str, str]:
    """with pipeline_warmup on the hold ended by draining (never capped), and a hold longer than
    a second showed its progress panel; with it off, no hold and no panel."""
    frames = st.get("pipeline_hold_indicator_frames")
    if a.option_values.get("pipeline_warmup", "off") == "off":
        ok = st.get("pipeline_hold") == "off" and frames == 0
    else:
        # elapsed: either branch passes: a hold longer than a second must have drawn its panel (frames > 0)
        ok = st.get("pipeline_hold") in ("held", "none") and (
            (st.get("pipeline_hold_ms") or 0) < 1000 or (frames or 0) > 0)
    return ok, "warm-up", hold_text(st)


def smoke_checks(a: argparse.Namespace, r: dict, live: Path, gba: list[int] | None = None) -> list[tuple[bool, str, str]]:
    st = r["status"]
    ft = Path(r["session"]) / "frame_times.csv"
    head = ""
    if ft.exists():
        with open(ft, encoding="utf-8", errors="replace") as f:
            head = f.readline().strip()
    w = r["windows"][0] if r["windows"] else None
    # the size asked for (the default: the work area less the frame) is the one Aurora rendered at
    m = re.search(r"native (\d+)x(\d+)", head)
    native = f"{m.group(1)}x{m.group(2)}" if m else None
    return (gba_checks(st, gba, a.frames) if gba else []) + [
        (r["exit"] == 0 and st.get("exit_reason") == "rows", "clean exit",
         f"exit {r['exit']}, exit_reason {st.get('exit_reason')}"),
        ((st.get("rows") or 0) >= a.frames, "frames", f"{st.get('rows')} of {a.frames}"),
        (w is not None, "window", f"{w['title']!r} client {w['client'][0]}x{w['client'][1]} at {w['at'][0]},{w['at'][1]}; "
         f"frame_times: {head}" if w else f"no visible window owned by the PID; frame_times: {head or 'none'}"),
        (native == a.window, "window size", f"Aurora's native framebuffer {native}, asked {a.window}"
         f"{' at ' + a.window_pos if a.window_pos else ''}"),
        (st.get("pacer_on") == 1 and (st.get("pacer_fields") or 0) > 0, "pacer",
         f"pacer_on {st.get('pacer_on')}, fields {st.get('pacer_fields')}, late {st.get('pacer_late_fields')}, "
         f"missed {st.get('pacer_missed_fields')}, {r['seconds']} s wall"),
        (st.get("card") == str(live) and r["card_present"], "card",
         f"status card {st.get('card')}, present {r['card_present']}"),
        (r["crash"] is None, "no crash", crash_text(r["crash"]) or "none"),
        picture_check(st, w),
        (st.get("pipeline_cache_flushed") == 1 and (cache_rows(Path(r["user"]) / "pipeline_cache.db") or 0) > 0,
         "pipelines", f"pipeline_cache.db {cache_rows(Path(r['user']) / 'pipeline_cache.db')} configs kept "
         f"(flushed {st.get('pipeline_cache_flushed')}); this run: {st.get('pipeline_loaded_configs')} loaded, "
         f"{st.get('pipeline_seed_rows')} from the starter, {st.get('pipeline_skipped_draws')} draws skipped in "
         f"{st.get('pipeline_skip_rows')} frames"),
        hold_check(a, st),
        ("audio_out_error" not in st, "audio out", st.get("audio_out_error", "opened")),
        ("Unable to load input.json" not in r["log"], "input.json", "read by Aurora"
         if "Unable to load input.json" not in r["log"] else "Aurora refused it (see stdout.log)"),
        (st.get("options") == a.option_values, "options",
         f"the exe ran {st.get('options')}" + ("" if st.get("options") == a.option_values else f", play asked {a.option_values}")),
    ]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--disc", help="the USA disc (default $FFCC_ISO, then the last one used)")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--card", metavar="RAW", help="seed the live card from this raw image (copied; the old one is backed up)")
    g.add_argument("--new-card", action="store_true", help="replace the live card with a blank one (the old one is backed up)")
    ap.add_argument("--window", metavar="WxH", help="window size in pixels = internal resolution (default: the "
                    "primary display's work area, less the window frame, at its real resolution)")
    ap.add_argument("--fullscreen", action="store_true", help="start fullscreen (borderless, the display's resolution)")
    ap.add_argument("--backend", choices=BACKENDS, default="auto")
    ap.add_argument("--vsync", action="store_true", help="present on vsync (the pacer paces either way)")
    ap.add_argument("--watchdog", type=int, metavar="S", help="a hang report: no game frame for S seconds writes the "
                    "game thread's stack to stdout.log and ends the process (FFCC_WATCHDOG; off by default)")
    ap.add_argument("--worker", default="play", help="the build's worker (exe in <artifacts>/port/<worker>-release)")
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--dir", help="the play dir (default <artifacts>/play)")
    ap.add_argument("--no-keyboard", action="store_true", help="don't write default keyboard bindings")
    ap.add_argument("--no-starter", action="store_true", help="don't pre-compile the corpus runs' pipelines "
                    "(the starter, tools/port/pipeline_seed.py); only those this play dir has met")
    mp = ap.add_mutually_exclusive_group()
    mp.add_argument("--players", type=int, choices=range(1, 9), metavar="N",
                    help="multiplayer: a GBA on ports 1..N (N >= 2), each player's controller drives their GBA's "
                         "keys; 5-8 (P7): max_players=8 and the S2 scripts mod (docs/PLAY.md \"5-8 players\")")
    mp.add_argument("--gba-ports", metavar="LIST", help="GBAs on exactly these controller ports, e.g. 1,2,3 or 2")
    ap.add_argument("--no-panes", action="store_true", help="with GBAs: don't show their screens (FFCC_GBA_PANES=0)")
    ap.add_argument("--gba-real-boot", action="store_true",
                    help="with GBAs and the BIOS: the game JoyBoots each GBA through its BIOS as a console does "
                         "(~16 s for one GBA, ~25 s each for two, ~50 s each for four) instead of the fast load")
    ap.add_argument("--no-gba-bios", action="store_true",
                    help="with GBAs: don't map the GBA BIOS even when it is there (no GBA sound)")
    ap.add_argument("--gba-volume", type=int, default=GBA_VOLUME, metavar="PCT",
                    help=f"with GBAs: their sound in the mix, percent of each GBA's own level (default {GBA_VOLUME}; "
                         "0..200; 0 = off); needs the BIOS (FFCC_GBA_VOLUME)")
    ap.add_argument("--gba-mute", metavar="LIST", help="with GBAs: mute these players' GBA sound, e.g. 2 or 1,3 (FFCC_GBA_MUTE)")
    ap.add_argument("--no-gba-sound", action="store_true", help="with GBAs: no GBA sound at all (--gba-volume 0)")
    on = ap.add_argument_group("online (docs/PLAY.md \"Online\"; the play dir defaults to <artifacts>/play-online)")
    on.add_argument("--netplay", choices=["lan", "hub"], help="play online: lan for 2 players, hub for 3-8 (the host relays)")
    on.add_argument("--seat", type=int, default=0, help="online: this player's seat, 0 = the host")
    on.add_argument("--seats", type=int, default=2, help="online: the number of players (2-8; 5-8 as --players 5-8: "
                                                          "max_players=8 and the S2 scripts mod)")
    on.add_argument("--spectate", action="store_true", help="online: watch the --seats players' session (no seat; the "
                                                            "host gives --netplay hub)")
    on.add_argument("--bind", help="online: the local UDP address (default 0.0.0.0:7000 host, 0.0.0.0:7001 others)")
    on.add_argument("--peer", help="online: the host's address HOST:7000 (every player but the host)")
    on.add_argument("--input-delay", type=int, help="online: frames of input delay")
    # rollback is the only mode players see: kept as a test tool, not listed
    on.add_argument("--lockstep", action="store_true", help=argparse.SUPPRESS)
    ap.add_argument("--smoke", action="store_true", help="self-check: run --frames frames, exit, judge")
    ap.add_argument("--frames", type=int, default=600)
    ap.add_argument("--timeout", type=float, default=240.0, help="--smoke only: kill after this many seconds")
    ap.add_argument("--option", action="append", default=[], metavar="NAME=VALUE",
                    help="--option NAME=VALUE: override one option's play default (port/options.cpp's registry; "
                         "e.g. texture_pack=off)")
    ap.add_argument("--env", action="append", default=[], metavar="NAME=VALUE",
                    help="checks only: one more environment variable for the exe (the shell's FFCC_* are never passed)")
    ap.add_argument("--options", action="store_true", help="print play's effective options (defaults applied) and exit")
    ap.add_argument("--mods", metavar="DIR", help="the mods folder (default: the play dir's mods/ when it exists)")
    ap.add_argument("--no-mods", action="store_true", help="no mods, even when the play dir has a mods/ folder")
    ap.add_argument("--json", help="--options: write the result here too")
    a = ap.parse_args()
    if a.netplay:   # every player's GBA on its port; no GBA BIOS (the session's seal: the other players may have none)
        if a.players or a.gba_ports:
            print("[play] --netplay sets the GBAs itself (one per seat): drop --players / --gba-ports", file=sys.stderr)
            return 2
        a.players = a.seats if 2 <= a.seats <= 8 else None   # 5-8: players8() below (max_players, the S2 mod)
        a.no_gba_bios = True
        a.gba_real_boot = False
    # online: a play dir of its own (a guest's live card becomes the host's)
    play = Path(a.dir).resolve() if a.dir else repo.artifacts() / ("play-online" if a.netplay else "play")
    user = play / "user"
    if a.mods and a.no_mods:
        print("[play] --mods and --no-mods: pick one", file=sys.stderr)
        return 2
    if a.mods and not Path(a.mods).is_dir():
        print(f"[play] --mods {a.mods}: no such directory", file=sys.stderr)
        return 2
    # the tools started from here (the build, the options' script mods) read the disc from FFCC_ISO, each checking it
    iso = a.disc or os.environ.get("FFCC_ISO") or (read_json(play / "settings.json") or {}).get("disc")
    if iso:
        os.environ["FFCC_ISO"] = str(Path(iso).resolve())
    a.mods_dir = None if a.no_mods else (str(Path(a.mods).resolve()) if a.mods else
                                         (str(play / "mods") if (play / "mods").is_dir() else None))
    if a.players and a.players > 4:   # players 5-8 (docs/PLAY.md "5-8 players")
        err = players8(a)
        if err:
            print(f"[play] {err}", file=sys.stderr)
            return 2
    try:
        a.option_values = optreg.play_values(user, optreg.parse(a.option))
    except (optreg.OptionError, OSError) as e:
        print(f"[play] {e}", file=sys.stderr)
        if a.options and a.json:
            Path(a.json).write_text(json.dumps({"ok": False, "error": str(e)}, indent=1), encoding="utf-8")
        return 2
    if not a.options:
        err = mog_mod(a, user)
        if err:
            print(f"[play] {err}", file=sys.stderr)
            return 2
        err = npc_talk_mod(a)
        if err:
            print(f"[play] {err}", file=sys.stderr)
            return 2
    if a.options:
        res = {"ok": True, "options": a.option_values, "user_dir": str(user), "overrides": list(a.option),
               "mods": a.mods_dir}
        print(json.dumps(res, indent=1))
        if a.json:
            Path(a.json).parent.mkdir(parents=True, exist_ok=True)
            Path(a.json).write_text(json.dumps(res, indent=1), encoding="utf-8")
        return 0
    a.window_pos = None
    d = display()
    if a.window:
        try:
            ww, wh = (int(x) for x in a.window.lower().split("x"))
            if ww <= 0 or wh <= 0:
                raise ValueError
        except ValueError:
            print(f"[play] --window {a.window}: want WxH, e.g. 1920x1080", file=sys.stderr)
            return 2
        window_text = f"{a.window} (--window)"
    elif a.fullscreen:
        # the surface starts at the display's size; SDL's desktop fullscreen keeps it there
        mw, mh = d["monitor"][2:] if d else FALLBACK_WINDOW
        a.window = f"{mw}x{mh}"
        window_text = f"{a.window}, the display's size"
    else:
        dw = default_window(d)
        if dw:
            a.window, a.window_pos = f"{dw[0]}x{dw[1]}", f"{dw[2]},{dw[3]}"
            window_text = (f"{a.window} at {a.window_pos}: the display's work area {d['work'][2]}x{d['work'][3]} "
                           f"less the window frame (DPI {d['dpi']}, {d['dpi'] / 96:.0%} scaling)")
        else:
            a.window = "x".join(map(str, FALLBACK_WINDOW))
            window_text = f"{a.window} (the display could not be read)"

    user.mkdir(parents=True, exist_ok=True)
    sp = play / "settings.json"
    settings = read_json(sp) or {}
    try:
        gba = gba_ports(a)
        gba_sound_env(a)   # the --gba-volume / --gba-mute values checked before anything starts
        disc = resolve_disc(a, settings)
        settings["disc"] = str(disc)
        sp.write_text(json.dumps(settings, indent=1), encoding="utf-8")
        exe = build(a.worker, play, a.no_build)
        live, what = prepare_card(a, play, user)
        kb = "keyboard: not touched (--no-keyboard)" if a.no_keyboard else ensure_keyboard(user)
    except (PlayError, OSError) as e:
        print(f"[play] {e}", file=sys.stderr)
        return 2
    # the starter goes with the pipeline_warmup option (play's default on): the seed plus the
    # boot held until the warm-up queue drains (port/main.cpp); off = only this play dir's own cache
    if a.no_starter or a.option_values.get("pipeline_warmup", "off") == "off":
        starter, starter_text = None, ("no starter (--no-starter)" if a.no_starter else "no starter (pipeline_warmup=off)")
    else:
        starter, starter_text = prepare_starter(play)

    print(f"[play] exe     {exe}")
    print(f"[play] disc    {disc}")
    print(f"[play] saves   {live}: {what}; {card_summary(live)}")
    print(f"[play]         backups of it in {play / 'backups'} (last {KEEP_BACKUPS})")
    print(f"[play] window  {window_text}{'; fullscreen' if a.fullscreen else ''}; backend {a.backend}; "
          "the 4:3 picture centred, black bars")
    hold = a.option_values.get("pipeline_warmup", "off") != "off"
    print(f"[play] shaders {cache_rows(user / 'pipeline_cache.db') or 0} pipelines this play dir has met, "
          f"{starter_text}: compiled in the background from the start"
          + ("; the boot waits until they are ready (pipeline_warmup)" if hold else ""))
    if gba:
        print(f"[play] GBAs    on port(s) {', '.join(map(str, gba))}: each is its player's controller"
              f"{'; panes off' if a.no_panes else ''}")
        print(f"[play] sound   {gba_sound_text(a)}")
        print(f"[play] input   {GBA_TEXT}")
        print(f"[play]         {GBA_KEYBOARD_TEXT}")
    else:
        print(f"[play] input   {PAD_TEXT}")
        print(f"[play]         {KEYBOARD_TEXT}")
    print(f"[play]         {kb}")
    reg = optreg.registry()
    on = {n: v for n, v in a.option_values.items() if v != reg[n]["off"]}
    print(f"[play] options {', '.join(f'{n}={v}' for n, v in on.items()) or 'none on'} (docs/PLAY.md \"Options\")")
    if "texture_pack" in reg and "texture_pack" not in on:
        print(f"[play]         texture packs: put a Dolphin-format pack (GCCE01) in {user / reg['texture_pack']['play_if']}")
    mods_text = a.mods_dir or f"none (a mods folder: {play / 'mods'}, one subfolder per mod mirroring the disc)"
    print(f"[play] mods    {mods_text}")
    print("[play] quit   close the game window (the card is flushed on a clean exit); Ctrl+C here does the same")
    r = launch(a, exe, disc, play, user, live, gba, starter)
    st = r["status"]
    print(f"[play] ended   exit {r['exit']}, exit_reason {st.get('exit_reason')}, {st.get('rows')} frames, "
          f"{r['seconds']} s; card {'changed (saved)' if r['card_changed'] else 'unchanged'}")
    print(f"[play] shaders {hold_text(st)}")
    print(f"[play] logs    {r['session']}")
    if r["crash"]:
        print(f"[play] CRASH   {crash_text(r['crash'])}: report {Path(r['session']) / 'crash.json'}")
    if a.smoke:
        checks = smoke_checks(a, r, live, gba)
        for ok, name, detail in checks:
            print(f"{'PASS' if ok else 'FAIL'} {name:11s} {detail}")
        (Path(r["session"]) / "smoke.json").write_text(json.dumps(
            {"ok": all(c[0] for c in checks), "checks": [{"ok": c[0], "name": c[1], "detail": c[2]} for c in checks],
             **{k: v for k, v in r.items() if k != "log"}}, indent=1), encoding="utf-8")
        return 0 if all(c[0] for c in checks) else 1
    return 0 if r["exit"] == 0 and not r["crash"] else 1


if __name__ == "__main__":
    sys.exit(main())
