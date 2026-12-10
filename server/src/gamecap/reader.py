"""Reader for gamecap session directories (see docs/data-format.md).

Standard library only, so it can be vendored anywhere.
"""

from __future__ import annotations

import json
import struct
from dataclasses import dataclass
from pathlib import Path

FORMAT_VERSION = 1
EVENTS_MAGIC = 0x56454347  # b"GCEV"
FRAMES_MAGIC = 0x52464347  # b"GCFR"

_HEADER = struct.Struct("<IIII")
_EVENT = struct.Struct("<QHHiii")
_FRAME = struct.Struct("<qQII")

# Event types
EV_KEY = 1
EV_MOUSE_MOVE = 2
EV_MOUSE_BUTTON = 3
EV_MOUSE_WHEEL = 4
EV_FOCUS = 5
EV_CURSOR = 6
EV_WINDOW = 7
EV_LAG = 8
EV_PAUSE = 9

EVENT_NAMES = {
    EV_KEY: "key",
    EV_MOUSE_MOVE: "mouse_move",
    EV_MOUSE_BUTTON: "mouse_button",
    EV_MOUSE_WHEEL: "mouse_wheel",
    EV_FOCUS: "focus",
    EV_CURSOR: "cursor",
    EV_WINDOW: "window",
    EV_LAG: "lag",
    EV_PAUSE: "pause",
}

# Event flags
EVF_DOWN = 0x0001
EVF_E0 = 0x0002
EVF_E1 = 0x0004
EVF_HORIZONTAL = 0x0002
EVF_ABSOLUTE = 0x0002
EVF_ACCELERATED = 0x0004
EVF_SNAPSHOT = 0x8000

# Mouse buttons
MBTN_LEFT, MBTN_RIGHT, MBTN_MIDDLE, MBTN_X1, MBTN_X2 = range(5)

# Frame flags
FRF_KEYFRAME = 0x1
FRF_ESTIMATED_TIME = 0x2


@dataclass(frozen=True)
class Event:
    t_ns: int
    type: int
    flags: int
    a: int
    b: int
    c: int

    @property
    def down(self) -> bool:
        return bool(self.flags & EVF_DOWN)

    @property
    def snapshot(self) -> bool:
        return bool(self.flags & EVF_SNAPSHOT)

    @property
    def key_id(self) -> int:
        """Identity of a physical key: scan code plus E0/E1 prefix bits."""
        return (self.a & 0xFFFF) | ((self.flags & (EVF_E0 | EVF_E1)) << 16)


@dataclass(frozen=True)
class Frame:
    pts: int
    cts_ns: int
    flags: int

    @property
    def keyframe(self) -> bool:
        return bool(self.flags & FRF_KEYFRAME)

    @property
    def estimated(self) -> bool:
        return bool(self.flags & FRF_ESTIMATED_TIME)


def _read_records(path: Path, magic: int, record: struct.Struct) -> list[tuple]:
    data = Path(path).read_bytes()
    if len(data) < _HEADER.size:
        raise ValueError(f"{path}: truncated header")
    got_magic, version, record_size, _segment = _HEADER.unpack_from(data, 0)
    if got_magic != magic:
        raise ValueError(f"{path}: bad magic {got_magic:#x}")
    if version != FORMAT_VERSION:
        raise ValueError(f"{path}: unsupported version {version}")
    if record_size != record.size:
        raise ValueError(f"{path}: record size {record_size}, expected {record.size}")
    body = len(data) - _HEADER.size
    usable = body - body % record.size  # a crash may leave a partial record
    return list(record.iter_unpack(data[_HEADER.size : _HEADER.size + usable]))


def read_events(path: Path) -> list[Event]:
    return [Event(*r) for r in _read_records(path, EVENTS_MAGIC, _EVENT)]


def read_frames(path: Path) -> list[Frame]:
    """Frames in the order their packets were written (decode order)."""
    return [Frame(r[0], r[1], r[2]) for r in _read_records(path, FRAMES_MAGIC, _FRAME)]


@dataclass
class Segment:
    info: dict
    dir: Path

    @property
    def index(self) -> int:
        return self.info["index"]

    def frames(self) -> list[Frame]:
        return read_frames(self.dir / self.info["frames_file"])

    def display_frames(self) -> list[Frame]:
        """Frames in display order: element i is frame i of the video file."""
        return sorted(self.frames(), key=lambda f: f.pts)

    def events(self) -> list[Event]:
        return read_events(self.dir / self.info["events_file"])


class Session:
    def __init__(self, path: str | Path):
        self.dir = Path(path)
        self.meta = json.loads((self.dir / "meta.json").read_text(encoding="utf-8"))
        manifest = self.dir / "manifest.json"
        self.manifest = json.loads(manifest.read_text(encoding="utf-8")) if manifest.exists() else None
        self.segments = [
            Segment(json.loads(p.read_text(encoding="utf-8")), self.dir)
            for p in sorted(self.dir.glob("seg_*.json"))
        ]

    @property
    def timebase(self) -> tuple[int, int]:
        video = self.meta.get("video", {})
        return video.get("timebase_num", 1), video.get("timebase_den", 60)

    @property
    def frame_ns(self) -> float:
        num, den = self.timebase
        return num * 1e9 / den
