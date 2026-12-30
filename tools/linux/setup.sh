#!/usr/bin/env bash
# Runs inside the ffcc-noble distro as root (tools/linux/env.py drives it; nothing else calls it).
#   setup.sh apt <snapshot> <package>...   apt from snapshot.ubuntu.com at <snapshot>
#   setup.sh llvm <tarball> <dest>          the pinned LLVM tarball (already SHA-256 checked) into <dest>
#   setup.sh facts                          one JSON line: os, glibc, cmake, ninja, clang, libstdc++
set -eu
case "$1" in
apt)
  SNAP="$2"; shift 2
  export DEBIAN_FRONTEND=noninteractive
  # the base image's sources, pointed at the snapshot (the archive as it stood at SNAP)
  cat > /etc/apt/sources.list.d/ubuntu.sources <<EOF
Types: deb
URIs: https://snapshot.ubuntu.com/ubuntu/${SNAP}
Suites: noble noble-updates noble-security
Components: main universe
Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg
EOF
  rm -f /etc/apt/sources.list
  # the base image has no CA bundle and the snapshot service is https only: ca-certificates comes
  # first from the noble release pocket over http (frozen since the release; apt checks the signed
  # Release file either way), then everything from the snapshot
  if [ ! -e /etc/ssl/certs/ca-certificates.crt ]; then
    mv /etc/apt/sources.list.d/ubuntu.sources /etc/apt/ubuntu.sources.snapshot
    printf 'Types: deb\nURIs: http://archive.ubuntu.com/ubuntu\nSuites: noble\nComponents: main\nSigned-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\n' \
      > /etc/apt/sources.list.d/bootstrap.sources
    apt-get update -q
    apt-get install -y -q --no-install-recommends ca-certificates
    rm /etc/apt/sources.list.d/bootstrap.sources
    mv /etc/apt/ubuntu.sources.snapshot /etc/apt/sources.list.d/ubuntu.sources
  fi
  apt-get update -q
  apt-get install -y -q --no-install-recommends "$@"
  apt-get clean
  ;;
llvm)
  TAR="$2"; DEST="$3"
  rm -rf "$DEST.part"; mkdir -p "$DEST.part"
  # only what the builds use: the drivers, lld, the binutils-like tools and clang's resource dir
  # the release's zstd frames use a 1 GiB window (measured: "Window size larger than maximum")
  tar -I 'zstd -d --long=31' -xf "$TAR" -C "$DEST.part" --strip-components=1 --wildcards \
    '*/bin/clang' '*/bin/clang-[0-9]*' '*/bin/clang++' '*/bin/lld' '*/bin/ld.lld' '*/bin/llvm-nm' '*/bin/llvm-ar' \
    '*/bin/llvm-objdump' '*/bin/llvm-readelf' '*/bin/llvm-readobj' '*/bin/llvm-symbolizer' '*/bin/llvm-objcopy' \
    '*/bin/llvm-strip' '*/lib/clang/*'
  rm -rf "$DEST"; mv "$DEST.part" "$DEST"
  ;;
facts)
  . /etc/os-release
  G=$(ldd --version | head -1 | awk '{print $NF}')
  CL=$(ls -d /opt/ffcc/llvm-*/bin/clang 2>/dev/null | head -1)
  CV=$([ -n "$CL" ] && "$CL" --version | head -1 || echo none)
  SV=$(dpkg-query -W -f '${Version}' libstdc++-13-dev 2>/dev/null || echo none)
  printf '{"os": "%s", "glibc": "%s", "cmake": "%s", "ninja": "%s", "clang": "%s", "libstdcxx": "%s", "nproc": %s}\n' \
    "$PRETTY_NAME" "$G" "$(cmake --version 2>/dev/null | head -1)" "$(ninja --version 2>/dev/null)" "$CV" "$SV" "$(nproc)"
  ;;
esac
