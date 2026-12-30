"""The Linux build environment: a dedicated Ubuntu 24.04 WSL distro with the pinned LLVM.

    python -I tools/linux/env.py [--check] [--json OUT]

Everything comes from config/pins.toml [linux] (Ubuntu 24.04, glibc 2.39):
  1. Ubuntu's base image (ubuntu-base-24.04.x, SHA-256 from the release's SHA256SUMS), downloaded to
     <artifacts>/linux/dl/ and imported as its own distro (`distro`, default ffcc-noble) with its disk
     in <artifacts>/linux/wsl/<distro>/. Your own distros are never started, read or changed.
  2. apt inside it from snapshot.ubuntu.com at `apt_snapshot` (the archive as it stood then; signed
     by Ubuntu's key, which the base image carries): `apt_packages` (tools/linux/setup.sh).
  3. The LLVM release's Linux tarball (the same version as Windows' [toolchain]), SHA-256 checked,
     extracted into the distro at /opt/ffcc/llvm-<version>/ (clang, lld, llvm-nm/ar/objdump/readelf
     and clang's resource dir).
Each step is skipped when its stamp (/opt/ffcc/env.json inside the distro) already records the pins.
Removal: `wsl --unregister <distro>` and <artifacts>/linux/wsl/.

`--check`: only report the state (distro present, stamp, versions). `--json OUT`: that report.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))   # tools/
import repo  # noqa: E402

HERE = Path(__file__).resolve().parent


def pin() -> dict:
    return repo.pins()["linux"]


def wsl_path(p: Path) -> str:
    """A Windows path as the distro sees it (/mnt/<drive>/...), the artifacts junction resolved."""
    s = str(Path(p).resolve()).replace("\\", "/")
    return f"/mnt/{s[0].lower()}/{s[3:]}"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 24), b""):
            h.update(b)
    return h.hexdigest()


def fetch(url: str, sha256: str, dest: Path) -> Path:
    """One pinned download (one request, no retries), checked by SHA-256; kept once checked."""
    stamp = dest.with_suffix(dest.suffix + ".sha256")
    if dest.exists() and stamp.exists() and stamp.read_text().strip() == f"{sha256} {dest.stat().st_size}":
        return dest
    if dest.exists() and sha256_file(dest) == sha256:
        stamp.write_text(f"{sha256} {dest.stat().st_size}")
        return dest
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_suffix(f"{dest.suffix}.{os.getpid()}.part")   # a private temp name
    print(f"downloading {url} ...", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "ffcc-pc-linux-env"})
    t0 = time.time()
    with urllib.request.urlopen(req, timeout=60) as r, open(part, "wb") as f:
        shutil.copyfileobj(r, f, 1 << 22)
    got = sha256_file(part)
    if got != sha256:
        part.unlink()
        raise SystemExit(f"{url}: SHA-256 {got}, pin {sha256}")
    part.replace(dest)
    stamp.write_text(f"{sha256} {dest.stat().st_size}")
    print(f"  {dest.name}: {dest.stat().st_size:,} B in {time.time() - t0:.0f} s, SHA-256 ok", flush=True)
    return dest


def distros() -> list[str]:
    r = subprocess.run(["wsl.exe", "-l", "-q"], capture_output=True)
    return [ln.strip() for ln in r.stdout.decode("utf-16-le", errors="replace").splitlines() if ln.strip()]


def wsl(distro: str, *cmd: str, check: bool = True, capture: bool = False) -> subprocess.CompletedProcess:
    r = subprocess.run(["wsl.exe", "-d", distro, "-u", "root", "--", *cmd], capture_output=capture,
                       text=capture, errors="replace" if capture else None)
    if check and r.returncode:
        raise SystemExit(f"wsl -d {distro} {' '.join(cmd)}: rc {r.returncode}{(': ' + r.stdout + r.stderr) if capture else ''}")
    return r


def stamp(distro: str) -> dict:
    r = wsl(distro, "cat", "/opt/ffcc/env.json", check=False, capture=True)
    try:
        return json.loads(r.stdout) if r.returncode == 0 else {}
    except json.JSONDecodeError:
        return {}


def ensure(check_only: bool = False) -> dict:
    p = pin()
    distro = p["distro"]
    out: dict = {"distro": distro, "present": distro in distros()}
    if check_only:
        out["stamp"] = stamp(distro) if out["present"] else {}
        return out
    t0 = time.time()
    if not out["present"]:
        base = fetch(p["ubuntu_base_url"], p["ubuntu_base_sha256"], repo.art("linux", "dl", Path(p["ubuntu_base_url"]).name))
        disk = repo.artifacts() / "linux" / "wsl" / distro
        disk.mkdir(parents=True, exist_ok=True)
        r = subprocess.run(["wsl.exe", "--import", distro, str(disk), str(base), "--version", "2"], capture_output=True)
        if r.returncode:
            raise SystemExit(f"wsl --import: rc {r.returncode}: {r.stdout.decode('utf-16-le', 'replace')}")
        print(f"imported {distro} from {base.name} into {disk}", flush=True)
    st = stamp(distro)
    want_apt = {"snapshot": p["apt_snapshot"], "packages": p["apt_packages"]}
    if st.get("apt") != want_apt:
        print(f"apt: {len(p['apt_packages'])} packages at snapshot {p['apt_snapshot']} ...", flush=True)
        wsl(distro, "bash", wsl_path(HERE / "setup.sh"), "apt", p["apt_snapshot"], *p["apt_packages"])
        st["apt"] = want_apt
    want_llvm = {"tarball": p["llvm_tarball"], "sha256": p["llvm_sha256"]}
    if st.get("llvm") != want_llvm:
        tar = fetch(p["llvm_url"], p["llvm_sha256"], repo.art("linux", "dl", p["llvm_tarball"]))
        ver = repo.pins()["toolchain"]["llvm_version"]
        wsl(distro, "bash", wsl_path(HERE / "setup.sh"), "llvm", wsl_path(tar), f"/opt/ffcc/llvm-{ver}")
        st["llvm"] = want_llvm
    r = wsl(distro, "bash", wsl_path(HERE / "setup.sh"), "facts", capture=True)
    st["facts"] = json.loads(r.stdout.strip().splitlines()[-1])
    tmp = repo.art("linux", "env.json")
    tmp.write_text(json.dumps(st, indent=1), encoding="utf-8")
    wsl(distro, "cp", wsl_path(tmp), "/opt/ffcc/env.json")
    out.update(present=True, stamp=st, seconds=round(time.time() - t0, 1))
    return out


def ensure_extra(name: str, packages: list[str]) -> str:
    """More apt packages in the port's distro for one tool (its own list, from the pinned apt_snapshot), stamped in
    /opt/ffcc/env.json's "extra"; returns the distro's name, the one every WSL call uses.

    Why: the GBA compilers are built in the port's
    own distro, never in one of yours. Their needs (git, bison, m4) aren't in
    [linux].apt_packages; the build's tool installs them here instead. tools/port/wsl_scan.py fails a WSL call that
    names another distro."""
    st0 = ensure(check_only=True)
    distro = st0["distro"]
    if not st0.get("present") or not st0.get("stamp", {}).get("llvm"):
        raise SystemExit(f"the {distro} distro is not set up: python -I tools/linux/env.py")
    want = {"snapshot": pin()["apt_snapshot"], "packages": sorted(packages)}
    if (st0["stamp"].get("extra") or {}).get(name) == want:
        return distro
    with repo.key_lock(repo.art("linux", "env-extra"), "the distro's apt"):   # one apt at a time
        st = stamp(distro)
        if (st.get("extra") or {}).get(name) != want:
            print(f"apt ({name}): {', '.join(want['packages'])} at snapshot {want['snapshot']} ...", flush=True)
            wsl(distro, "bash", wsl_path(HERE / "setup.sh"), "apt", want["snapshot"], *want["packages"])
            st.setdefault("extra", {})[name] = want
            tmp = repo.art("linux", f"env-{os.getpid()}.json")
            tmp.write_text(json.dumps(st, indent=1), encoding="utf-8")
            wsl(distro, "cp", wsl_path(tmp), "/opt/ffcc/env.json")
            tmp.unlink(missing_ok=True)
    return distro


def main(argv: list[str]) -> int:
    res = ensure(check_only="--check" in argv)
    if "--json" in argv:
        Path(argv[argv.index("--json") + 1]).write_text(json.dumps(res, indent=1), encoding="utf-8")
    print(json.dumps(res.get("stamp", {}).get("facts", res), indent=1))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
