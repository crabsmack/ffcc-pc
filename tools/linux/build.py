"""Build the Linux port in WSL: `ffcc`, an x86_64-linux-gnu ELF on Ubuntu 24.04's glibc.

    python -I tools/linux/build.py [--worker NAME] [--jobs N] [--no-windows] [--link-anyway] [--json OUT]

Steps: tools/linux/env.py's distro (checked, not built here: run env.py once); the Windows release
build of the same worker (tools/port/build.py --worker NAME --release: it materializes the overlay
of the excluded files, the fallback SDK headers and the native GBA programs' wasm2c C, which the
Linux build compiles as they are; --no-windows reuses the last one); [linux.packages] fetched and
SHA-256 checked into <artifacts>/linux/dl/; then tools/linux/inwsl.py inside the distro (Aurora,
mGBA, the port; see its docstring). Output: <artifacts>/linux/port/<worker>/bin/ffcc (+ ffcc.map)
and result.json. --jobs (default 4) bounds every compile in WSL (the machine is shared).
"""
from __future__ import annotations

import json
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/
sys.path.insert(0, str(Path(__file__).resolve().parent))       # tools/linux/
import env  # noqa: E402
import repo  # noqa: E402

sys.path.append(str(Path(__file__).resolve().parents[1] / "p8"))
import secp256k1  # noqa: E402  (tools/p8/secp256k1.py)

ROOT = repo.ROOT


def arg(argv: list[str], name: str, default: str | None = None) -> str | None:
    return argv[argv.index(name) + 1] if name in argv else default


def main(argv: list[str]) -> int:
    worker = arg(argv, "--worker", repo.checkout_worker("lnx"))
    jobs = int(arg(argv, "--jobs", "4"))
    t0 = time.time()
    st = env.ensure(check_only=True)
    if not st.get("present") or not st.get("stamp", {}).get("llvm"):
        raise SystemExit(f"the {st['distro']} distro is not set up: python -I tools/linux/env.py")
    W = repo.artifacts() / "port" / f"{worker}-release"
    if "--no-windows" not in argv:
        r = subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "port" / "build.py"), "--worker", worker, "--release",
                            "--jobs", str(jobs)], capture_output=True, text=True, errors="replace")
        (repo.art("linux", "logs", f"win-{worker}.log")).write_text(r.stdout + r.stderr, encoding="utf-8")
        print((r.stdout.strip().splitlines() or ["(no output)"])[-1], flush=True)
    bj = json.loads((W / "build.json").read_text(encoding="utf-8"))
    au = repo.build_side(W, "aurora")
    pk = {}
    for name, p in repo.pins()["linux"]["packages"].items():
        pk[name] = env.wsl_path(env.fetch(p["url"], p["sha256"], repo.art("linux", "dl", p["file"])))
    mp = repo.pins()["mgba"]
    mtar = repo.artifacts() / "p3" / "mgba" / "dl" / f"mgba-{mp['commit']}.tar.gz"
    if not mtar.exists():
        raise SystemExit(f"{mtar} missing: the Windows build fetches it (tools/p3/mgba.py)")
    nat = bj["gba_native"]
    wabt_v = nat["wabt"]["version"] if isinstance(nat["wabt"], dict) else nat["wabt"]
    wabt_inc = nat["wabt"].get("include") if isinstance(nat["wabt"], dict) else None
    ver = repo.pins()["toolchain"]["llvm_version"]
    job = {"repo": env.wsl_path(ROOT), "art": env.wsl_path(repo.artifacts()), "win_build": env.wsl_path(W),
           "llvm": f"/opt/ffcc/llvm-{ver}", "jobs": jobs, "worker": worker, "aurora_key": au["key"], "pkgs": pk,
           "mgba_tarball": env.wsl_path(mtar),
           "wabt_include": env.wsl_path(Path(wabt_inc)) if wabt_inc else
           env.wsl_path(repo.artifacts() / "p4" / "wabt" / wabt_v / f"wabt-{wabt_v}" / "include"),
           "native_programs": {p: {"c": env.wsl_path(Path(v["gen"]["c"])), "glue": env.wsl_path(Path(v["gen"]["glue"]))}
                               for p, v in nat["programs"].items()},
           # the open game list's library, unpacked and checked on this side
           "secp256k1": {"tree": env.wsl_path(secp256k1.tree()), "units": secp256k1.UNITS, "defines": secp256k1.DEFINES},
           "link_anyway": "--link-anyway" in argv}
    if __import__("os").environ.get("FFCC_LINUX_WORK"):   # inwsl.py's work root (a cold cache for a control)
        job["work"] = __import__("os").environ["FFCC_LINUX_WORK"]
    jp = repo.art("linux", "port", worker, "job.json")
    jp.write_text(json.dumps(job, indent=1), encoding="utf-8")
    log = repo.art("linux", "logs", f"inwsl-{worker}.log")
    import presence   # the Linux build in WSL waits while a timing run on this machine asks for quiet
    presence.compile_turn(f"linux/build.py {worker}")
    with open(log, "w", encoding="utf-8") as f:
        r = subprocess.run(["wsl.exe", "-d", st["distro"], "-u", "root", "--", "python3", "-I",
                            env.wsl_path(ROOT / "tools" / "linux" / "inwsl.py"), env.wsl_path(jp)],
                           stdout=f, stderr=subprocess.STDOUT)
    print(log.read_text(encoding="utf-8", errors="replace").strip(), flush=True)
    res_p = repo.artifacts() / "linux" / "port" / worker / "result.json"
    res = json.loads(res_p.read_text(encoding="utf-8")) if res_p.exists() else {"error": f"no result (rc {r.returncode})"}
    bindir = repo.artifacts() / "linux" / "port" / worker / "bin"
    if res.get("port", {}).get("ok") and (bindir / "ffcc.map").exists():
        # the section table's statics beside the ELF (port/p6/netcli.cpp: ffcc.ranges for an online session;
        # FFCC_RB_RANGES for the tools), named as the Windows build's (tools/p6/mapstate.py --like)
        rr = subprocess.run([sys.executable, "-I", str(ROOT / "tools" / "p6" / "mapstate.py"), "--map", str(bindir / "ffcc.map"),
                             "--like", str(bj["map"]), "--ranges", str(bindir / "ffcc.ranges"), "--top", "0"],
                            capture_output=True, text=True)
        res["ranges"] = {"ok": rr.returncode == 0, "path": str(bindir / "ffcc.ranges")}
    res["seconds_total"] = round(time.time() - t0, 1)
    if "--json" in argv:
        Path(arg(argv, "--json")).write_text(json.dumps(res, indent=1), encoding="utf-8")
    return 0 if res.get("port", {}).get("ok") else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
