"""P7 shared helpers (stdlib only): the game's chunk files and a lossless byte-string literal.

The game's data files (`.cft`, `.cft.dbg`, `.cfd`; CChunkFile, src/chunkfile.cpp) are trees of
chunks: a 16-byte big-endian header (tag, size, arg0, arg1), `size` body bytes, zero padding to a
multiple of 16. Some tags are containers (their body is more chunks). A chunk tag of four NUL bytes
with size 0 is the file's own padding (CChunkFile stops at it) and is kept as a chunk.

Every P7 text format here is lossless by construction: the text keeps each chunk's order and header
fields, and the writer recomputes only sizes and padding. `roundtrip` checks that claim per file.
"""
from __future__ import annotations

import struct
from dataclasses import dataclass, field

CONTAINERS = {"CFLT", "CLAS", "FUNC", "BLCK", "CFLD"}


@dataclass
class Chunk:
    tag: str
    a0: int = 0
    a1: int = 0
    body: bytes = b""
    kids: list["Chunk"] | None = None   # set for containers

    def find(self, tag: str) -> "Chunk | None":
        for k in self.kids or []:
            if k.tag == tag:
                return k
        return None


def parse(d: bytes, off: int = 0, end: int | None = None, containers=CONTAINERS) -> list[Chunk]:
    end = len(d) if end is None else end
    out = []
    while off + 16 <= end:
        tag = d[off:off + 4].decode("latin1")
        size, a0, a1 = struct.unpack(">III", d[off + 4:off + 16])
        body = off + 16
        pad = (size + 15) & ~15
        if body + size > end:
            raise ValueError(f"chunk {tag!r} at {off:#x} overruns its container ({size} > {end - body})")
        if any(d[body + size:body + pad]):
            raise ValueError(f"chunk {tag!r} at {off:#x}: nonzero padding")
        c = Chunk(tag, a0, a1)
        if tag in containers:
            c.kids = parse(d, body, body + size, containers)
        else:
            c.body = d[body:body + size]
        out.append(c)
        off = body + pad
    if off != end:
        raise ValueError(f"{end - off} trailing bytes at {off:#x}")
    return out


def write(chunks: list[Chunk]) -> bytes:
    out = bytearray()
    for c in chunks:
        body = write(c.kids) if c.kids is not None else c.body
        out += c.tag.encode("latin1") + struct.pack(">III", len(body), c.a0, c.a1)
        out += body + b"\0" * (((len(body) + 15) & ~15) - len(body))
    return bytes(out)


# ---- a byte-string literal: printable ASCII as itself, everything else \xHH ----

def lit(b: bytes) -> str:
    s = []
    for ch in b:
        if ch == 0x5C:
            s.append("\\\\")
        elif ch == 0x22:
            s.append('\\"')
        elif 0x20 <= ch < 0x7F:
            s.append(chr(ch))
        elif ch == 0x0A:
            s.append("\\n")
        else:
            s.append("\\x%02x" % ch)
    return '"' + "".join(s) + '"'


def unlit(s: str) -> tuple[bytes, str]:
    """Parse a literal at the start of s; return (bytes, rest of s)."""
    if not s.startswith('"'):
        raise ValueError(f"expected a string literal: {s[:40]!r}")
    out = bytearray()
    i = 1
    while True:
        ch = s[i]
        if ch == '"':
            return bytes(out), s[i + 1:]
        if ch == "\\":
            n = s[i + 1]
            if n == "x":
                out.append(int(s[i + 2:i + 4], 16))
                i += 4
                continue
            out.append({"\\": 0x5C, '"': 0x22, "n": 0x0A}[n])
            i += 2
            continue
        out += ch.encode("latin1")
        i += 1


def strtab(body: bytes, count: int) -> tuple[list[bytes], bytes]:
    """A NUL-separated string table of `count` entries; returns (entries, tail after the last NUL)."""
    parts, off = [], 0
    for _ in range(count):
        j = body.index(b"\0", off)
        parts.append(body[off:j])
        off = j + 1
    return parts, body[off:]


def join_strtab(parts: list[bytes], tail: bytes) -> bytes:
    return b"".join(p + b"\0" for p in parts) + tail
