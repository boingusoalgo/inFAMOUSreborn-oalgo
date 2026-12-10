"""Reader and writer for the ps3cap container (see FORMAT.md). Standard library only."""
from __future__ import annotations

import json
import struct
from dataclasses import dataclass, field
from typing import BinaryIO, Iterator

MAGIC = b"PS3CAP\r\n"
VERSION = 1
PHASE_IN, PHASE_OUT = 0, 1
GPR_BYTES = 128 * 16
LS_BYTES = 256 * 1024

EV_READ, EV_WRITE, EV_ATOM_READ, EV_ATOM_WRITE, EV_CH_READ, EV_CH_WRITE, EV_CH_COUNT = range(1, 8)
EV_NAMES = {EV_READ: "READ", EV_WRITE: "WRITE", EV_ATOM_READ: "ATOM_READ", EV_ATOM_WRITE: "ATOM_WRITE",
            EV_CH_READ: "CH_READ", EV_CH_WRITE: "CH_WRITE", EV_CH_COUNT: "CH_COUNT"}
_EV = struct.Struct("<BBHIQII")  # 24 bytes


def pad8(n: int) -> int:
    return (n + 7) & ~7


@dataclass
class Chunk:
    tag: str
    flags: int
    data: bytes

    @property
    def phase(self) -> int:
        return self.flags & 1


@dataclass
class Event:
    kind: int
    flags: int
    ch: int
    ea: int
    value: int
    data: bytes = b""

    @property
    def name(self) -> str:
        return EV_NAMES.get(self.kind, f"kind{self.kind}")


@dataclass
class Capture:
    chunks: list[Chunk] = field(default_factory=list)

    def find(self, tag: str, phase: int | None = None) -> Chunk | None:
        for c in self.chunks:
            if c.tag == tag and (phase is None or c.phase == phase):
                return c
        return None

    @property
    def meta(self) -> dict:
        c = self.find("META")
        return json.loads(c.data.decode("utf-8")) if c else {}

    def events(self, phase: int | None = None) -> list[Event]:
        c = self.find("EVTS", phase)
        return list(parse_events(c.data)) if c else []

    def mems(self, phase: int | None = PHASE_OUT) -> dict[int, bytes]:
        c = self.find("MEMS", phase)
        return dict(parse_mems(c.data)) if c else {}


def parse_events(buf: bytes) -> Iterator[Event]:
    pos = 0
    while pos + 24 <= len(buf):
        kind, flags, ch, size, ea, value, _ = _EV.unpack_from(buf, pos)
        data = bytes(buf[pos + 24: pos + 24 + size])
        if len(data) != size:
            raise ValueError(f"truncated event at offset {pos}")
        yield Event(kind, flags, ch, ea, value, data)
        pos += 24 + pad8(size)


def pack_events(events: list[Event]) -> bytes:
    out = bytearray()
    for e in events:
        out += _EV.pack(e.kind, e.flags, e.ch, len(e.data), e.ea, e.value, 0)
        out += e.data + b"\0" * (pad8(len(e.data)) - len(e.data))
    return bytes(out)


def parse_mems(buf: bytes) -> Iterator[tuple[int, bytes]]:
    pos = 0
    while pos + 16 <= len(buf):
        ea, ln, _ = struct.unpack_from("<QII", buf, pos)
        data = bytes(buf[pos + 16: pos + 16 + ln])
        if len(data) != ln:
            raise ValueError(f"truncated MEMS record at offset {pos}")
        yield ea, data
        pos += 16 + pad8(ln)


def pack_mems(regions: dict[int, bytes]) -> bytes:
    out = bytearray()
    for ea in sorted(regions):
        d = regions[ea]
        out += struct.pack("<QII", ea, len(d), 0) + d + b"\0" * (pad8(len(d)) - len(d))
    return bytes(out)


def mems_to_bytemap(regions: dict[int, bytes]) -> dict[int, int]:
    m: dict[int, int] = {}
    for ea, d in regions.items():
        for i, b in enumerate(d):
            m[ea + i] = b
    return m


def read(path: str) -> Capture:
    with open(path, "rb") as f:
        return read_stream(f, path)


def read_stream(f: BinaryIO, name: str = "<stream>") -> Capture:
    head = f.read(16)
    if len(head) < 16 or head[:8] != MAGIC:
        raise ValueError(f"{name}: not a ps3cap file")
    ver = struct.unpack_from("<I", head, 8)[0]
    if ver != VERSION:
        raise ValueError(f"{name}: unsupported ps3cap version {ver}")
    cap = Capture()
    while True:
        h = f.read(16)
        if len(h) < 16:
            break
        tag = h[:4].decode("ascii", "replace")
        flags, size = struct.unpack_from("<IQ", h, 4)
        data = f.read(size)
        if len(data) != size:
            raise ValueError(f"{name}: chunk {tag!r} truncated")
        f.read(pad8(size) - size)
        cap.chunks.append(Chunk(tag, flags, data))
    return cap


def write(path: str, chunks: list[Chunk]) -> None:
    with open(path, "wb") as f:
        f.write(MAGIC + struct.pack("<II", VERSION, 0))
        for c in chunks:
            tag = c.tag.encode("ascii")
            assert len(tag) == 4, c.tag
            f.write(tag + struct.pack("<IQ", c.flags, len(c.data)))
            f.write(c.data + b"\0" * (pad8(len(c.data)) - len(c.data)))
