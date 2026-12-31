"""The port's options registry, read from port/options.cpp's kOptions table as text.

The exe is the registry's owner (`ffcc.exe --options`, tools/port/run.py --options); this reads the
same rows without building or running anything, for tools that need them before an exe exists:
play.py's defaults, run.py's and corpus.py's --option checks. tools/port/options_tests.py checks
that this parse equals the exe's own listing.

    registry()                    {name: {"group", "class", "values", "off", "play_default", "play_if",
                                   "env", "path", "needs", "desc", "experimental"}}
    parse(["NAME=VALUE", ..])     {name: value}, every name and value checked (OptionError)
    env_of({name: value})         {env var: value} for the exe (values that are off are left out)
    play_values(user_dir, over)   play's effective values: each option's play default (applied only
                                   when its play_if path exists under user_dir), then `over`
"""
from __future__ import annotations

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REGISTRY = ROOT / "port" / "options.cpp"
# needs and desc (the launcher's columns) may be left out of a row: both "" then; so may
# experimental (the values release 1 ships as experimental: [] then)
ROW = re.compile(r'^\s*\{"([a-z0-9_]+)",\s*"([a-z_]+)",\s*"([a-z_]+)",\s*"([^"]*)",\s*"([^"]*)",\s*"([^"]*)",'
                 r'\s*"(FFCC_[A-Z0-9_]+)",\s*(true|false)(?:,\s*"([^"]*)")?(?:,\s*"([^"]*)")?(?:,\s*"([^"]*)")?\},',
                 re.M)


class OptionError(Exception):
    pass


def span(part: str) -> list[str]:
    """"100..0" is every number from the first to the last, as port/options.cpp's split reads it."""
    a, dots, b = part.partition("..")
    if not (dots and a.isdigit() and b.isdigit()):
        return [part]
    a, b = int(a), int(b)
    return [str(n) for n in (range(a, b - 1, -1) if b < a else range(a, b + 1))]


def registry(path: Path = REGISTRY) -> dict[str, dict]:
    text = path.read_text(encoding="utf-8")
    body = text[text.index("kOptions[]"):]
    body = body[:body.index("};")]
    out = {}
    for name, group, cls, values, play, play_if, env, is_path, needs, desc, exp in ROW.findall(body):
        vals = [v for part in values.split("|") for v in span(part)]
        out[name] = {"group": group, "class": cls, "values": vals, "off": vals[0], "play_default": play,
                     "play_if": play_if, "env": env, "path": is_path == "true", "needs": needs, "desc": desc,
                     "experimental": exp.split("|") if exp else []}
    if not out:
        raise OptionError(f"{path}: no options parsed from kOptions")
    return out


def check(name: str, value: str, reg: dict[str, dict]) -> None:
    o = reg.get(name)
    if o is None:
        raise OptionError(f"unknown option {name!r} (the registry, port/options.cpp, has {', '.join(sorted(reg))})")
    if value in o["values"]:
        return
    if o["path"]:
        p = Path(value)
        if not p.is_absolute():
            raise OptionError(f"option {name}={value}: a directory must be an absolute path")
        if not p.is_dir():
            raise OptionError(f"option {name}={value}: no such directory")
        return
    raise OptionError(f"option {name}={value}: not one of {'/'.join(o['values'])}")


def parse(items: list[str] | None, reg: dict[str, dict] | None = None) -> dict[str, str]:
    reg = reg if reg is not None else registry()
    out: dict[str, str] = {}
    for kv in items or []:
        name, eq, value = kv.partition("=")
        if not eq or not name or not value:
            raise OptionError(f"--option {kv!r}: want NAME=VALUE")
        check(name, value, reg)
        if name in out and out[name] != value:
            raise OptionError(f"--option {name} given twice ({out[name]!r}, {value!r})")
        out[name] = value
    return out


def env_of(values: dict[str, str], reg: dict[str, dict] | None = None) -> dict[str, str]:
    reg = reg if reg is not None else registry()
    return {reg[n]["env"]: v for n, v in values.items() if v != reg[n]["off"]}


def controls_on(env: dict[str, str], reg: dict[str, dict] | None = None) -> list[str]:
    """The controls-class options (gameplay: a game the oracle never ran) this run env turns on, as NAME=VALUE
    (b573: such a run's game leaves the oracle's when the option first acts)."""
    reg = reg if reg is not None else registry()
    return [f"{n}={env[o['env']]}" for n, o in reg.items()
            if o["class"] == "controls" and env.get(o["env"], o["off"]) not in ("", o["off"])]


def play_values(user_dir: Path, over: dict[str, str] | None = None, reg: dict[str, dict] | None = None) -> dict[str, str]:
    """Play's effective options: each option's play default, applied only when its
    play_if path (relative to play's user dir) exists, else off; then the --option overrides."""
    reg = reg if reg is not None else registry()
    out = {}
    for n, o in reg.items():
        cond = o["play_if"]
        out[n] = o["play_default"] if not cond or (Path(user_dir) / cond).exists() else o["off"]
    out.update(over or {})
    return out


def from_stdout(text: str) -> dict:
    """The JSON `ffcc.exe --options` printed (after the exe's `[port] mem1 ...` line)."""
    import json
    i = text.find("{")
    if i < 0:
        raise OptionError("no JSON in the exe's --options output")
    return json.loads(text[i:])
