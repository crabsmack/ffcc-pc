"""Fetch and build the netplay libraries at their pins, static, with the port's clang.

    python -I tools/p6/netlibs.py [--clean] [--jobs N] [--tests] [--json OUT]

Inputs: config/pins.toml [recomp_net] [rbengine] [recomp_ui] [recomp_net_server] (each repo, a
40-hex commit, the SHA-256 of GitHub's tarball of that commit: "pinned and
licence-checked") and [toolchain] (tools/toolchain.py: clang 23.1.5 + lld-link, CMake, Ninja).
Steps, as tools/p3/mgba.py:

1. fetch: one download per library of https://codeload.github.com/<repo>/tar.gz/<commit> into
   <artifacts>/p6/netlibs/dl/, checked against the pin (a missing sha256 prints the measured hash
   and stops: pin it first). Nothing else touches the network (no FetchContent: recomp-net's ICE,
   the only part that would fetch libjuice, is off, RNET_ENABLE_ICE=OFF);
2. extract: <artifacts>/p6/netlibs/src/<name>-<commit>/ (tarfile's "data" filter; never edited);
   a library with local patches (tools/p6/patches/<name>/*.patch, applied in name order with
   `git apply`, as
   tools/aurora/patches: no fork) is built from a copy, <artifacts>/p6/netlibs/src/<name>-<commit>-<patches
   sha>/, made once per patch set (the pristine extract stays as it is);
3. key: SHA-256 over the pins + the patches + this script's VERSION + OPTIONS + the toolchain fingerprint; the
   build lives in <artifacts>/p6/netlibs/keys/<key>/ (one CMake tree per linked library, and
   result.json); a complete key is returned as is ("cached"); one build per key at a time (the OS
   lock of tools/aurora/build.py), shared by every worker and worktree;
4. build the two libraries ffcc.exe links: recomp-net's `recomp_net` (C11, the
   session, the rollback driver, the transports, the link simulator; examples and tests off unless
   --tests) and rbengine's `retcomm_rbengine` (the tick-keyed snapshot ring and mono_ms), CMake +
   Ninja, clang for x86_64-pc-windows-msvc, Release, /MD (the port's CRT), static;
   recomp-ui and recomp-net-server are fetched and their licences read only (R11 builds them: the
   lobby host and the self-hosted server, never linked into ffcc.exe);
5. licences: each library's LICENSE read and classified (MIT expected for all four: GitHub's
   licence field said MIT for each, 2026-12-01; this reads the file itself), every compiled source's
   head scanned for a GPL/LGPL notice ("gpl_sources" must be empty); every other licence file in a
   tree is listed with its classification ("bundled": recomp-ui's third-party code) and none may be
   GPL for a linked library. tools/port/build.py checks the members it links against "objects".

--tests also builds and runs recomp-net's and rbengine's own unit tests (ctest) with this toolchain
(their pass counts in "tests"); the default build doesn't.

`--json OUT`: {"ok", "kind": "cached"|"clean"|"incremental"|"failed", "key", "dir", "seconds",
"libs": {name: {"lib", "lib_bytes", "include_dirs", "commit", "objects": {member: {"source",
"licence"}}}}, "lib_paths", "include_dirs", "defines", "system_libs", "pins": {name: {repo, commit,
sha256, tree, patches, licence, licence_file, licence_sha256, bundled}}, "licences", "gpl_sources",
"notices", "tests", "toolchain"}.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/
import repo  # noqa: E402
import toolchain  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "aurora"))
from build import Lock  # noqa: E402  (tools/aurora/build.py: the per-key OS lock)

VERSION = 1
NAMES = ("recomp_net", "rbengine", "recomp_ui", "recomp_net_server")
LINKED = {   # pin name -> (CMake target, library file, CMake options)
    "rbengine": ("retcomm_rbengine", "retcomm_rbengine.lib", {"RBE_BUILD_TESTS": "OFF"}),
    "recomp_net": ("recomp_net", "recomp_net.lib", {"RNET_ENABLE_ICE": "OFF", "RNET_BUILD_EXAMPLES": "OFF",
                                                    "RNET_BUILD_TESTS": "OFF", "RNET_BUILD_MODULE": "OFF"}),
}
TEST_OPTIONS = {"rbengine": {"RBE_BUILD_TESTS": "ON"}, "recomp_net": {"RNET_BUILD_TESTS": "ON"}}
# recomp-net on Windows (its CMakeLists: target_link_libraries ... ws2_32 iphlpapi bcrypt shell32)
SYSTEM_LIBS = ["ws2_32.lib", "iphlpapi.lib", "bcrypt.lib", "shell32.lib"]
# recomp-net tests not run by --tests: those whose code can reach past loopback (UPnP / NAT-PMP
# discovery, LAN broadcast beacons, STUN: tests stay on loopback) and one that
# uses POSIX nanosleep and doesn't compile for Windows (measured 2026-12-01: 25/26 otherwise pass)
TESTS_SKIPPED = {"host_relay_test", "lan_beacon_test", "stun_test", "session_state_multipeer_test"}
GPL_RE = re.compile(r"GNU (?:Lesser |Library |Affero )?General Public License|\b(?:L|A)?GPL-?[23]", re.I)
LICENCE_FILE_RE = re.compile(r"^(?:LICEN[SC]E|COPYING|NOTICE|UNLICENSE)(?:[._-].*)?$", re.I)


def classify_text(text: str) -> str:
    t = text[:20000]
    if GPL_RE.search(t):
        return "GPL"
    if re.search(r"Permission is hereby granted, free of charge", t) and re.search(r"MIT License|THE SOFTWARE IS PROVIDED", t):
        return "MIT"
    if re.search(r"Mozilla Public License,? (?:Version|v\.) ?2\.0", t, re.I):
        return "MPL-2.0"
    if re.search(r"Apache License,? Version 2\.0", t, re.I):
        return "Apache-2.0"
    if re.search(r"SIL OPEN FONT LICENSE", t, re.I):
        return "OFL-1.1"
    if re.search(r"This software is provided 'as-is'", t) and re.search(r"altered source versions must be plainly marked", t):
        return "Zlib"
    if re.search(r"This is free and unencumbered software released into the public domain", t):
        return "Unlicense"
    if re.search(r"Redistribution and use in source and binary forms", t):
        return "BSD"
    if re.search(r"public domain", t, re.I):
        return "public-domain"
    return "unknown"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def pin(name: str) -> dict:
    p = repo.pins().get(name)
    if not p or not re.fullmatch(r"[0-9a-f]{40}", p.get("commit", "")):
        sys.exit(f"netlibs: config/pins.toml [{name}] lacks repo / a 40-hex commit")
    return p


def fetch(name: str, p: dict) -> Path:
    owner_repo = p["repo"].removeprefix("https://github.com/")
    url = f"https://codeload.github.com/{owner_repo}/tar.gz/{p['commit']}"
    dst = repo.art("p6", "netlibs", "dl", f"{name}-{p['commit']}.tar.gz")
    if not dst.exists():
        tmp = dst.with_suffix(f".{os.getpid()}.part")   # a private temp name
        req = urllib.request.Request(url, headers={"User-Agent": "ffcc-pc-build"})
        with urllib.request.urlopen(req, timeout=120) as r, open(tmp, "wb") as f:
            shutil.copyfileobj(r, f)
        tmp.replace(dst)
        time.sleep(1.0)   # wall: pacing, not a check: one host, at least 1 s between requests
    got = sha256_file(dst)
    want = p.get("sha256")
    if not want:
        sys.exit(f"netlibs: [{name}] has no sha256; measured {got} ({dst.stat().st_size} bytes): pin it")
    if got != want:
        sys.exit(f"netlibs: {dst} has sha256 {got}, the pin [{name}] says {want}")
    return dst


def extract(name: str, tgz: Path, commit: str) -> Path:
    root = repo.art("p6", "netlibs", "src", f"{name}-{commit}")
    done = root / ".extracted"
    if not done.exists():
        with Lock(root.parent / f"{name}-{commit}.lock"):
            if not done.exists():
                shutil.rmtree(root, ignore_errors=True)
                root.mkdir(parents=True)
                with tarfile.open(tgz) as t:
                    t.extractall(root, filter="data")
                done.write_text(commit, encoding="utf-8")
    subs = [d for d in root.iterdir() if d.is_dir()]
    if len(subs) != 1:
        sys.exit(f"netlibs: {root} holds {len(subs)} top-level dirs (want GitHub's one)")
    return subs[0]


PATCH_DIR = Path(__file__).resolve().parent / "patches"


def patch_files(name: str) -> list[Path]:
    return sorted((PATCH_DIR / name).glob("*.patch"))


def patch_hashes(name: str) -> list[list[str]]:
    return [[f.name, sha256_file(f)] for f in patch_files(name)]


def patched(name: str, tree: Path, commit: str) -> Path:
    """The tree with tools/p6/patches/<name>/*.patch applied (a copy keyed by the patch set), or the
    pristine tree when there are none. A patch that doesn't apply stops the build."""
    hashes = patch_hashes(name)
    if not hashes:
        return tree
    pk = hashlib.sha256(json.dumps(hashes).encode()).hexdigest()[:12]
    root = repo.art("p6", "netlibs", "src", f"{name}-{commit}-{pk}")
    done = root / ".patched"
    if not done.exists():
        with Lock(root.parent / f"{name}-{commit}-{pk}.lock"):
            if not done.exists():
                shutil.rmtree(root, ignore_errors=True)
                dst = root / tree.name
                shutil.copytree(tree, dst)
                env = {**os.environ, "GIT_CEILING_DIRECTORIES": str(root)}   # not inside the ffcc-pc repo
                for f in patch_files(name):
                    r = subprocess.run(["git", "-c", "core.autocrlf=false", "apply", "--whitespace=nowarn", str(f)],
                                       cwd=dst, capture_output=True, text=True, env=env)
                    if r.returncode:
                        shutil.rmtree(root, ignore_errors=True)
                        sys.exit(f"netlibs: patch {f.name} does not apply to {name} {commit[:10]}: {r.stderr.strip()}")
                done.write_text(json.dumps(hashes), encoding="utf-8")
    return root / tree.name


def licences(tree: Path) -> dict:
    """The tree's own LICENSE (top level) and every other licence file in it (bundled code)."""
    top = sorted(p for p in tree.iterdir() if p.is_file() and LICENCE_FILE_RE.match(p.name))
    own = next((p for p in top if p.name.upper().startswith("LICEN")), top[0] if top else None)
    bundled = []
    for p in sorted(tree.rglob("*")):
        if p.is_file() and LICENCE_FILE_RE.match(p.name) and p != own:
            bundled.append({"file": p.relative_to(tree).as_posix(),
                            "licence": classify_text(p.read_text(encoding="utf-8", errors="replace")),
                            "sha256": sha256_file(p)})
    return {"licence": classify_text(own.read_text(encoding="utf-8", errors="replace")) if own else "missing",
            "licence_file": own.name if own else None, "licence_sha256": sha256_file(own) if own else None,
            "bundled": bundled}


def configure(tc: dict, tree: Path, build: Path, options: dict) -> subprocess.CompletedProcess:
    llvm = tc["llvm"]
    px = lambda s: Path(s).as_posix()   # noqa: E731
    cmd = [tc["cmake"]["exe"], "-S", tree, "-B", build, "-G", "Ninja",
           f"-DCMAKE_MAKE_PROGRAM={px(tc['ninja']['exe'])}", "-DCMAKE_BUILD_TYPE=Release",
           f"-DCMAKE_C_COMPILER={px(llvm['clang'])}", f"-DCMAKE_CXX_COMPILER={px(llvm['clangxx'])}",
           f"-DCMAKE_C_COMPILER_TARGET={tc['target']}", f"-DCMAKE_CXX_COMPILER_TARGET={tc['target']}",
           "-DCMAKE_LINKER_TYPE=LLD", f"-DCMAKE_RC_COMPILER={px(llvm['llvm_rc'])}", f"-DCMAKE_MT={px(llvm['llvm_mt'])}",
           f"-DCMAKE_AR={px(llvm['llvm_ar'])}", "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL",
           *[f"-D{k}={v}" for k, v in options.items()]]
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, env=toolchain.env(tc))


def objects(build: Path, tree: Path, target: str) -> dict:
    """Each object of the library -> its source (relative to the tree) and the licence its head names."""
    text = (build / "build.ninja").read_text(encoding="utf-8", errors="replace")
    out = {}
    for m in re.finditer(rf"^build (CMakeFiles/{re.escape(target)}\.dir/\S+?\.obj): C_COMPILER\S* (\S+)", text, re.M):
        src = Path(m.group(2).replace("$:", ":").replace("$ ", " "))
        member = m.group(1).removeprefix(f"CMakeFiles/{target}.dir/")
        try:
            rel = src.resolve().relative_to(tree.resolve()).as_posix()
        except ValueError:
            rel = src.as_posix()
        head = src.read_text(encoding="utf-8", errors="replace")[:4000] if src.exists() else ""
        out[member] = {"source": rel, "licence": "GPL" if GPL_RE.search(head) else "own"}
    return out


def run_tests(tc: dict, build: Path, jobs: int) -> dict:
    r = subprocess.run([tc["ninja"]["exe"], "-C", str(build), "-j", str(jobs), "-k", "0"], capture_output=True, text=True,
                       env=toolchain.env(tc))
    (build / "tests-build.log").write_text(r.stdout + r.stderr, encoding="utf-8")
    errors = sorted(set(re.findall(r"^(\S+?\.c):\d+:\d+: (?:fatal )?error: (.*)$", r.stdout + r.stderr, re.M)))
    ctest = Path(tc["cmake"]["exe"]).with_name("ctest.exe")
    r = subprocess.run([str(ctest), "--test-dir", str(build), "--output-on-failure", "--timeout", "120",
                        "-E", "^(" + "|".join(sorted(TESTS_SKIPPED)) + ")$"],
                       capture_output=True, text=True, env=toolchain.env(tc))
    (build / "ctest.log").write_text(r.stdout + r.stderr, encoding="utf-8")
    m = re.search(r"(\d+)% tests passed, (\d+) tests? failed out of (\d+)", r.stdout)
    m0 = re.search(r"100% tests passed out of (\d+)", r.stdout)
    if not m and not m0:
        return {"built": not errors, "ran": False, "compile_errors": [f"{Path(f).name}: {e}" for f, e in errors][:20],
                "log": str(build / "ctest.log")}
    total, failed = (int(m.group(3)), int(m.group(2))) if m else (int(m0.group(1)), 0)
    # a test that didn't compile is listed by ctest as Not Run (failed)
    return {"built": not errors, "ran": True, "passed": total - failed, "total": total, "log": str(build / "ctest.log"),
            "compile_errors": [f"{Path(f).name}: {e}" for f, e in errors][:20],
            "failed": re.findall(r"\d+ - (\S+) \(", r.stdout)[:40] if failed else []}


def build_key(a, pins: dict, trees: dict, tc: dict, inputs: dict, key: str) -> dict:   # cachelock: build() holds the key's Lock
    kdir = repo.art("p6", "netlibs", "keys", key, "x").parent
    result = kdir / "result.json"
    t0 = time.perf_counter()
    if result.exists() and not a.clean and not a.tests:
        rec = json.loads(result.read_text(encoding="utf-8"))
        if rec.get("ok") and all(Path(l["lib"]).exists() for l in rec["libs"].values()):
            rec.update(kind="cached", cached=True, seconds=round(time.perf_counter() - t0, 2))
            return rec
    import presence   # a compile waits while a timing run on this machine asks for quiet
    presence.compile_turn(f"p6/netlibs.py {key[:12]}")
    if a.clean:
        for n in LINKED:
            shutil.rmtree(kdir / n, ignore_errors=True)
        result.unlink(missing_ok=True)
    kdir.mkdir(parents=True, exist_ok=True)
    (kdir / "key.json").write_text(json.dumps(inputs, indent=1), encoding="utf-8")
    libs, kind, tests = {}, "incremental", {}
    for n, (target, libname, opts) in LINKED.items():
        build = kdir / n
        if not (build / "build.ninja").exists():
            kind = "clean"
            shutil.rmtree(build, ignore_errors=True)
            build.mkdir(parents=True)
            r = configure(tc, trees[n], build, opts)
            (kdir / f"{n}-configure.log").write_text(r.stdout + r.stderr, encoding="utf-8")
            if r.returncode:
                shutil.rmtree(build, ignore_errors=True)
                return {"ok": False, "kind": "failed", "error": f"{n}: configure failed ({kdir / (n + '-configure.log')})"}
        r = subprocess.run([tc["ninja"]["exe"], "-C", str(build), "-j", str(a.jobs), target],
                           capture_output=True, text=True, env=toolchain.env(tc))
        (kdir / f"{n}-build.log").write_text(r.stdout + r.stderr, encoding="utf-8")
        if r.returncode:
            return {"ok": False, "kind": "failed", "error": f"{n}: build failed ({kdir / (n + '-build.log')})"}
        lib = build / libname
        if not lib.exists():
            return {"ok": False, "kind": "failed", "error": f"{n}: {lib} not produced"}
        libs[n] = {"lib": str(lib), "lib_bytes": lib.stat().st_size, "target": target, "commit": pins[n]["commit"],
                   "include_dirs": [str(trees[n] / "include")], "objects": objects(build, trees[n], target)}
        if a.tests:
            tb = kdir / f"{n}-tests"
            if not (tb / "build.ninja").exists():
                tb.mkdir(parents=True, exist_ok=True)
                r = configure(tc, trees[n], tb, {**opts, **TEST_OPTIONS[n]})
                (kdir / f"{n}-tests-configure.log").write_text(r.stdout + r.stderr, encoding="utf-8")
            tests[n] = run_tests(tc, tb, a.jobs)
    info = {n: {"repo": pins[n]["repo"], "commit": pins[n]["commit"], "sha256": pins[n]["sha256"], "tree": str(trees[n]),
                "patches": [f for f, _ in patch_hashes(n)], **licences(trees[n])} for n in NAMES}
    gpl = sorted(f"{n}:{o['source']}" for n, l in libs.items() for o in l["objects"].values() if o["licence"] == "GPL")
    bad_lic = sorted(f"{n}: {i['licence']}" for n, i in info.items() if i["licence"] in ("GPL", "missing", "unknown"))
    bad_bundled = sorted(f"{n}:{b['file']}" for n, i in info.items() if n in LINKED for b in i["bundled"] if b["licence"] == "GPL")
    notices = [{"name": n.replace("_", "-"), "licence": info[n]["licence"], "file": str(Path(info[n]["tree"]) / info[n]["licence_file"]),
                "sha256": info[n]["licence_sha256"]} for n in LINKED]
    lic: dict[str, int] = {}
    for i in info.values():
        lic[i["licence"]] = lic.get(i["licence"], 0) + 1
    rec = {"ok": not gpl and not bad_lic and not bad_bundled and len(libs) == len(LINKED)
           and all(t.get("ran") and t.get("passed") == t.get("total") for t in tests.values()),
           "kind": kind, "cached": False, "key": key, "dir": str(kdir), "seconds": round(time.perf_counter() - t0, 1),
           "libs": libs, "lib_paths": [libs[n]["lib"] for n in LINKED],
           "include_dirs": [d for n in LINKED for d in libs[n]["include_dirs"]],
           "defines": [], "system_libs": SYSTEM_LIBS, "pins": info, "licences": lic, "gpl_sources": gpl,
           "licence_problems": bad_lic + bad_bundled, "notices": notices, "tests": tests,
           "toolchain": {"clang": tc["llvm"]["version"], **toolchain.fingerprint(tc)},
           "when": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
    if rec["ok"] and not a.tests:
        result.write_text(json.dumps(rec, indent=1), encoding="utf-8")
    return rec


def build(a) -> dict:
    tc = toolchain.ensure()
    if not tc["ok"]:
        return {"ok": False, "kind": "failed", "error": "toolchain: " + "; ".join(tc["problems"])}
    pins = {n: pin(n) for n in NAMES}
    trees = {n: patched(n, extract(n, fetch(n, pins[n]), pins[n]["commit"]), pins[n]["commit"]) for n in NAMES}
    inputs = {"version": VERSION, "pins": {n: [pins[n]["repo"], pins[n]["commit"], pins[n]["sha256"]] for n in NAMES},
              "linked": {n: [t, l, o] for n, (t, l, o) in LINKED.items()}, "toolchain": toolchain.fingerprint(tc)}
    patches = {n: patch_hashes(n) for n in NAMES if patch_files(n)}
    if patches:   # (absent when none: the unpatched key stays the one already built)
        inputs["patches"] = patches
    key = hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest()[:16]
    with Lock(repo.art("p6", "netlibs", "keys", f"{key}.lock")):
        return build_key(a, pins, trees, tc, inputs, key)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--tests", action="store_true", help="also build and run the libraries' own unit tests")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--json")
    a = ap.parse_args()
    a.jobs = max(1, min(a.jobs, 12))
    rec = build(a)
    out = json.dumps(rec, indent=1)
    if a.json:
        Path(a.json).parent.mkdir(parents=True, exist_ok=True)
        Path(a.json).write_text(out, encoding="utf-8")
    print(json.dumps({k: rec.get(k) for k in ("ok", "kind", "key", "seconds", "lib_paths", "licences", "gpl_sources",
                                              "licence_problems", "tests", "error") if k in rec}, indent=1))
    return 0 if rec["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
