"""layer S2: the scripts' per-player code widened from 4 players to 8.

    python -I tools/p7/players_s2.py build [--out DIR] [--only a,b] [--json OUT]
    python -I tools/p7/players_s2.py audit [--json OUT]

Every script compiles the same library (c:\\fff\\cflat\\include), so its per-player code is the same in
all 132: loops over the 4 players and code unrolled per player (a macro expanded for players 0-3).
Layer S1 (port/p7/seats_vm.cpp) already gives element 4-7 of each per-player array of 4 a side word
at max_players 8; S2 makes the code reach them. `build` decompiles each script (tools/p7/cflat_dec.py,
D2b), rewrites its pseudo-C with the transforms below, compiles it back (cflat_cc.py) and writes the
mod `DIR/players8/dvd/cft/<name>.cft` (default DIR: <artifacts>/p7/s2/mods), served through the mods
overlay (FFCC_MODS). The scripts' text and the mod are game data: artifacts only, never git.

The seat count is a new system value, `sys(-0x20010)` (game/src/cflat_r2system.cpp, TARGET_PC:
port_cflat_seat_count): 8 while players 5-8 can exist (max_players 8 and the second JoyBus: a GBA
port 5-8), else 4. So the widened scripts run the game's own code wherever players 5-8 cannot exist,
which the corpus measures (the mod at max_players 8 with GBA ports 1-4: trace equal, D5a's judgement).

Transforms (each counted per function in the report):
  loop     `for (V = 0; V < 4; V += 1)` whose body indexes a per-player array by V
           -> `V < sys(-131088)`
  unroll   4 consecutive groups of statements G0..G3 that differ only in a per-player literal index
           (Gk = G0 with every per-player [0] as [k]) -> G0..G3 then
           `if (sys(-131088) > 4) { G4 G5 G6 G7 }` (location marks dropped from the copies)
  chain    `E(0) && E(1) && E(2) && E(3)` (or ||) in one expression, E a per-player test
           -> `... && E(3) && (sys(-131088) <= 4 || E(4) && ... && E(7))` (|| : `sys(-131088) > 4 && (..)`)
  else-if  `if (A(0)) {B(0)} else if (A(1)) {B(1)} ... else if (A(3)) {B(3)}` -> the chain continued
           with `else if (sys(-131088) > 4 && A(4)) {B(4)}` .. 7

Per-player arrays: the library's arrays of 4 that name a player (party, pad, paddown, padrepeat, padmode,
distance_pc, carry_*, client, *_class, move_finished, mog_letter_owaru), pc (players 0-3 of an array of
11: 8 the chalice, 9 its cage) and wmBackupParams (sys(-71)).

`audit`: the scripts' pad reads with an index 4 ("any pad" would read player 5 while the second
JoyBus exists), the 4-bounded compares and loops left after the transforms, by function.

JSON (build): {"ok", "scripts", "compiled", "errors": {script: msg}, "functions": {name: {transform: n}},
"totals": {transform: n}, "out"}.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import time
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import repo  # noqa: E402
from cflat_cc import compile_text  # noqa: E402
from cflat_dec import decompile_script  # noqa: E402
from cflat_model import Script  # noqa: E402

SEATS = "sys(-131088)"   # -0x20010: port_cflat_seat_count (cflat_r2system.cpp, TARGET_PC)
CAMERA = "sys(-131089)"  # -0x20011: port_party_camera_scale (float, declared in the script's #floats)
ARRAYS = ("party", "pc", "pad", "paddown", "padrepeat", "padmode", "distance_pc", "carry_type", "carry_item",
          "carry_class", "carry_from", "client", "spot_class", "lock_class", "lift_class", "talk_class",
          "lava_class", "move_finished", "mog_letter_owaru")
ARR = r"(?:(?<![\w.$])(?:%s)|sys\(-71\))" % "|".join(ARRAYS)
# the system functions that take a pad port (cflat_r2system.cpp: getPad -5, getPadDown -11, getPadRepeat -12,
# isPad -66, getAgbPadDown -116, getPadType -236); their port is a player's seat like an array index
PADF = r"(?<![\w.$])(?:getPad|getPadDown|getPadRepeat|isPad|getAgbPadDown|getPadType)"
# a per-player literal index: `ARRAY[k]` or `padfunc(k)` (group 1 the opening, 2 the seat, 3 the closing)
LIT = re.compile(r"(%s\[|%s\()([0-7])([\])])" % (ARR, PADF))
MARK = re.compile(r"@(?:\{[^}]*\}|[\d:/]+) ?")
# a function's first line; its name may carry `$N` (a second function of the same name, cflat_dec.py)
HEAD = re.compile(r"^(?:native |virtual |builtin )?(?:__req\(\d+\) )?[\w:]+ ([\w:$]+)\(.*\)(?: = -?\d+)? \{$")
LOOP = re.compile(r"for \((\w+) = 0; \1 < 4; \1 \+= 1\) \{")


def default_cft() -> Path:
    return repo.artifacts() / "p7" / "k1" / "disc" / "dvd" / "cft"


def strip_marks(s: str) -> str:
    return MARK.sub("", s)


def indent_of(s: str) -> int:
    return len(s) - len(s.lstrip(" "))


def body_text(s: str) -> str:
    """A line without its leading location mark."""
    return strip_marks(s.strip())


# --------------------------------------------------------------------------- statements by indentation
def statements(lines: list[str], lo: int, hi: int) -> list[tuple[int, int]]:
    """The statements of the block lines[lo:hi] (one indentation level): [(start, end)) line ranges."""
    out, i = [], lo
    while i < hi:
        if not lines[i].strip():
            i += 1
            continue
        lvl = indent_of(lines[i])
        j = i + 1
        while j < hi:
            t = lines[j]
            if not t.strip():
                j += 1
                continue
            d = indent_of(t)
            if d > lvl or (d == lvl and body_text(t).startswith("}")):
                j += 1
                continue
            break
        out.append((i, j))
        i = j
    return out


def player_index(text: str, k: int) -> str:
    """text with every per-player literal index 0 as k."""
    return LIT.sub(lambda m: "%s%d%s" % (m.group(1), k, m.group(3)) if m.group(2) == "0" else m.group(0), text)


def indices(text: str) -> set[int]:
    return {int(m.group(2)) for m in LIT.finditer(text)}


def norm(lines: list[str]) -> str:
    return "\n".join(strip_marks(l).strip() for l in lines)


LONE = re.compile(r"(?<![\w.\[(])(\w+) = (\d);")
# a player's dialogue made for player N: `new EventClient(A, N)` (the towns' `client[k] = new EventClient(0, k);`:
# unwidened, players 5-8 had no dialogue in a town and stood in their talk program for ever)
CTOR = re.compile(r"(new EventClient\(\w+, )(\d)\)")


def relabel(text: str, src: int, dst: int, lone) -> str:
    """text with every per-player literal index src as dst; with `lone` True, also each `V = src;` (a statement
    assigning the player's number itself, e.g. the chalice holder's) as `V = dst;`; with "ctor", each
    `new EventClient(A, src)` as `new EventClient(A, dst)`."""
    t = LIT.sub(lambda m: "%s%d%s" % (m.group(1), dst, m.group(3)) if m.group(2) == str(src) else m.group(0), text)
    if lone is True:
        t = LONE.sub(lambda m: "%s = %d;" % (m.group(1), dst) if m.group(2) == str(src) else m.group(0), t)
    elif lone == "ctor":
        t = CTOR.sub(lambda m: "%s%d)" % (m.group(1), dst) if m.group(2) == str(src) else m.group(0), t)
    return t


def copy_group(g0: list[str], src: int, dst: int, lone, pad: str) -> list[str]:
    base = indent_of(g0[0])
    return ["    " + pad + relabel(strip_marks(l[base:]) if l.startswith(" " * base) else strip_marks(l.strip()),
                                   src, dst, lone).rstrip() for l in g0]


def unroll_block(lines: list[str], lo: int, hi: int, count: Counter, edits: list) -> None:
    """4 consecutive groups of statements, one per player 0..3 (ascending: copies for 4..7 after them,
    so player 4-7's statements run after player 3's as player 3's after player 2's) or 3..0 (descending,
    where a later statement overrides an earlier one: copies for 7..4 before them, so players 1-4 keep
    their precedence)."""
    sts = statements(lines, lo, hi)
    p = 0
    while p < len(sts):
        done = False
        # (first player, step, groups): players 0..3; 3..0; and 1..3 when player 0's statement differs
        # (e.g. `if (party[0])` then `if (party[k] && !i)` for the rest: the first found wins)
        for first, step, m in ((0, 1, 4), (3, -1, 4), (1, 1, 3)):
            for g in range(1, 9):
                if p + m * g > len(sts):
                    break
                groups = [sts[p + k * g:p + (k + 1) * g] for k in range(m)]
                text = [norm(lines[grp[0][0]:grp[-1][1]]) for grp in groups]
                if indices(text[0]) != {first}:
                    continue
                lone = next((ln for ln in (False, True, "ctor") if all(
                    text[k] == relabel(text[0], first, first + step * k, ln) and indices(text[k]) == {first + step * k}
                    for k in range(1, m))), None)
                if lone is None:
                    continue
                g0 = lines[groups[0][0][0]:groups[0][-1][1]]
                pad = " " * indent_of(g0[0])
                new = [pad + "if (%s > 4) {" % SEATS]
                for k in (range(4, 8) if step == 1 else range(7, 3, -1)):
                    new += copy_group(g0, first, k, lone, pad)
                new.append(pad + "}")
                edits.append((groups[-1][-1][1] if step == 1 else groups[0][0][0], new))
                count["unroll" if (first, m) == (0, 4) else "unroll_desc" if step == -1 else "unroll_from1"] += 1
                p += m * g
                done = True
                break
            if done:
                break
        if not done:
            # into the statement's nested blocks
            s, e = sts[p]
            if e - s > 1:
                unroll_block(lines, s + 1, e, count, edits)
            p += 1



# --------------------------------------------------------------------------- one function
def paren_pairs(s: str) -> list[tuple[int, int]]:
    """(open, close) index pairs of the round brackets in s."""
    out, st = [], []
    for i, c in enumerate(s):
        if c == "(":
            st.append(i)
        elif c == ")" and st:
            out.append((st.pop(), i))
    return out


def split_depth0(s: str, op: str) -> list[str] | None:
    """s split at `op` (&&, || or a bitwise |) where no bracket is open; None when s also holds another
    such operator, a comma, ?:, ; or an assignment at that depth, or no `op` at all."""
    out, depth, start, i = [], 0, 0, 0
    while i < len(s):
        c = s[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif depth == 0:
            two = s[i:i + 2]
            tok = two if two in ("&&", "||") else ("|" if c == "|" else None)
            if tok == op:
                out.append(s[start:i])
                i += len(op)
                start = i
                continue
            if tok or c in ",?;" or (c == "=" and s[i - 1:i] not in "=!<>" and s[i + 1:i + 2] != "="):
                return None
        i += 1
    out.append(s[start:])
    return out if len(out) > 1 else None


ASSIGN = re.compile(r"^\s*(?:@[\d:/]+ )?[\w.\[\]()-]+ (?:\|=|=) (.*);\s*$")


def widen_chains(line: str, count: Counter) -> str:
    """`E(0) && E(1) && E(2) && E(3)` (or ||, or a bitwise |) inside one bracket pair or as an assignment's
    right side -> continued to players 4-7 behind the seat count: `.. && E(3) && (S <= 4 || E(4) && .. && E(7))`,
    `.. || E(3) || (S > 4 && (E(4) || .. || E(7)))`, `.. | E(3) | (S > 4 ? E(4) | .. | E(7) : 0)`."""
    regions = sorted(paren_pairs(line), key=lambda p: p[0] - p[1])   # widest first
    m = ASSIGN.match(line)
    if m:
        regions.insert(0, (m.start(1) - 1, m.end(1)))
    for a, b in regions:
        region = line[a + 1:b]
        if SEATS in region:
            continue
        for op in ("&&", "||", "|"):
            parts = split_depth0(region, op)
            if not parts or len(parts) < 4:
                continue
            core = [strip_marks(p).strip() for p in parts]
            for i in range(len(parts) - 3):
                if indices(core[i]) != {0}:
                    continue
                if all(core[i + k] == player_index(core[i], k) and indices(core[i + k]) == {k} for k in range(1, 4)):
                    more = (" %s " % op).join(player_index(core[i], k) for k in range(4, 8))
                    ext = {"&&": "(%s <= 4 || %s)", "||": "(%s > 4 && (%s))", "|": "(%s > 4 ? %s : 0)"}[op] % (SEATS, more)
                    new = parts[:i + 4] + [" " + ext + (" " if i + 4 < len(parts) else "")] + parts[i + 4:]
                    count["chain"] += 1
                    return line[:a + 1] + op.join(new) + line[b:]
    return line



def widen_function(lines: list[str], count: Counter) -> list[str]:
    # loops over the players
    for i, l in enumerate(lines):
        m = LOOP.search(l)
        if not m:
            continue
        v = m.group(1)
        lvl = indent_of(l)
        j = i + 1
        while j < len(lines) and (not lines[j].strip() or indent_of(lines[j]) > lvl):
            j += 1
        body = "\n".join(lines[i + 1:j])
        if re.search(r"%s\[%s\]" % (ARR, re.escape(v)), body):
            lines[i] = l.replace("%s < 4;" % v, "%s < %s;" % (v, SEATS), 1)
            count["loop"] += 1
    # chains inside one expression (conditions only)
    for i, l in enumerate(lines):
        if "|" in l or "&&" in l:
            for _ in range(8):   # one chain per pass; a widened region is skipped after
                if len(LIT.findall(l)) < 4:
                    break
                new = widen_chains(l, count)
                if new == l:
                    break
                l = new
            lines[i] = l
    # else-if chains over the players
    edits: list = []
    elseif_block(lines, 0, len(lines), count, edits)
    for at, new in sorted(edits, key=lambda e: -e[0]):
        lines[at:at] = new
    # unrolled groups
    edits = []
    unroll_block(lines, 0, len(lines), count, edits)
    for at, new in sorted(edits, key=lambda e: -e[0]):
        lines[at:at] = new
    return lines


# Per-function text fixes the patterns above can't express: (function, old, new). Each must apply where
# the function exists (counted as "fix"; a fix that finds nothing in a script that has the function is an
# error, so a library change shows up).
FIXES = [
    # CarryItem's id packs the holder (a player) in bits 14-15 (SPAWN_PLAYER: `| n << 14`); 4 bits (14-17)
    # for players 5-8 (bits 16-17 are unused: the id is the item type | 512 | holder << 14)
    ("beginCarryItem", re.escape("holder_id = (id & 49152) >> 14;"), "holder_id = (id & 245760) >> 14;"),
    # the party's start formation has a case per party size 1-4 (switch (party_cnt)); 5-8 players stand
    # evenly on the 4-player formation's circle (form_dist around the point), player 1 where the
    # formation's first stands
    ("Map_First_Pos_Set",
     r"\n( +)((?:@[\d:/]+ )?\}\n +\}\n +(?:@[\d:/]+ )?setRotDirect\(form\);)",
     "\n\\1default:\n\\1    if (%s > 4) {\n\\1        setPos(mx + cos(base_form + (float)party_tmp * 6.283185 / (float)party_cnt)"
     " * form_dist, my, mz - sin(base_form + (float)party_tmp * 6.283185 / (float)party_cnt) * form_dist);\n"
     "\\1    }\n\\1    break;\n\\1\\2" % SEATS),
    # the field camera: with party_circle=scaled and 5-8 players the eye's distance from
    # the point it looks at grows with the chalice circle (sys(-0x20011), port_party_camera_scale: 1.0
    # otherwise, and then the game's own call runs unchanged)
    # which monsters a map spawns: each SPAWN has a mask of the party sizes it is for (spawn_mask bit 1, 2,
    # 4, 8 for 1-4 players, set by switch (party_cnt)); 5-8 players had no bit, so nothing spawned
    # (measured: the 8-player River Belle Path without a monster). 5-8 take the 4-player set (Q-i: the
    # game's own formulas)
    ("SPAWN_MONSTER",
     r"\n( +)(spawn_mask = spawn_mask \| 8;\n\1break;)",
     lambda m: "\n%s%s\n%sdefault:\n%sif (%s > 4) {\n%s    spawn_mask = spawn_mask | 8;\n%s}\n%sbreak;" % (
         m.group(1), m.group(2), m.group(1)[:-4], m.group(1), SEATS, m.group(1), m.group(1), m.group(1))),
    ("maincamera_ctrl",
     r"\n( +)(@[\d:/]+ )?setCamPos\(cam_b_x, cam_b_y, cam_b_z, cam_a_x, cam_a_y, cam_a_z\);",
     "\n\\1\\2if (%s > 1.0) {\n\\1    setCamPos(cam_b_x, cam_b_y, cam_b_z, cam_b_x + (cam_a_x - cam_b_x) * %s, "
     "cam_b_y + (cam_a_y - cam_b_y) * %s, cam_b_z + (cam_a_z - cam_b_z) * %s);\n\\1} else {\n"
     "\\1    setCamPos(cam_b_x, cam_b_y, cam_b_z, cam_a_x, cam_a_y, cam_a_z);\n\\1}" % ((CAMERA,) * 4)),
    # its line formation (form 11.570796: players 0-3 half a step apart along x) continued for 4-7
    ("Map_First_Pos_Set",
     r"\n( +)((?:@[\d:/]+ )?\}\n +(?:@[\d:/]+ )?form -= 10\.0;)",
     "\n\\1default:\n\\1    if (%s > 4) {\n\\1        setPos(mx - form_dist * 0.5 * (float)party_tmp, my, mz);\n"
     "\\1    }\n\\1    break;\n\\1\\2" % SEATS),
]


# A player's own message window: Player_for_Battle and EventClient (and the EventClient
# helpers, *Client*) open the battle message menu numbered by their `id`, the player's seat; menus 4-11 are
# other messages, so players 5-8 ask for 12-15 (p_menu.h GetMesMenu, TARGET_PC: none yet, so their
# messages are not shown and their waits end at once, as the game's own calls do for a missing menu).
MES_FUNCS = re.compile(r"Player_for_Battle|Client")
MES_CALL = re.compile(r"\b(dispCubeMes|waitCubeMes|closeCubeMes|setCubeMesValue|getCubeMesValue)\(id\b")


def apply_fixes(name: str, lines: list[str], count: Counter) -> list[str]:
    if MES_FUNCS.search(name):
        for i, l in enumerate(lines):
            new, n = MES_CALL.subn(lambda m: "%s((%s > 4 && id >= 4 ? id + 8 : id)" % (m.group(1), SEATS), l)
            if n:
                lines[i] = new
                count["mes"] += n
    for fn, pat, new in FIXES:
        if fn != name:
            continue
        text, n = re.subn(pat, new, "\n".join(lines))
        if not n:
            raise ValueError("%s: the fix %r found nothing" % (name, pat[:60]))
        lines = text.split("\n")
        count["fix"] += n
    return lines


IFHEAD = re.compile(r"^(\s*)(?:@[\d:/]+ )?(\} else )?if \((.*)\) \{$")
LIT0 = re.compile(r"^(\w+) = 0;$")


def branch_index(body: list[str], k: int) -> list[str]:
    """A branch body for player k: per-player indices 0 -> k, and a lone `V = 0;` (the chain's "which
    player" result) -> `V = k;`."""
    out = []
    for l in body:
        t = player_index(l, k)
        if len(body) == 1 and LIT0.match(t.strip()):
            t = t.replace("= 0;", "= %d;" % k)
        out.append(t)
    return out


def elseif_block(lines: list[str], lo: int, hi: int, count: Counter, edits: list) -> None:
    """`if (C(0)) {B(0)} else if (C(1)) {B(1)} .. else if (C(3)) {B(3)}` -> the chain continued with
    `else if (S > 4 && C(k)) {B(k)}` for k = 4..7 (no final else; bodies one level deeper)."""
    for s, e in statements(lines, lo, hi):
        heads = [i for i in range(s, e) if IFHEAD.match(lines[i]) and indent_of(lines[i]) == indent_of(lines[s])]
        last = e - 1
        while last > s and not lines[last].strip():
            last -= 1
        ok = (len(heads) == 4 and heads[0] == s and body_text(lines[last]) == "}"
              and all(IFHEAD.match(lines[h]).group(2) for h in heads[1:]))
        if ok:
            conds = [strip_marks(IFHEAD.match(lines[h]).group(3)).strip() for h in heads]
            bodies = [[strip_marks(l).strip() for l in lines[h + 1:(heads + [last])[n + 1]]] for n, h in enumerate(heads)]
            ok = indices(conds[0]) == {0} and all(
                conds[k] == player_index(conds[0], k) and bodies[k] == branch_index(bodies[0], k) for k in range(1, 4))
            if ok:
                pad = " " * indent_of(lines[s])
                new = []
                for k in range(4, 8):
                    new.append("%s} else if (%s > 4 && %s) {" % (pad, SEATS, player_index(conds[0], k)))
                    new += [pad + "    " + l for l in branch_index(bodies[0], k)]
                edits.append((last, new))
                count["elseif"] += 1
                continue
        if e - s > 1:
            elseif_block(lines, s + 1, e, count, edits)


def widen_script(text: str) -> tuple[str, dict]:
    lines = text.split("\n")
    # the camera scale is a float system value: declared with the script's own (#floats, cflat_dec.py)
    k = next((n for n, l in enumerate(lines) if l.strip() == "#floats {"), None)
    if k is None:
        k = next(n for n, l in enumerate(lines) if l.startswith("#names {"))
        lines[k:k] = ["#floats {", "    " + CAMERA, "}"]
    else:
        lines.insert(k + 1, "    " + CAMERA)
    out, per = [], {}
    i = 0
    while i < len(lines):
        m = HEAD.match(lines[i])
        if not m:
            out.append(lines[i])
            i += 1
            continue
        # the function's body: to the closing line at indent 0 ("}" possibly after a mark)
        j = i + 1
        while j < len(lines) and not (lines[j] and indent_of(lines[j]) == 0 and body_text(lines[j]).startswith("}")):
            j += 1
        count: Counter = Counter()
        body = widen_function(apply_fixes(m.group(1), lines[i + 1:j], count), count)
        if count:
            per[m.group(1)] = dict(count)
        out.append(lines[i])
        out.extend(body)
        i = j
    return "\n".join(out), per


# --------------------------------------------------------------------------- commands
def build(args) -> int:
    t0 = time.time()
    src = Path(args.cft) if args.cft else default_cft()
    out = Path(args.out) if args.out else repo.artifacts() / "p7" / "s2" / "mods"
    dst = out / "players8" / "dvd" / "cft"
    dst.mkdir(parents=True, exist_ok=True)
    (out / "players8" / "mod.toml").write_text('name = "Up to 8 players"\nversion = "1"\n', encoding="utf-8")
    names = sorted(p.stem for p in src.glob("*.cft"))
    if args.only:
        names = [n for n in names if n in args.only.split(",")]
    funcs: dict = defaultdict(Counter)
    totals: Counter = Counter()
    errors, compiled = {}, 0
    keep = Path(args.keep_text) if args.keep_text else None
    for n in names:
        try:
            text = decompile_script(Script.load(src / (n + ".cft")))
            new, per = widen_script(text)
            if keep:
                keep.mkdir(parents=True, exist_ok=True)
                (keep / (n + ".cfc")).write_text(new, encoding="utf-8", newline="\n")
            s = compile_text(new)
            (dst / (n + ".cft")).write_bytes(s.cft_bytes())
            compiled += 1
            for f, c in per.items():
                funcs[f].update(c)
                totals.update(c)
        except Exception as e:   # noqa: BLE001 (each script's failure is reported by name)
            errors[n] = "%s: %s" % (type(e).__name__, str(e)[:300])
    res = {"ok": not errors and compiled == len(names), "scripts": len(names), "compiled": compiled,
           "errors": errors, "functions": {f: dict(c) for f, c in sorted(funcs.items())}, "totals": dict(totals),
           "out": str(out), "seconds": round(time.time() - t0, 1)}
    if args.json:
        Path(args.json).write_text(json.dumps(res, indent=1), encoding="utf-8")
    print(json.dumps({k: res[k] for k in ("ok", "scripts", "compiled", "totals", "seconds")}))
    for n, e in list(errors.items())[:10]:
        print("error", n, e)
    return 0 if res["ok"] else 1


PADCALL = re.compile(r"%s\(([^()]*)\)" % PADF)


def audit(args) -> int:
    """The disc scripts' pad reads by argument (a literal 4 would mean "any pad" and read player 5
    while the second JoyBus exists), and per function of the widened scripts the per-player literal
    indices of players 0-3 without a counterpart for 4-7 (code S2's patterns left as the game's)."""
    src = Path(args.cft) if args.cft else default_cft()
    names = sorted(p.stem for p in src.glob("*.cft"))
    pad_args: Counter = Counter()
    pad_other: dict = defaultdict(list)
    left: Counter = Counter()
    left_where: dict = defaultdict(set)
    for n in names:
        text = decompile_script(Script.load(src / (n + ".cft")))
        cur = None
        for line in text.split("\n"):
            m = HEAD.match(line)
            if m:
                cur = m.group(1)
                continue
            if cur is None:
                continue
            for a in PADCALL.findall(body_text(line)):
                a = a.strip()
                pad_args[a if re.fullmatch(r"-?\d+", a) else "(computed)"] += 1
                if not re.fullmatch(r"[0-3]", a):
                    pad_other[cur].append("%s: %s" % (n, body_text(line)[:160]))
        new, _ = widen_script(text)
        per: dict = defaultdict(Counter)
        cur = None
        for line in new.split("\n"):
            m = HEAD.match(line)
            if m:
                cur = m.group(1)
                continue
            if cur:
                for x in LIT.finditer(line):
                    per[cur][int(x.group(2))] += 1
        for f, c in per.items():
            gap = c[3] - c[7]
            if gap > 0:
                left[f] += gap
                left_where[f].add(n)
    res = {"pad_args": dict(pad_args.most_common()),
           "pad_not_0_3": {f: v[:5] + (["... %d" % len(v)] if len(v) > 5 else []) for f, v in sorted(pad_other.items())},
           "left": {f: {"player4_index_gap": k, "scripts": len(left_where[f])} for f, k in left.most_common(80)},
           "left_functions": len(left)}
    if args.json:
        Path(args.json).write_text(json.dumps(res, indent=1), encoding="utf-8")
    print(json.dumps({"pad_args": res["pad_args"], "pad_not_0_3_functions": len(pad_other), "left_functions": len(left)}))
    return 0



def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build")
    b.add_argument("--cft", help="the extracted scripts (default <artifacts>/p7/k1/disc/dvd/cft)")
    b.add_argument("--out")
    b.add_argument("--only")
    b.add_argument("--keep-text", help="write each widened .cfc here (artifacts only: game data)")
    b.add_argument("--json")
    a = sub.add_parser("audit")
    a.add_argument("--cft")
    a.add_argument("--json")
    args = ap.parse_args()
    return build(args) if args.cmd == "build" else audit(args)


if __name__ == "__main__":
    sys.exit(main())
