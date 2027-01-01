"""The Windows programs' resources: version details and an application manifest.

A small program with neither, and no signature, is what virus scanners' guesswork flags (1.6's ffcc-pc.exe, 8 of 64 engines).
`res(name)` is a .res file for the link (tools/port/build.py: bin/ffcc.exe; tools/port/package.py: ffcc-pc.exe), written here
byte by byte, so the same inputs give the same program. ffcc.exe is linked as "0.0" with room for a longer version, and
package.py writes the package's into its copy (stamp()): the build doesn't depend on the commit or the release.

The manifest: the user's own rights (asInvoker), made for Windows 10 and 11, and per-monitor DPI awareness, which both programs'
windows had from a call at run time (SDL's in ffcc.exe).
"""
from __future__ import annotations

import re
import struct
import sys
from pathlib import Path

FILES = {"ffcc-pc.exe": "ffcc-pc launcher", "ffcc.exe": "ffcc-pc game"}   # with the description Windows shows
ROOM = 32   # characters kept for ffcc.exe's version
MANIFEST = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3">
    <security><requestedPrivileges><requestedExecutionLevel level="asInvoker" uiAccess="false"/></requestedPrivileges></security>
  </trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application><supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/></application>
  </compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
    </windowsSettings>
  </application>
  <!-- ffcc-pc, a native PC port of Final Fantasy Crystal Chronicles. ffcc-pc.exe is its launcher: it fills in this package
       from the player's own disc, then starts bin/ffcc.exe, the game. The sources: github.com/crabsmack/ffcc-pc -->
</assembly>
"""   # (the comment also keeps the zeros after it under 255, or packaging blanks the last character: tools/p8/hollow.py)


def version_text(release: str, commit: str) -> str:
    """ "1.8" for a release; a build of ours is 0.0 and its commit."""
    return release or f"0.0 ({commit[:12]})"


def _pad(b: bytes) -> bytes:
    return b + bytes(-len(b) % 4)


def _node(key: str, value: bytes = b"", count: int = 0, text: int = 1, children: tuple[bytes, ...] = ()) -> bytes:
    """One block of VS_VERSIONINFO: its length, its value's count, its type, key, value, children."""
    b = _pad(bytes(6) + key.encode("utf-16-le") + b"\0\0") + value
    for c in children:
        b = _pad(b) + c
    return struct.pack("<HHH", len(b), count, text) + b[6:]


def version_info(name: str, version: str = "0.0", room: int = 0) -> bytes:
    """VS_VERSIONINFO of the program; `room`: the version's characters padded to that many, so that one can replace another."""
    m = re.fullmatch(r"(\d+)((?:\.\d+)*)(?: \([0-9a-f]+\))?", version)
    if not m or (room and len(version) >= room):
        raise ValueError(f"no version for a program: {version!r}")
    n = ([int(x) for x in (m.group(1) + m.group(2)).split(".")] + [0] * 4)[:4]
    ms, ls = n[0] << 16 | n[1], n[2] << 16 | n[3]

    def text(k: str, v: str, room: int = 0) -> bytes:
        return _node(k, (v + "\0").ljust(room, "\0").encode("utf-16-le"), len(v) + 1)

    strings = (text("CompanyName", "crabsmack"), text("FileDescription", FILES[name]), text("FileVersion", version, room),
               text("InternalName", name.removesuffix(".exe")), text("OriginalFilename", name), text("ProductName", "ffcc-pc"),
               text("ProductVersion", version, room))
    fixed = struct.pack("<13I", 0xFEEF04BD, 0x10000, ms, ls, ms, ls, 0x3F, 0, 0x40004, 1, 0, 0, 0)
    return _node("VS_VERSION_INFO", fixed, len(fixed), 0, (
        _node("StringFileInfo", children=(_node("040904b0", children=strings),)),
        _node("VarFileInfo", children=(_node("Translation", struct.pack("<HH", 0x409, 1200), 4, 0),))))


def res(name: str, version: str = "0.0", room: int = 0) -> bytes:
    """The .res file: the version details (type 16) and the manifest (type 24), both number 1."""
    def entry(kind: int, num: int, data: bytes, lang: int = 0x409, flags: int = 0x30) -> bytes:
        return struct.pack("<IIHHHHIHHII", len(data), 32, 0xFFFF, kind, 0xFFFF, num, 0, flags, lang, 0, 0) + _pad(data)
    return entry(0, 0, b"", 0, 0) + entry(16, 1, version_info(name, version, room)) + entry(24, 1, MANIFEST.encode("ascii"))


def stamp(b: bytes, version: str) -> bytes:
    """ffcc.exe's bytes with `version` in the place of the build's 0.0: nothing moves."""
    old, new = version_info("ffcc.exe", room=ROOM), version_info("ffcc.exe", version, ROOM)
    if b.count(old) != 1 or len(old) != len(new):
        raise ValueError(f"ffcc.exe's version details are there {b.count(old)} times (tools/port/build.py links them)")
    return b.replace(old, new)


def read(p: Path) -> dict:
    """What Windows itself reads: {"numbers", the strings, "manifest"} ({} on another system, or a program without)."""
    if sys.platform != "win32":
        return {}
    import ctypes
    from ctypes import wintypes as w
    v, k = ctypes.WinDLL("version"), ctypes.WinDLL("kernel32")
    out: dict = {}
    n = v.GetFileVersionInfoSizeW(str(p), None)
    buf, ptr, size = ctypes.create_string_buffer(n or 1), ctypes.c_void_p(), w.UINT()
    if n and v.GetFileVersionInfoW(str(p), 0, n, buf):
        if v.VerQueryValueW(buf, "\\", ctypes.byref(ptr), ctypes.byref(size)):
            ms, ls = struct.unpack_from("<II", ctypes.string_at(ptr, size.value), 8)
            out["numbers"] = [ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF]
        for s in ("CompanyName", "FileDescription", "FileVersion", "InternalName", "OriginalFilename", "ProductName", "ProductVersion"):
            if v.VerQueryValueW(buf, f"\\StringFileInfo\\040904b0\\{s}", ctypes.byref(ptr), ctypes.byref(size)):
                out[s] = ctypes.wstring_at(ptr)
    k.LoadLibraryExW.restype = k.FindResourceW.restype = k.LoadResource.restype = k.LockResource.restype = ctypes.c_void_p
    k.LoadLibraryExW.argtypes, k.FreeLibrary.argtypes = (w.LPCWSTR, w.HANDLE, w.DWORD), (ctypes.c_void_p,)
    k.FindResourceW.argtypes = (ctypes.c_void_p,) * 3
    k.LoadResource.argtypes = k.SizeofResource.argtypes = (ctypes.c_void_p,) * 2
    k.LockResource.argtypes = (ctypes.c_void_p,)
    if h := k.LoadLibraryExW(str(p), None, 0x22):   # as data: nothing of it runs
        if r := k.FindResourceW(h, 1, 24):
            out["manifest"] = ctypes.string_at(k.LockResource(k.LoadResource(h, r)), k.SizeofResource(h, r)).decode("ascii", "replace")
        k.FreeLibrary(h)
    return out


def differ(p: Path, version: str) -> list[str]:
    """What Windows reads otherwise than it was given."""
    name = p.name
    want = {"numbers": list(struct.unpack_from("<HHHH", struct.pack("<HHHH", *([int(x) for x in version.split(" ")[0].split(".")] + [0] * 4)[:4]))),
            "CompanyName": "crabsmack", "FileDescription": FILES[name], "FileVersion": version, "InternalName": name.removesuffix(".exe"),
            "OriginalFilename": name, "ProductName": "ffcc-pc", "ProductVersion": version, "manifest": MANIFEST}
    got = read(p)
    return [f"{name}: {k} is {got.get(k)!r}, not {v!r}" for k, v in want.items() if got.get(k) != v]
