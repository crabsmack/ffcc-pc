"""Mog in multiplayer, the script mod.

    python -I tools/p7/mog_s2.py build [--out DIR] [--only a,b] [--with-s2] [--keep-text DIR] [--json OUT]
    python -I tools/p7/mog_s2.py audit [--json OUT]

In single player the scripts make Mog: INIT_PARTY puts work 8 and character 915 in party seat 1 (on the
stages whose script lets him in: `K <= 13 || bcomogenter`), the party class's start (beginPlayer_for_Battle)
takes the partner branch for seat 1 (model 915, his radii and animations, the partner flags), and a few
handlers treat seat 1's object as Mog (the chalice he carries presses no foot switch, ...). Every one of
those tests `sys(-118)`, the single mode. This tool gives multiplayer the same for the Mog seat, a new
system value `sys(-131090)` (-0x20012, game/src/cflat_r2system.cpp: port_mog_script_seat, -1 unless
mog_multiplayer is on in a multiplayer stage), so the mod runs the game's own code wherever the option is
off or the stage is single player.

Transforms (each counted per function in the report):
  init      INIT_PARTY's single-mode block `if (sys(-118)) { if (K <= 13 || bcomogenter) {seat 1 = Mog}
            else {...} }` mirrored for multiplayer: `if (!sys(-118) && M >= 0) { if (K <= 13 || bcomogenter)
            { wmBackupParams[M] = 8; party[M] = 915; } else { wmBackupParams[M] = -1; party[M] = 0; } }`
            (M = sys(-131090)); seats 2-3 untouched (they are players in multiplayer)
  players   party_cnt counts Mog, as in single player (its sums over `party[i]`, the camera's centre, the
            formations and the counts compared with it all see him), but where it stands for the number of
            players it becomes `(party_cnt - P)`, P = sys(-131091) (-0x20013: port_mog_counted, 1 while
            Mog's seat holds him in multiplayer, else 0): `X * party_cnt` (gil and treasure amounts), the
            party-size tests `party_cnt == / > / < literal` (puzzle and event variants), SPAWN_MONSTER's
            `switch (party_cnt)` (the monster set by party size); never a division by it or a comparison with
            a count (first measured the other way: party_cnt without Mog put the camera's centre off the map,
            its sum over party[] divided by one member too few). The letters after a boss are counted by players
            too (LETTERS; a player's report of 2026-12-30: "the mailmoogle wouldn't leave after reading the
            letters"): Mog gets and reads none, and single player's `party_cnt - sys(-118)` took him out there only
  copy      a statement `if (C) {B}` (no else) whose condition tests the single mode (`sys(-118)`) together
            with seat 1 (`id == 1`, `[1]`), in the condition or its body: a copy after it for the Mog seat,
            `sys(-118)` -> `(!sys(-118) && M >= 0)`, seat 1 -> M (location marks dropped from the copy)
  negated   `if (!(C)) {B}` with C as above -> `if (!(C) && !(C'))` (C' the copy's condition)
  tally     `if (sys(-118)) { V += 1; }` (single mode counting Mog into a tally compared with party_cnt: the
            opening's "every player has read his letter" waits for party_cnt) -> followed by
            `if (!sys(-118)) { V += P; }` (measured: without it the 2-player + Mog opening never ended)
  comog the moogle house's Mog (mog_0's CoMogri, whom single player talks to and
            paints) made for a multiplayer party with a Mog seat too, the paint mode hiding and showing every
            player, and the talk's camera given back with more than one player (comog() below; --comog-plant
            KIND leaves one kind out: the controls)

--with-s2 applies tools/p7/players_s2.py's widening first (the scripts for players 5-8; 4 players +
Mog, variant b). The scripts' text and the mod are game data: artifacts only, never git. The mod:
DIR/mog/dvd/cft/<name>.cft (default DIR <artifacts>/p7/mog/mods, or .../mods-s2 with --with-s2).

`audit`: the classes of script sites that see one more party member in multiplayer (§2.2 "The audit is
the cost"), counted over the disc's 132 scripts: the single-mode reads (all, and those with seat 1),
the partner flag's reads (`bpartner`, `c_flag & 8388608`: Mog's own code, mirrored by the partner branch),
party_cnt's reads, the per-player loops over 4 and how each loop's body tells Mog apart (by the partner
flag, by work 8, by the single mode, or not at all), and what this tool changes.

JSON (build): {"ok", "scripts", "compiled", "errors", "functions": {name: {transform: n}}, "totals",
"skipped": [script:function: why], "out"}.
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
import players_s2 as s2  # noqa: E402

MOG = "sys(-131090)"   # -0x20012: port_mog_script_seat (cflat_r2system.cpp, TARGET_PC)
SINGLE = "sys(-118)"
SINGLE_POS = re.compile(r"(?<!!)sys\(-118\)")   # a single-mode test (not multiplayer's `!sys(-118)`)
SEAT1 = re.compile(r"\[1\]|(?<![\w.])id == 1\b|\.id == 1\b")
IFHEAD = re.compile(r"^(\s*)(?:@[\d:/]+ )?if \((.*)\) \{$")
INC1 = re.compile(r"^(\w+) \+= 1;$")
OTHER_SEATS = re.compile(r"(?:party|pc|sys\(-71\)|carry_\w+|client|distance_pc)\[[23]\]")
MOGENTER = re.compile(r"^(\s*)(?:@[\d:/]+ )?if \((\d+ <= 13 \|\| bcomogenter)\) \{$")


def body_text(s: str) -> str:
    return s2.body_text(s)


def to_mog(text: str) -> str:
    """Seat 1 -> the Mog seat, the single mode -> multiplayer with a Mog seat."""
    t = re.sub(r"\[1\]", "[%s]" % MOG, text)
    t = re.sub(r"(?<![\w])((?:target\.)?id) == 1\b", r"\1 == %s" % MOG, t)
    return t.replace(SINGLE, "(!%s && %s >= 0)" % (SINGLE, MOG))


def init_party(lines: list[str], count: Counter) -> list[str]:
    """INIT_PARTY: the multiplayer mirror of the single-mode Mog block, and party_cnt without him."""
    sts = s2.statements(lines, 0, len(lines))
    done = False
    for s, e in sts:
        if body_text(lines[s]) != "if (%s) {" % SINGLE or s + 1 >= e:
            continue
        m = MOGENTER.match(lines[s + 1])
        if not m or not any("sys(-71)[1] = 8;" in l for l in lines[s:e]):
            continue
        pad = " " * s2.indent_of(lines[s])
        new = [pad + "if (!%s && %s >= 0) {" % (SINGLE, MOG),
               pad + "    if (%s) {" % m.group(2),
               pad + "        sys(-71)[%s] = 8;" % MOG,
               pad + "        party[%s] = 915;" % MOG,
               pad + "    } else {",
               pad + "        sys(-71)[%s] = -1;" % MOG,
               pad + "        party[%s] = 0;" % MOG,
               pad + "    }",
               pad + "}"]
        lines[e:e] = new
        count["init"] += 1
        done = True
        break
    if not done:
        count["init_absent"] += 1   # a script whose single player has no Mog (the festival): none here either
    return lines


PLAYERS = "(party_cnt - sys(-131091))"   # -0x20013: port_mog_counted
# the reads of party_cnt that stand for the number of players (the "players" transform above)
CNT_MUL = re.compile(r"(?<![\w.])(\* ?)party_cnt\b")
LETTERS = re.compile(r"\b(mog_letter_(?:finished|saiyou_cnt) (?:==|<|>=) )party_cnt\b")
SINGLE_LESS = re.compile(r"(?<![\w.])party_cnt - sys\(-118\)")   # none may be left: it waits for Mog in multiplayer
CNT_CMP = re.compile(r"(?<![\w.])party_cnt( (?:==|>|<|!=|>=|<=) -?\d+\b)")


def players(name: str, lines: list[str], count: Counter) -> None:
    for i, l in enumerate(lines):
        if "party_cnt" not in l or PLAYERS in l:
            continue
        new, n1 = CNT_MUL.subn(lambda m: m.group(1) + PLAYERS, l)
        new, n2 = CNT_CMP.subn(lambda m: PLAYERS + m.group(1), new)
        n3 = 0
        if name == "SPAWN_MONSTER" and "switch (party_cnt) {" in new:
            new, n3 = new.replace("switch (party_cnt) {", "switch %s {" % PLAYERS), 1
        new, n4 = LETTERS.subn(lambda m: m.group(1) + PLAYERS, new)
        if SINGLE_LESS.search(new):
            raise ValueError("%s: single player's count without Mog, not made for multiplayer: %s" % (name, body_text(new)))
        if n1 + n2 + n3 + n4:
            lines[i] = new
            count["players"] += n1 + n2 + n3
            count["letters"] += n4


def copies(lines: list[str], lo: int, hi: int, count: Counter, skipped: list, name: str) -> list[tuple[int, list[str]]]:
    """The single-mode seat-1 statements of lines[lo:hi] and their Mog copies (insertions (at, lines))."""
    out = []
    for s, e in s2.statements(lines, lo, hi):
        m = IFHEAD.match(lines[s])
        cond = m.group(2) if m else ""
        stmt = "\n".join(body_text(l) for l in lines[s:e])
        inner = [body_text(l) for l in lines[s + 1:e - 1]]
        if m and cond == SINGLE and len(inner) == 1 and INC1.match(inner[0]) and e - s == 3:
            # single mode counts Mog into a tally compared with party_cnt (the opening's "every player has
            # read his letter": `if (sys(-118)) { personal_shot_loop += 1; }`); the Mog seat counts him the same
            pad = " " * s2.indent_of(lines[s])
            out.append((e, [pad + "if (!%s) {" % SINGLE, pad + "    %s += sys(-131091);" % INC1.match(inner[0]).group(1),
                            pad + "}"]))
            count["tally"] += 1
            continue
        if m and SINGLE_POS.search(cond) and SEAT1.search(stmt) and MOG not in stmt:
            if any(body_text(l).startswith("} else") for l in lines[s + 1:e] if s2.indent_of(l) == s2.indent_of(lines[s])):
                skipped.append("%s: an else branch (%s)" % (name, body_text(lines[s])[:80]))
            elif cond.startswith("!(") and cond.endswith(")") and s2.split_depth0(cond, "&&") is None:
                lines[s] = lines[s].replace("if (%s) {" % cond, "if (%s && %s) {" % (cond, to_mog(cond)), 1)
                count["negated"] += 1
            else:
                pad = " " * s2.indent_of(lines[s])
                # seats 2-3 are players in multiplayer: a statement of the body that clears or sets them
                # (map jumps reset seats 1-3 in single player) stays out of the copy (whole statements)
                keep = [lines[s]]
                for bs, be in s2.statements(lines, s + 1, e):
                    if OTHER_SEATS.search(" ".join(body_text(l) for l in lines[bs:be])) and \
                            s2.indent_of(lines[bs]) > s2.indent_of(lines[s]):
                        count["copy_dropped_seat23"] += 1
                        continue
                    keep += lines[bs:be]
                new = [pad + to_mog(s2.strip_marks(l[len(pad):] if l.startswith(pad) else l.strip())).rstrip()
                       for l in keep]
                out.append((e, new))
                count["copy"] += 1
            continue
        if e - s > 1:
            out += copies(lines, s + 1, e, count, skipped, name)
    return out


# Per-function fixes (function, pattern, replacement); each must apply where the function exists.
FIXES: list = []


def mog_function(name: str, lines: list[str], count: Counter, skipped: list) -> list[str]:
    for fn, pat, new in FIXES:
        if fn == name:
            text, n = re.subn(pat, new, "\n".join(lines))
            if not n:
                raise ValueError("%s: the fix %r found nothing" % (name, pat[:60]))
            lines = text.split("\n")
            count["fix"] += n
    if name == "INIT_PARTY":   # its seat-1 blocks set seats 2-3 too: the mirror above, never a copy
        return init_party(lines, count)
    players(name, lines, count)
    edits = copies(lines, 0, len(lines), count, skipped, name)
    for at, new in sorted(edits, key=lambda x: -x[0]):
        lines[at:at] = new
    return lines


MARKS = r"(?:@[\d:/]+ )?"
# comog: the moogle house's Mog (class CoMogri, mog_0 only), whom single player paints
COMOG_MAKE = re.compile(r"^(\s*)(%s)if \(sys\(-118\) && (sys\(-455\)\[23\] > 0)\) \{$" % MARKS)
COMOG_HIDE = re.compile(r"^(\s*)(%s)pc\[0\]\.setUpdate\(global_char_update\);$" % MARKS)
COMOG_SHOW = re.compile(r"^(\s*)(%s)pc\[temp\]\.setUpdate\(3 \| global_char_update\);$" % MARKS)
COMOG_CAM = re.compile(r"^(\s*)(%s)singleEventCameraEnd\(\);$" % MARKS)


def comog(text: str, count: Counter) -> str:
    """The moogle house's Mog in multiplayer. Single player makes him, CoMogri, only in single mode
    (`if (sys(-118) && sys(-455)[23] > 0)`, the event work Mog's first road event sets); a talk with him offers
    the paint mode (sysControl 14; the talker's EventClient, prg 66). For a multiplayer party with a Mog seat:
      make    he is made where single player makes him: `(sys(-118) || M >= 0) && ...`
      hide    the paint mode hides the player in front of him, pc[0] (single player's only player): the painter
              pc[id] instead (the same object in single player), and in multiplayer the other players too
      show    its end shows pc[temp] (the painter) again: in multiplayer every player
      camera  a talk ended without painting (CoMogri prg 608) restores the field's camera with
              singleEventCameraEnd(), which acts in single mode or with one player only: in multiplayer too
    Each must apply exactly where expected (mog_0 has one of each), else the build fails. The controls
    (--comog-plant KIND,..; mog_tests.py's paint controls) leave a kind's original line in place."""
    if "class CoMogri " not in text:
        return text
    lines = text.split("\n")
    out: list[str] = []
    fn = None
    found: Counter = Counter()
    for line in lines:
        h = s2.HEAD.match(line)
        if h:
            fn = h.group(1)
        planted = [k for k, rx, f in (("make", COMOG_MAKE, "director"), ("hide", COMOG_HIDE, "mainEventClient"),
                                      ("show", COMOG_SHOW, "mainCoMogri"), ("camera", COMOG_CAM, "mainCoMogri"))
                   if k in COMOG_PLANT and fn == f and rx.match(line)]
        if planted:
            out.append(line)
            found[planted[0]] += 1
            count["comog_planted_" + planted[0]] += 1
            continue
        m = COMOG_MAKE.match(line)
        if m and fn == "director":
            out.append("%s%sif ((%s || %s >= 0) && %s) {" % (m.group(1), m.group(2), SINGLE, MOG, m.group(3)))
            found["make"] += 1
            continue
        m = COMOG_HIDE.match(line)
        if m and fn == "mainEventClient":
            pad = m.group(1)
            out.append("%s%spc[id].setUpdate(global_char_update);" % (pad, m.group(2)))
            for k in range(4):
                out.append("%sif (!%s && party[%d] && id != %d) {" % (pad, SINGLE, k, k))
                out.append("%s    pc[%d].setUpdate(global_char_update);" % (pad, k))
                out.append("%s}" % pad)
            found["hide"] += 1
            continue
        m = COMOG_SHOW.match(line)
        if m and fn == "mainCoMogri":
            pad = m.group(1)
            out.append(line)
            for k in range(4):
                out.append("%sif (!%s && party[%d]) {" % (pad, SINGLE, k))
                out.append("%s    pc[%d].setUpdate(3 | global_char_update);" % (pad, k))
                out.append("%s}" % pad)
            found["show"] += 1
            continue
        m = COMOG_CAM.match(line)
        if m and fn == "mainCoMogri":
            pad = m.group(1)
            out.append(line)
            out.append("%sif (!%s && party_cnt != 1 && cam_flag == 0) {" % (pad, SINGLE))
            out.append("%s    screenCrossFade(5, 0.0, 0.0, 0.0);" % pad)
            out.append("%s    cam_flag = 1;" % pad)
            out.append("%s}" % pad)
            found["camera"] += 1
            continue
        out.append(line)
    want = {"make": 1, "hide": 1, "show": 1, "camera": 1}
    if dict(found) != want:
        raise ValueError("comog: expected %s, found %s" % (want, dict(found)))
    for k, v in found.items():
        if k not in COMOG_PLANT:
            count["comog_" + k] += v
    return "\n".join(out)


COMOG_PLANT: set[str] = set()


def mog_script(text: str, skipped: list) -> tuple[str, dict]:
    comog_count: Counter = Counter()
    text = comog(text, comog_count)
    lines = text.split("\n")
    out, per, i = [], {}, 0
    while i < len(lines):
        m = s2.HEAD.match(lines[i])
        if not m:
            out.append(lines[i])
            i += 1
            continue
        j = i + 1
        while j < len(lines) and not (lines[j] and s2.indent_of(lines[j]) == 0 and body_text(lines[j]).startswith("}")):
            j += 1
        count: Counter = Counter()
        body = mog_function(m.group(1), lines[i + 1:j], count, skipped)
        if count:
            per[m.group(1)] = dict(count)
        out.append(lines[i])
        out.extend(body)
        i = j
    if comog_count:
        per["CoMogri"] = dict(comog_count)
    return "\n".join(out), per


def default_out(with_s2: bool) -> Path:
    return repo.artifacts() / "p7" / "mog" / ("mods-s2" if with_s2 else "mods")


def build(args) -> int:
    t0 = time.time()
    src = Path(args.cft) if args.cft else s2.default_cft()
    out = Path(args.out) if args.out else default_out(args.with_s2)
    dst = out / "mog" / "dvd" / "cft"
    dst.mkdir(parents=True, exist_ok=True)
    (out / "mog" / "mod.toml").write_text('name = "Mog in multiplayer%s"\nversion = "1"\n' % (
        " (with up to 8 players)" if args.with_s2 else ""), encoding="utf-8")
    names = sorted(p.stem for p in src.glob("*.cft"))
    if args.only:
        names = [n for n in names if n in args.only.split(",")]
    funcs: dict = defaultdict(Counter)
    totals: Counter = Counter()
    errors, compiled, skipped = {}, 0, []
    keep = Path(args.keep_text) if args.keep_text else None
    for n in names:
        try:
            text = decompile_script(Script.load(src / (n + ".cft")))
            if args.with_s2:
                text, _ = s2.widen_script(text)
            sk: list = []
            new, per = mog_script(text, sk)
            skipped += ["%s:%s" % (n, x) for x in sk]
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
           "skipped": skipped, "with_s2": bool(args.with_s2), "out": str(out), "seconds": round(time.time() - t0, 1)}
    if args.json:
        Path(args.json).write_text(json.dumps(res, indent=1), encoding="utf-8")
    print(json.dumps({k: res[k] for k in ("ok", "scripts", "compiled", "totals", "seconds")} | {"skipped": len(skipped)}))
    for n, e in list(errors.items())[:10]:
        print("error", n, e)
    return 0 if res["ok"] else 1


# --------------------------------------------------------------------------- the audit
PARTNER = re.compile(r"\bbpartner\b|c_flag & 8388608")
LOOP = re.compile(r"for \((\w+) = 0; \1 < 4; \1 \+= 1\) \{")


def audit(args) -> int:
    """Counts the classes of script sites that see the Mog seat in multiplayer (each by function)."""
    src = Path(args.cft) if args.cft else s2.default_cft()
    names = sorted(p.stem for p in src.glob("*.cft"))
    cls: dict[str, Counter] = defaultdict(Counter)
    where: dict[str, set] = defaultdict(set)
    changed: Counter = Counter()
    skipped: list = []
    loops_by_guard: Counter = Counter()
    for n in names:
        text = decompile_script(Script.load(src / (n + ".cft")))
        lines = text.split("\n")
        cur = None
        for k, line in enumerate(lines):
            m = s2.HEAD.match(line)
            if m:
                cur = m.group(1)
                continue
            if cur is None:
                continue
            b = body_text(line)
            hits = []
            if SINGLE in b:
                hits.append("single_read")
                if SEAT1.search(b):
                    hits.append("single_with_seat1")
            if PARTNER.search(b):
                hits.append("partner_flag")
            if re.search(r"\bparty_cnt\b", b):
                hits.append("party_cnt")
            lm = LOOP.search(b)
            if lm:
                v = lm.group(1)
                lvl = s2.indent_of(line)
                j = k + 1
                while j < len(lines) and (not lines[j].strip() or s2.indent_of(lines[j]) > lvl):
                    j += 1
                body = "\n".join(body_text(x) for x in lines[k + 1:j])
                if re.search(r"(?:party|pc|sys\(-71\)|distance_pc|carry_\w+|client)\[%s\]" % re.escape(v), body):
                    hits.append("player_loop")
                    if PARTNER.search(body):
                        g = "partner_flag"
                    elif re.search(r"sys\(-71\)\[%s\] < 8|== 8\b" % re.escape(v), body):
                        g = "work_8"
                    elif SINGLE in body:
                        g = "single_mode"
                    elif re.search(r"\b915\b", body):
                        g = "character_915"
                    else:
                        g = "none"
                    loops_by_guard[g] += 1
                    cls["player_loop_" + g][cur] += 1
                    where["player_loop_" + g].add(n)
            for h in hits:
                cls[h][cur] += 1
                where[h].add(n)
        _, per = mog_script(text, skipped)
        for f, c in per.items():
            changed.update(c)
    res = {"classes": {k: {"sites": sum(c.values()), "functions": len(c), "scripts": len(where[k]),
                           "top": dict(c.most_common(12))} for k, c in sorted(cls.items())},
           "player_loops_by_guard": dict(loops_by_guard), "transforms": dict(changed),
           "skipped": skipped[:40], "skipped_count": len(skipped), "scripts": len(names)}
    if args.json:
        Path(args.json).write_text(json.dumps(res, indent=1), encoding="utf-8")
    print(json.dumps({"scripts": len(names), "sites": {k: v["sites"] for k, v in res["classes"].items()},
                      "player_loops_by_guard": res["player_loops_by_guard"], "transforms": res["transforms"],
                      "skipped": len(skipped)}))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build")
    b.add_argument("--cft", help="the extracted scripts (default <artifacts>/p7/k1/disc/dvd/cft)")
    b.add_argument("--out")
    b.add_argument("--only")
    b.add_argument("--with-s2", action="store_true", help="players_s2.py's widening first (4 players + Mog)")
    b.add_argument("--keep-text", help="write each .cfc here (artifacts only: game data)")
    b.add_argument("--comog-plant", default="", help="the controls: comog kinds (make, hide, show, camera) left out")
    b.add_argument("--json")
    a = sub.add_parser("audit")
    a.add_argument("--cft")
    a.add_argument("--json")
    args = ap.parse_args()
    if args.cmd == "build" and args.comog_plant:
        COMOG_PLANT.update(k for k in args.comog_plant.split(",") if k)
    return build(args) if args.cmd == "build" else audit(args)


if __name__ == "__main__":
    sys.exit(main())
