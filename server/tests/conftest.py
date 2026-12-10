"""Builds small but real sessions: encoded video segments plus the binary
frame and event logs, the same shape the OBS plugin produces."""

from __future__ import annotations

import json
from fractions import Fraction
from pathlib import Path

import av
import pytest

from gamecap import reader as gr

FPS = 60
FRAME_NS = 16_666_666
T0 = 5_000_000_000_000  # arbitrary clock origin


def frame_time(n: int) -> int:
    return T0 + n * FRAME_NS


def make_video(path: Path, frames: int, bframes: int = 2, gop: int = 600, noise: int = 0) -> list[int]:
    """Writes a tiny H.264 + AAC file and returns the frame numbers of its
    video packets in file (decode) order."""
    with av.open(str(path), "w") as out:
        vs = out.add_stream("libx264", rate=FPS)
        vs.width, vs.height, vs.pix_fmt = 64, 48, "yuv420p"
        vs.options = {"bf": str(bframes), "g": str(gop), "keyint_min": str(min(gop, 25)), "sc_threshold": "0", "preset": "veryfast", "tune": "zerolatency" if not bframes else "film"}
        au = out.add_stream("aac", rate=48000)
        au.layout = "stereo"
        for i in range(frames):
            frame = av.VideoFrame(64, 48, "yuv420p")
            size = frame.planes[0].buffer_size
            # `noise` makes a segment cost more bits than a plain one.
            frame.planes[0].update(bytes((i * 3 + (k * 37 * noise) % 251) % 256 for k in range(size)) if noise else bytes([(i * 3) % 256]) * size)
            frame.planes[1].update(bytes([128]) * frame.planes[1].buffer_size)
            frame.planes[2].update(bytes([128]) * frame.planes[2].buffer_size)
            frame.pts = i
            frame.time_base = Fraction(1, FPS)
            out.mux(vs.encode(frame))
        out.mux(vs.encode(None))
        samples = int(frames * 48000 / FPS)
        done = 0
        while done < samples:
            af = av.AudioFrame(format="fltp", layout="stereo", samples=1024)
            for plane in af.planes:
                plane.update(bytes(plane.buffer_size))
            af.sample_rate = 48000
            af.pts = done
            af.time_base = Fraction(1, 48000)
            out.mux(au.encode(af))
            done += 1024
        out.mux(au.encode(None))
    with av.open(str(path)) as src:
        v = src.streams.video[0]
        return [round(float(p.pts * p.time_base) * FPS) for p in src.demux(v) if p.size]


def ev(t: int, type_: int, flags: int = 0, a: int = 0, b: int = 0) -> bytes:
    return gr._EVENT.pack(t, type_, flags, a, b, 0)


class SessionBuilder:
    """Two segments of 90 and 60 frames with a scripted input sequence.

    tail: how the last segment's frame log differs from its video at the very
    end. +n: n records for packets that are not in the video; -n: the video's
    last n packets have no record.
    """

    SEGMENTS = (90, 60)
    EXT = "mkv"  # the container OBS wrote
    GOP = 600  # frames between keyframes: one group of pictures per segment

    def __init__(self, root: Path, sid: str = "20260101-000000-testsess", tail: int = 0):
        self.sid = sid
        self.tail = tail
        self.dir = root / sid
        self.dir.mkdir(parents=True)
        self.segments: list[dict] = []

    def build(self, manifest: bool = True) -> Path:
        meta = {
            "format_version": 1,
            "session_id": self.sid,
            "client_id": "client-a",
            "obs_pid": 1,
            "video": {"width": 1920, "height": 1080, "fps_num": FPS, "fps_den": 1, "timebase_num": 1, "timebase_den": FPS},
            "targets": [{"exe": "testgame.exe", "title": "Test Game: Deluxe", "class": "Wnd"}],
        }
        (self.dir / "meta.json").write_text(json.dumps(meta), encoding="utf-8")

        first = 0
        for index, count in enumerate(self.SEGMENTS):
            name = f"2026-01-01 00-00-{index:02d}.{self.EXT}"
            order = make_video(self.dir / name, count, gop=self.GOP, noise=index if self.EXT == "mp4" else 0)
            assert sorted(order) == list(range(count))
            tail = self.tail if index == len(self.SEGMENTS) - 1 else 0
            order = order[:tail] if tail < 0 else order + list(range(count, count + tail))
            frames = b"".join(
                gr._FRAME.pack(first + n, frame_time(first + n), gr.FRF_KEYFRAME if n == 0 else 0, 0) for n in order
            )
            (self.dir / f"seg_{index:05d}.frames").write_bytes(
                gr._HEADER.pack(gr.FRAMES_MAGIC, 1, 24, index) + frames
            )
            events = self._events(index, first, count)
            (self.dir / f"seg_{index:05d}.events").write_bytes(
                gr._HEADER.pack(gr.EVENTS_MAGIC, 1, 24, index) + b"".join(events)
            )
            info = {
                "index": index,
                "video_path": f"C:/rec/{name}",
                "video_file": name,
                "frames_file": f"seg_{index:05d}.frames",
                "events_file": f"seg_{index:05d}.events",
                "first_pts": first,
                "first_frame": first,
                "first_cts_ns": frame_time(first),
                "end_cts_ns": frame_time(first + count + max(tail, 0)),
                "frame_count": len(order),
                "estimated_frames": 0,
                "event_count": len(events),
                "late_events": 0,
                "final": index == len(self.SEGMENTS) - 1,
            }
            (self.dir / f"seg_{index:05d}.json").write_text(json.dumps(info), encoding="utf-8")
            self.segments.append(info)
            first += count
        if manifest:
            (self.dir / "manifest.json").write_text(
                json.dumps(
                    {
                        "session_id": self.sid,
                        "format_version": 1,
                        "stop_code": 0,
                        "segment_count": len(self.segments),
                        "total_frames": sum(s["frame_count"] for s in self.segments),
                        "segments": self.segments,
                    }
                ),
                encoding="utf-8",
            )
        return self.dir

    @staticmethod
    def _events(index: int, first: int, count: int) -> list[bytes]:
        D, E0, SNAP = gr.EVF_DOWN, gr.EVF_E0, gr.EVF_SNAPSHOT
        half = FRAME_NS // 2

        def at(frame: int) -> int:
            return frame_time(frame) + half

        if index == 0:
            return [
                # Recording starts focused with W already held.
                ev(frame_time(0), gr.EV_FOCUS, SNAP | D),
                ev(frame_time(0), gr.EV_WINDOW, SNAP, 3840, 2160),
                ev(frame_time(0), gr.EV_CURSOR, SNAP | D, 1920, 1080),
                ev(frame_time(0), gr.EV_KEY, SNAP | D, 0x11, 0x57),
                ev(at(3), gr.EV_MOUSE_MOVE, 0, 5, -2),
                ev(at(6), gr.EV_KEY, D, 0x2A, 0x10),  # left shift down
                ev(at(8), gr.EV_KEY, 0, 0x2A, 0x10),
                ev(at(10), gr.EV_KEY, D | E0, 0x1D, 0x11),  # right ctrl down
                ev(at(12), gr.EV_KEY, E0, 0x1D, 0x11),
                ev(at(20), gr.EV_MOUSE_BUTTON, D, gr.MBTN_LEFT),
                ev(at(22), gr.EV_MOUSE_BUTTON, 0, gr.MBTN_LEFT),
                ev(at(25), gr.EV_MOUSE_WHEEL, 0, -120),
                ev(at(30), gr.EV_CURSOR, D, 960, 540),  # visible cursor at a quarter of the window
                ev(at(40), gr.EV_MOUSE_BUTTON, D, gr.MBTN_X1),  # not part of the Lumine2 vocabulary
                ev(at(41), gr.EV_MOUSE_BUTTON, 0, gr.MBTN_X1),
                ev(at(50), gr.EV_KEY, D, 0x20, 0x44),  # D down, held across the segment boundary
            ]
        return [
            ev(frame_time(first), gr.EV_FOCUS, SNAP | D),
            ev(frame_time(first), gr.EV_WINDOW, SNAP, 3840, 2160),
            ev(frame_time(first), gr.EV_KEY, SNAP | D, 0x11, 0x57),  # still held: not new presses
            ev(frame_time(first), gr.EV_KEY, SNAP | D, 0x20, 0x44),
            ev(at(first + 5), gr.EV_KEY, 0, 0x20, 0x44),  # D up
            ev(at(first + 10), gr.EV_FOCUS, 0),  # alt-tab away while W is held
            ev(at(first + 20), gr.EV_FOCUS, D),  # and back, W held again
            ev(at(first + 20), gr.EV_KEY, SNAP | D, 0x11, 0x57),
            ev(at(first + 30), gr.EV_MOUSE_MOVE, 0, -7, 4),
            ev(at(first + 40), gr.EV_KEY, 0, 0x11, 0x57),  # W up
        ]


@pytest.fixture
def session(tmp_path: Path) -> SessionBuilder:
    builder = SessionBuilder(tmp_path / "local")
    builder.build()
    return builder
