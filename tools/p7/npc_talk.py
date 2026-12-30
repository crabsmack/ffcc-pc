"""Concurrent talk with merchants,
smiths and simple NPCs.

    python -I tools/p7/npc_talk.py spec SCRIPT --out SPEC     the talk observer's spec for a town script
    python -I tools/p7/npc_talk.py probe LOG [--json OUT]     a probe log (FFCC_NPC_PROBE) summarised

`spec` names, from the disc's script (tools/p7/cflat_sym.py: the class's member VAL records), the words the
talk observer (port/p7/npc_game.cpp, FFCC_NPC_PROBE / FFCC_NPC_PROBE_SPEC) watches: in every class with an
onTalk handler its prg, talk_cnt, trg, tmp_r and mes_variation; in EventClient (a player's dialogue) its
id, prg, talk_status, mes_mode and trg; the globals shop_flag, last_shopper and client[4]; the event
flags 600-855 (the NPCs' saved words, sys(-2547)[600 + my_name]).

The scripts and anything decompiled from them are game data: <artifacts> only, never git.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import time
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import repo  # noqa: E402
from cflat_cc import compile_text  # noqa: E402
from cflat_dec import decompile_script  # noqa: E402
from cflat_model import Script  # noqa: E402
from cflat_sym import Symbols  # noqa: E402

MOD_NAME = "npc_talk"   # the mod's folder under the mods dir; its mod.toml binds it to npc_talk=concurrent
VERSION = "1"
NPC_WORDS = ("prg", "talk_cnt", "trg", "tmp_r", "mes_variation")
CLIENT_WORDS = ("id", "prg", "talk_status", "mes_mode", "trg")
GLOBALS = (("shop_flag", 1), ("last_shopper", 1), ("client", 4))
EVT = range(600, 856)
# the town scripts (the 13 with NPC talk handlers)
TOWNS = ("village_0", "castle_0", "farm_0", "magic_0", "thief_0", "thief_1", "uma_1", "weapon_0", "port_0", "port_1",
         "port_2", "magmell_0", "mog_0")
TALK = re.compile(r"^native void onTalk(\w+)\(object \w+, int \w+\) = 6 \{", re.M)


def default_cft() -> Path:
    return repo.artifacts() / "p7" / "k1" / "disc" / "dvd" / "cft"


# --------------------------------------------------------------------------- the decompiled text
MARK = re.compile(r"@(?:\{[^}]*\}|[\d:/]+) ?")
# a function's first line (players_s2.py's): its name may carry `$N`
HEAD = re.compile(r"^(?:native |virtual |builtin )?(?:__req\(\d+\) )?[\w:]+ ([\w:$]+)\(.*\)(?: = -?\d+)? \{$")
CLASS = re.compile(r"^class (\w+) __info\(")
VTBL = re.compile(r"^\s+(\d+): \d+ /\* ([\w:$]+) \*/$")


def bare(line: str) -> str:
    return MARK.sub("", line).strip()


def indent_of(s: str) -> int:
    return len(s) - len(s.lstrip(" "))


def split_functions(text: str) -> list[tuple[str | None, list[str]]]:
    """The script text as segments: (function name, its lines from the head to the closing brace) or
    (None, lines between functions)."""
    lines = text.split("\n")
    out: list = []
    free: list[str] = []
    i = 0
    while i < len(lines):
        m = HEAD.match(lines[i])
        if not m:
            free.append(lines[i])
            i += 1
            continue
        if free:
            out.append((None, free))
            free = []
        j = i + 1
        while j < len(lines) and not (lines[j] and indent_of(lines[j]) == 0 and bare(lines[j]).startswith("}")):
            j += 1
        out.append((m.group(1), lines[i:j + 1]))
        i = j + 1
    if free:
        out.append((None, free))
    return out


MEMBER = re.compile(r"^    (?:int|float|object|string|var) (\w+)(?:\[\d+\])?;$")


def vtables(text: str, members: dict | None = None) -> dict[str, dict[int, str]]:
    """class -> {system index: function name} from the class declarations' vtable comments (and, into
    `members`, class -> its member names)."""
    res: dict = {}
    cur = None
    for line in text.split("\n"):
        m = CLASS.match(line)
        if m:
            cur = m.group(1)
            res[cur] = {}
            if members is not None:
                members[cur] = set()
            continue
        m = VTBL.match(line)
        if m and cur:
            res[cur][int(m.group(1))] = m.group(2)
        m = MEMBER.match(line)
        if m and cur and members is not None:
            members[cur].add(m.group(1))
        if line.startswith("}"):
            cur = None
    return res


def member_slot(text: str, cls: str, name: str) -> int:
    """The this-variable slot of member `name` in class `cls`'s declaration (arrays take their length)."""
    inside, k = False, 0
    for line in text.split("\n"):
        m = CLASS.match(line)
        if m:
            inside, k = m.group(1) == cls, 0
            continue
        if inside:
            d = re.match(r"^    (?:int|float|object|string|var) (\w+)(?:\[(\d+)\])?;$", line)
            if d:
                if d.group(1) == name:
                    return k
                k += int(d.group(2) or 1)
            elif line.startswith("}"):
                break
    raise ValueError("no member %s::%s" % (cls, name))


def block_end(lines: list[str], i: int) -> int:
    """The index of the line closing the block opened at lines[i] (the first later line at the same
    indentation that starts with `}`)."""
    d = indent_of(lines[i])
    j = i + 1
    while j < len(lines) and not (lines[j].strip() and indent_of(lines[j]) == d and bare(lines[j]).startswith("}")):
        j += 1
    return j


# --------------------------------------------------------------------------- the survey (which classes)
# a handler that does any of these is not "simple" (only messages, a shop or a smith)
STORY = re.compile(r"\b(setUC|setPRG_PCandCAM|loadCFlat|dropItem\w*|setLike|menuDisp|e_cam|\w*[Dd]irector\w*)\b")
SENDS = re.compile(r"send_class\((\d+)|mes_variation\w* = (\d+);|\.prg = (\d+);|randMes\$?\d*\(([\d, ]+)\)")
# the calls a simple handler makes (read from the 133 handlers, 2026-12-03): the message's choice (rand,
# randMes: one of its arguments into mes_variation; getLike, getCaravanEvtWord: reads), the NPC's own
# stop (cancelAnim, cancelMove, setPRG, charaLookAt), the talker's weight and window values, the
# single-player close-up (singleEventCamera: party_cnt 1 only), the GBA check, the message to the client
CALLS_OK = {"csys", "sys", "send_class", "send_int", "setPRG", "cancelMove", "cancelAnim", "rand", "singleEventCamera",
            "setCharaWeight", "setCubeMesValue", "getLike", "charaLookAt", "isPad", "getPadType", "getCaravanEvtWord",
            "randMes", "if", "switch", "while", "for", "return"}
CALL = re.compile(r"([A-Za-z_]\w*)(?:\$\d+)?\(")
SAVED = "sys(-2547)[600 + my_name]"
ASSIGN = re.compile(r"^([\w.\[\]() +-]+?) (?:[-+|&]?=) ")


def client_specials(funcs: dict[str, list[str]]) -> set[int]:
    """The message ids the players' dialogue (mainEventClient) handles by a case of its own (not the
    default path: show the message, then a shop or smith), 1000000 (the end) excepted."""
    body = funcs.get("mainEventClient", [])
    out = set()
    for i, l in enumerate(body):
        if bare(l) != "switch (prg) {":
            continue
        d = indent_of(l)
        for l2 in body[i + 1:block_end(body, i)]:
            m = re.match(r"case (\d+):$", bare(l2))
            if m and indent_of(l2) == d and int(m.group(1)) != 1000000:   # the switch's own labels
                out.add(int(m.group(1)))
    return out


def shop_npcs(text: str) -> dict[str, str]:
    """class -> "shop N" / "smith N": the client's default path opens a shop for `trg == npc_k`
    (mainEventClient), npc_k made by `npc_k = new Class(..)`."""
    made = dict((v, c) for v, c in re.findall(r"(\w+) = new (\w+)\(", MARK.sub("", text)))
    out = {}
    lines = [bare(l) for l in text.split("\n")]
    for i, l in enumerate(lines):
        m = re.match(r"(?:\} else )?if \(trg == (\w+)\) \{$", l)
        if m and i + 1 < len(lines):
            n = re.match(r"(shop|smith)Start\((\d+), ", lines[i + 1])
            if n and m.group(1) in made:
                out[made[m.group(1)]] = "%s %s" % (n.group(1), n.group(2))
    return out


def survey_script(name: str, text: str) -> dict:
    funcs = dict((n, l) for n, l in split_functions(text) if n)
    members: dict = {}
    vt = vtables(text, members)
    specials = client_specials(funcs)
    shops = shop_npcs(text)
    res = {}
    for cls in talk_classes(text):
        on = vt.get(cls, {}).get(6, "onTalk" + cls)
        body = [bare(l) for l in funcs.get(on, [])[1:-1]]
        joined = "\n".join(body)
        sends = sorted({int(x) for m in SENDS.finditer(joined) for g in m.groups() if g for x in g.split(",") if x.strip()})
        why = []
        calls = sorted({c for c in CALL.findall(joined)} - CALLS_OK)
        if calls:
            why.append("calls " + ",".join(calls))
        if re.search(r"send_class\((?!\d+,)(?!mes_variation\w*,)", joined):
            why.append("a computed message")
        if "talk_cnt += 1;" not in joined:
            why.append("no session counter")
        st = sorted(set(STORY.findall(joined)))
        if st:
            why.append("story: " + ",".join(st))
        if "moghive" in joined or cls.lower().startswith(("mog", "comog")):
            why.append("moogle house")
        sp = [m for m in sends if m in specials]
        if sp:
            why.append("dialogue case %s" % ",".join(map(str, sp)))
        # writes other than the class's own words and the NPC's saved word
        writes = []
        for l in body:
            m = ASSIGN.match(l)
            if not m:
                continue
            lhs = m.group(1)
            if lhs == SAVED or lhs in members.get(cls, ()) or lhs.startswith(("pc[target.id].", "client[target.id].")):
                continue
            writes.append(lhs)
        if writes:
            why.append("writes " + ",".join(sorted(set(writes))))
        main = vt.get(cls, {}).get(3)
        mb = [bare(l) for l in funcs.get(main, [])]
        has608 = any(l == "case 608:" and k + 1 < len(mb) and mb[k + 1] == "talk_cnt -= 1;" for k, l in enumerate(mb))
        gate = sum(1 for l in body if l == "if (talk_cnt == 0) {")
        res[cls] = {"script": name, "on_talk": on, "main": main, "shop": shops.get(cls), "sends": sends,
                    "gates": gate, "case608": has608, "out": why, "in_scope": not why}
    return res


def load(name: str, cft: Path | None = None) -> Script:
    return Script.load((cft or default_cft()) / (name + ".cft"))


def talk_classes(text: str) -> list[str]:
    """The classes with an onTalk handler (system function 6), from the decompiled text."""
    return sorted(set(TALK.findall(text)))


def spec_lines(s: Script, text: str) -> list[str]:
    sym = Symbols(s)
    out = []
    for cls in talk_classes(text) + ["EventClient"]:
        k = sym.class_by_name.get(cls)
        if k is None:
            continue
        vt = sym.classes[k]
        words = CLIENT_WORDS if cls == "EventClient" else NPC_WORDS
        idx = [str(vt.groups[vt.by_name[w]][1]) if w in vt.by_name else "-1" for w in words]
        out.append("class %s %s  # %s" % (cls, " ".join(idx), " ".join(words)))
    for g, n in GLOBALS:
        out.append("global %s %d" % (g, n))
    out.append("evt " + " ".join(str(k) for k in EVT))
    return out


# --------------------------------------------------------------------------- the patch (note §3 1-3)
def dedent4(lines: list[str]) -> list[str]:
    return [l[4:] if l.startswith("    ") else l for l in lines]


def patch_on_talk(lines: list[str], count: dict) -> list[str]:
    """T1: every `if (talk_cnt == 0) {FULL} else {WAIT}` whose FULL opens a session (talk_cnt += 1) and
    WAIT doesn't -> FULL (every talker gets the NPC's conversation through their own client); T2: the
    saved facing `tmp_r = csys(-4);` taken only by the first session."""
    i = len(lines) - 1
    while i >= 0:
        # the same as the tail of an else-if chain (a script without its .dbg decompiles so: the S2 mod's)
        if bare(lines[i]) == "} else if (talk_cnt == 0) {":
            j = block_end(lines, i)
            if j < len(lines) and bare(lines[j]) == "} else {":
                k = block_end(lines, j)
                full = [bare(l) for l in lines[i + 1:j]]
                wait = [bare(l) for l in lines[j + 1:k]]
                if (k < len(lines) and bare(lines[k]) == "}" and "talk_cnt += 1;" in full
                        and not any(l.startswith("talk_cnt +=") for l in wait)):
                    lines[i] = " " * indent_of(lines[i]) + "} else {"
                    del lines[j:k]
                    count["gate"] = count.get("gate", 0) + 1
        elif bare(lines[i]) == "if (talk_cnt == 0) {":
            j = block_end(lines, i)
            if j < len(lines) and bare(lines[j]) == "} else {":
                k = block_end(lines, j)
                full = [bare(l) for l in lines[i + 1:j]]
                wait = [bare(l) for l in lines[j + 1:k]]
                if (k < len(lines) and bare(lines[k]) == "}" and "talk_cnt += 1;" in full
                        and not any(l.startswith("talk_cnt +=") for l in wait)):
                    lines[i:k + 1] = dedent4(lines[i + 1:j])
                    count["gate"] = count.get("gate", 0) + 1
        i -= 1
    out = []
    for l in lines:
        if bare(l) == "tmp_r = csys(-4);":
            pad = " " * indent_of(l)
            out += [pad + "if (talk_cnt == 0) {", "    " + l, pad + "}"]
            count["facing"] = count.get("facing", 0) + 1
        else:
            out.append(l)
    return out


SEATS = "sys(-131088)"   # the S2 mod's seat count (players_s2.py): 8 while players 5-8 can exist
PLANT_COUNT = False      # build --plant-count (NT3's control): case 608 keeps talk_cnt (no recount, no decrement)


def recount(pad: str, slots: tuple[int, int], s2: bool) -> list[str]:
    """talk_cnt recounted from the players' dialogues: a client whose trg is this NPC and whose talk_status
    is a session's (>= 1). A conversation's end is the client's `trg.setPRG(608)` (or 1000000 after a
    shop), a state, not a queue: two ends before the NPC's main runs were one decrement (measured: the
    counter stuck at 2 after both talks ended). The ending client clears its talk_status in the same run."""
    trg, ts = slots
    out = [pad + "talk_cnt = 0;"]

    def seat(k, p):
        return [p + "if (client[%d].m$%d == csys(-6) && client[%d].m$%d >= 1) {" % (k, trg, k, ts), p + "    talk_cnt += 1;",
                p + "}"]
    for k in range(4):
        out += seat(k, pad)
    if s2:
        out.append(pad + "if (%s > 4) {" % SEATS)
        for k in range(4, 8):
            out += seat(k, pad + "    ")
        out.append(pad + "}")
    return out


def patch_main(lines: list[str], count: dict, slots: tuple[int, int], s2: bool) -> list[str]:
    """T3: `case 608:` (a conversation's end: talk_cnt -= 1, back to the saved facing, idle) goes idle only
    when the last session ends; while others remain, the NPC stays in its talk program (setPRG(9999)).
    In 608 and in `case 1000000:` (a shop's end, which already goes idle only at 0) the decrement is a
    recount (recount())."""
    i = 0
    while i < len(lines):
        b = bare(lines[i])
        if b in ("case 608:", "case 1000000:") and i + 1 < len(lines) and bare(lines[i + 1]) == "talk_cnt -= 1;":
            d = indent_of(lines[i])
            j = i + 2
            while j < len(lines) and not (lines[j].strip() and indent_of(lines[j]) <= d):
                j += 1
            body = lines[i + 2:j]
            if not body or bare(body[-1]) != "break;":
                raise ValueError("%s without a final break" % b)
            pad = " " * (d + 4)
            if b == "case 608:":
                new = [pad + "if (talk_cnt <= 0) {", pad + "    talk_cnt = 0;"] + ["    " + l for l in body[:-1]] + [
                    pad + "} else {", pad + "    setPRG(9999);", pad + "}", body[-1]]
                count["end"] = count.get("end", 0) + 1
            else:
                new = body
                count["shop_end"] = count.get("shop_end", 0) + 1
            rc = recount(pad, slots, s2)
            if PLANT_COUNT and b == "case 608:":   # NT3's control: a conversation's end lowers nothing
                rc = []
            lines[i + 1:j] = rc + new
            i += 1 + len(rc) + len(new)
            continue
        i += 1
    return lines


def patch_script(name: str, text: str, classes: set[str]) -> tuple[str, dict]:
    """The script text with the patch applied to `classes` (their onTalk and main): (text, {function: {transform: n}})."""
    vt = vtables(text)
    on_talk = {vt[c][6] for c in classes if 6 in vt.get(c, {})}
    mains = {vt[c][3] for c in classes if 3 in vt.get(c, {})}
    slots = (member_slot(text, "EventClient", "trg"), member_slot(text, "EventClient", "talk_status"))
    s2 = SEATS in text   # built on the S2 players8 mod: players 5-8's dialogues counted too
    out, per = [], {}
    for fname, lines in split_functions(text):
        if fname in on_talk or fname in mains:
            count: dict = {}
            body = lines[1:-1]
            if fname in on_talk:
                body = patch_on_talk(body, count)
            if fname in mains:
                body = patch_main(body, count, slots, s2)
            lines = [lines[0]] + body + [lines[-1]]
            if count:
                per[fname] = count
        out.extend(lines)
    return "\n".join(out), per


def function_diff(base: Script, new: Script) -> dict:
    """{"same_shape": every chunk but the functions' code equal, "differing": [function names whose code
    differs]}: the functions' code spliced back from `base` and the whole .cft compared byte for byte."""
    if len(base.funcs) != len(new.funcs):
        return {"same_shape": False, "differing": ["(function count %d -> %d)" % (len(base.funcs), len(new.funcs))]}
    differing = [base.funcs[k].sname for k in range(len(base.funcs)) if base.funcs[k].code != new.funcs[k].code]
    saved = [f.code for f in new.funcs]
    try:
        for k, f in enumerate(new.funcs):
            f.code = base.funcs[k].code
        same = new.cft_bytes() == base.cft_bytes()
    finally:
        for k, f in enumerate(new.funcs):
            f.code = saved[k]
    return {"same_shape": same, "differing": differing}


def base_cft(name: str, bases: list[Path], cft: Path | None) -> Path:
    """The script a patch starts from: the last --base mod that has it, else the disc's."""
    for b in reversed(bases):
        p = b / "dvd" / "cft" / (name + ".cft")
        if p.exists():
            return p
    return (cft or default_cft()) / (name + ".cft")


def cmd_build(a) -> int:
    global PLANT_COUNT
    PLANT_COUNT = bool(a.plant_count)
    t0 = time.time()
    cft = Path(a.cft) if a.cft else None
    bases = [Path(b) for b in (a.base or [])]
    out = Path(a.out) if a.out else repo.artifacts() / "p7" / "npc" / "mods"
    dst = out / MOD_NAME / "dvd" / "cft"
    dst.mkdir(parents=True, exist_ok=True)
    (out / MOD_NAME / "mod.toml").write_text(
        'name = "Concurrent NPC talk"\nversion = "%s"\noption = "npc_talk=concurrent"\n' % VERSION, encoding="utf-8")
    scripts, errors = {}, {}
    plant = a.plant
    for n in TOWNS:
        try:
            src = base_cft(n, bases, cft)
            base = Script.load(src)
            text = decompile_script(base)
            sv = survey_script(n, text)
            classes = {c for c, v in sv.items() if v["in_scope"]}
            if not classes:
                continue
            new_text, per = patch_script(n, text, classes)
            if plant and plant[0] == n:   # NT1's control: an untouched function edited (one literal)
                new_text = plant_edit(new_text, plant[1])
            new = compile_text(new_text)
            diff = function_diff(base, new)
            touched = sorted(per)
            extra = sorted(set(diff["differing"]) - set(touched))
            unchanged = sorted(set(touched) - set(diff["differing"]))
            if a.keep_text:
                kt = Path(a.keep_text)
                kt.mkdir(parents=True, exist_ok=True)
                (kt / (n + ".cfc")).write_text(new_text, encoding="utf-8", newline="\n")
            ok = diff["same_shape"] and not extra and not unchanged
            if ok or plant:
                (dst / (n + ".cft")).write_bytes(new.cft_bytes())
            scripts[n] = {"base": str(src), "classes": sorted(classes), "functions": per, "differing": diff["differing"],
                          "untouched_differing": extra, "touched_unchanged": unchanged, "same_shape": diff["same_shape"],
                          "functions_total": len(base.funcs), "ok": ok}
        except Exception as e:   # noqa: BLE001 (each script's failure is reported by name)
            errors[n] = "%s: %s" % (type(e).__name__, str(e)[:300])
    totals: dict = {}
    for s in scripts.values():
        for c in s["functions"].values():
            for k, v in c.items():
                totals[k] = totals.get(k, 0) + v
    res = {"ok": not errors and all(s["ok"] for s in scripts.values()), "mod": str(out / MOD_NAME), "version": VERSION,
           "bases": [str(b) for b in bases], "scripts": scripts, "errors": errors, "totals": totals,
           "classes": sum(len(s["classes"]) for s in scripts.values()),
           "untouched_identical": sum(s["functions_total"] - len(s["differing"]) for s in scripts.values()),
           "seconds": round(time.time() - t0, 1)}
    if a.json:
        Path(a.json).write_text(json.dumps(res, indent=1), encoding="utf-8")
    print(json.dumps({k: res[k] for k in ("ok", "mod", "classes", "totals", "untouched_identical", "errors", "seconds")}))
    for n, s in scripts.items():
        if not s["ok"]:
            print("NOT OK", n, "untouched differing", s["untouched_differing"], "touched unchanged", s["touched_unchanged"],
                  "same_shape", s["same_shape"])
    return 0 if res["ok"] else 1


def plant_edit(text: str, func: str) -> str:
    """NT1's planted control: the first integer literal of `func`'s first statement that has one, plus 1."""
    segs = split_functions(text)
    for k, (n, lines) in enumerate(segs):
        if n != func:
            continue
        for i in range(1, len(lines) - 1):
            s = lines[i].lstrip(" ")
            mk = MARK.match(s)
            head = " " * indent_of(lines[i]) + (mk.group(0) if mk else "")   # the location mark kept
            code = s[mk.end():] if mk else s
            m = re.search(r"(?<![\w.$-])(\d+)(?![\w.])", code)
            if m and not code.startswith(("case ", "for ")):
                lines[i] = head + code[:m.start()] + str(int(m.group(1)) + 1) + code[m.end():]
                break
        segs[k] = (n, lines)
        return "\n".join("\n".join(l) for _, l in segs)
    raise ValueError("no function " + func)


def cmd_survey(a) -> int:
    t0 = time.time()
    cft = Path(a.cft) if a.cft else None
    allr: dict = {}
    for n in TOWNS:
        allr.update({"%s:%s" % (n, c): v for c, v in survey_script(n, decompile_script(load(n, cft))).items()})
    ins = {k: v for k, v in allr.items() if v["in_scope"]}
    res = {"handlers": len(allr), "in_scope": len(ins), "shops_in_scope": sorted(k for k, v in ins.items() if v["shop"]),
           "shops_out": {k: v["out"] for k, v in allr.items() if v["shop"] and not v["in_scope"]},
           "classes": allr, "seconds": round(time.time() - t0, 1)}
    if a.json:
        Path(a.json).write_text(json.dumps(res, indent=1), encoding="utf-8")
    print(json.dumps({k: res[k] for k in ("handlers", "in_scope", "shops_in_scope", "shops_out", "seconds")}, indent=1))
    if a.verbose:
        for k, v in allr.items():
            print("%-34s %-4s %-9s gates %d 608 %d sends %-28s %s" % (k, "IN" if v["in_scope"] else "out", v["shop"] or "",
                  v["gates"], v["case608"], ",".join(map(str, v["sends"]))[:28], "; ".join(v["out"])[:110]))
    return 0


def cmd_spec(a) -> int:
    s = load(a.script, Path(a.cft) if a.cft else None)
    text = decompile_script(s)
    lines = spec_lines(s, text)
    Path(a.out).write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(l for l in lines if not l.startswith("evt")))
    return 0


def parse_probe(path: Path) -> dict:
    """The probe log as {"scripts": [(row, name)], "mes": [...], "objs": {id: [(row, cls, words, rot, x, z)]},
    "globals": {name: [(row, values)]}, "evt": {k: [(row, v)]}}."""
    res = {"scripts": [], "mes": [], "objs": defaultdict(list), "globals": defaultdict(list), "evt": defaultdict(list)}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        p = line.split()
        if len(p) < 3:
            continue
        kind, row = p[0], int(p[1])
        if kind == "S":
            res["scripts"].append((row, p[2]))
        elif kind == "M":
            res["mes"].append({"row": row, "class": p[2], "window": int(p[3]), "mode": int(p[4]),
                               "message": int(p[5]), "obj": int(p[6])})
        elif kind == "O":
            nums = p[4:]
            words, f = [int(v) for v in nums[:-3]], [float(v) for v in nums[-3:]]
            res["objs"][int(p[3])].append({"row": row, "class": p[2], "words": words, "rot": f[0], "x": f[1], "z": f[2]})
        elif kind == "G":
            res["globals"][p[2]].append((row, [int(v) for v in p[3:]]))
        elif kind == "E":
            res["evt"][int(p[3])].append((row, int(p[4])))
    return res


def cmd_probe(a) -> int:
    r = parse_probe(Path(a.log))
    print("scripts", r["scripts"])
    for m in r["mes"]:
        print("M", m)
    for g, v in r["globals"].items():
        print("G", g, v[:40])
    for k, v in sorted(r["evt"].items()):
        if len(v) > 1 or v[0][1]:
            print("E", k, v)
    for oid, v in sorted(r["objs"].items()):
        if a.cls and v[0]["class"] not in a.cls.split(","):
            continue
        print("O", oid, v[0]["class"], len(v))
        for e in v[: a.limit]:
            print("   ", e["row"], e["words"], round(e["rot"], 3), round(e["x"], 1), round(e["z"], 1))
    if a.json:
        Path(a.json).write_text(json.dumps(r, indent=1), encoding="utf-8")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("spec")
    s.add_argument("script")
    s.add_argument("--out", required=True)
    s.add_argument("--cft")
    b = sub.add_parser("build")
    b.add_argument("--cft")
    b.add_argument("--base", action="append", help="a mod folder (repeatable, in load order) whose scripts the patch "
                   "starts from instead of the disc's (the S2 players8 mod at 8 players; another script mod)")
    b.add_argument("--out")
    b.add_argument("--keep-text")
    b.add_argument("--plant", nargs=2, metavar=("SCRIPT", "FUNCTION"), help="NT1's control: one literal of an untouched function changed")
    b.add_argument("--plant-count", action="store_true", help="NT3's control: a conversation's end lowers no counter")
    b.add_argument("--json")
    v = sub.add_parser("survey")
    v.add_argument("--cft")
    v.add_argument("--json")
    v.add_argument("--verbose", action="store_true")
    p = sub.add_parser("probe")
    p.add_argument("log")
    p.add_argument("--cls")
    p.add_argument("--limit", type=int, default=60)
    p.add_argument("--json")
    a = ap.parse_args()
    return {"spec": cmd_spec, "probe": cmd_probe, "survey": cmd_survey, "build": cmd_build}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
