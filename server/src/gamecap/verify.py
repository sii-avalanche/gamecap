#!/usr/bin/env python3
"""Consistency checks for a recorded gamecap session.

    gamecap-verify <session_dir> [--video-dir DIR] [--strict-tail]

The video files are opened too, and their real frame counts are compared with
the frame logs.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

from . import reader as gr


# How many frames the last segment's video and frame log may differ by. The
# plugin cannot see the exact instant OBS stops writing, so the last packet
# can end up on one side only; see docs/data-format.md.
TAIL_SLACK = 2


class Report:
    def __init__(self) -> None:
        self.errors: list[str] = []
        self.notes: list[str] = []
        # Frames in the last segment's video minus records in its frame log,
        # when they differ by no more than TAIL_SLACK; otherwise 0.
        self.tail_diff = 0

    def check(self, ok: bool, message: str) -> None:
        if not ok:
            self.errors.append(message)

    def note(self, message: str) -> None:
        self.notes.append(message)


def count_video_frames(path: Path) -> tuple[int, int] | None:
    """Returns (video packet count, keyframe-first flag) or None without PyAV."""
    try:
        import av  # type: ignore
    except ImportError:
        return None
    with av.open(str(path)) as container:
        stream = container.streams.video[0]
        count = 0
        first_key = -1
        for packet in container.demux(stream):
            if packet.size == 0:
                continue  # flush packet
            if first_key < 0:
                first_key = 1 if packet.is_keyframe else 0
            count += 1
    return count, first_key


def verify(
    session_dir: Path,
    video_dir: Path | None = None,
    expect_segments_min: int = 1,
    require_manifest: bool = True,
    strict_tail: bool = False,
) -> Report:
    """strict_tail: treat a tail difference (Report.tail_diff) as an error."""
    rep = Report()
    session = gr.Session(session_dir)
    num, den = session.timebase
    frame_ns = session.frame_ns
    segments = session.segments

    rep.check(len(segments) >= expect_segments_min, f"only {len(segments)} segment(s), expected >= {expect_segments_min}")
    if require_manifest:
        rep.check(session.manifest is not None, "manifest.json missing (session not finished?)")
    if session.manifest is not None:
        rep.check(session.manifest["segment_count"] == len(segments), "manifest segment_count mismatch")
        total = sum(s.info["frame_count"] for s in segments)
        rep.check(session.manifest["total_frames"] == total, "manifest total_frames mismatch")

    max_dev_ns = 0.0
    prev = None
    have_av = True
    for seg in segments:
        info = seg.info
        tag = f"segment {info['index']}"
        frames = seg.frames()
        rep.check(len(frames) == info["frame_count"], f"{tag}: {len(frames)} frame records, json says {info['frame_count']}")
        if not frames:
            rep.check(False, f"{tag}: no frames")
            continue

        rep.check(frames[0].keyframe, f"{tag}: first packet is not a keyframe")
        rep.check(frames[0].pts == info["first_pts"], f"{tag}: first packet pts {frames[0].pts} != first_pts {info['first_pts']}")

        disp = sorted(frames, key=lambda f: f.pts)
        rep.check(disp[0].pts == info["first_pts"], f"{tag}: a packet is displayed before the segment's first keyframe")
        rep.check(disp[0].cts_ns == info["first_cts_ns"], f"{tag}: first_cts_ns does not match the first frame")
        gaps = 0
        for a, b in zip(disp, disp[1:]):
            if b.pts - a.pts != num:
                gaps += 1
                continue
            dev = abs((b.cts_ns - a.cts_ns) - frame_ns)
            max_dev_ns = max(max_dev_ns, dev)
        # When recording stops, the muxer cuts the stream in decode order, so
        # with B-frames the last few display positions can be missing.
        tail = disp[-8:]
        tail_gaps = sum(1 for a, b in zip(tail, tail[1:]) if b.pts - a.pts != num)
        if info["final"] and gaps and gaps == tail_gaps:
            rep.note(f"{tag}: recording was cut inside a group of B-frames; the last frames are not contiguous")
        else:
            rep.check(gaps == 0, f"{tag}: {gaps} gap(s) in pts")
        estimated = sum(1 for f in frames if f.estimated)
        rep.check(estimated == info["estimated_frames"], f"{tag}: estimated_frames mismatch")
        if estimated:
            rep.note(f"{tag}: {estimated} frame(s) had no timing from OBS (extrapolated)")

        if prev is not None:
            rep.check(info["index"] == prev["index"] + 1, f"{tag}: index not consecutive")
            rep.check(
                info["first_pts"] == prev["first_pts"] + prev["frame_count"] * num,
                f"{tag}: first_pts {info['first_pts']} != previous first_pts + frames",
            )
            rep.check(info["first_cts_ns"] == prev["end_cts_ns"], f"{tag}: does not start where the previous segment ends")
        prev = info

        events = seg.events()
        rep.check(len(events) == info["event_count"], f"{tag}: {len(events)} event records, json says {info['event_count']}")
        rep.check(bool(events) and events[0].snapshot and events[0].type == gr.EV_FOCUS, f"{tag}: events do not start with a focus snapshot")
        outside = sum(
            1 for e in events if not e.snapshot and not (info["first_cts_ns"] <= e.t_ns < info["end_cts_ns"])
        )
        rep.check(outside == info["late_events"], f"{tag}: {outside} event(s) outside the segment, json says {info['late_events']} late")

        # Where the video is: an explicit directory, next to the logs (how
        # the recorder and the server store it), or its recorded path.
        if video_dir is not None:
            video = video_dir / info["video_file"]
        elif (session.dir / info["video_file"]).exists():
            video = session.dir / info["video_file"]
        else:
            video = Path(info["video_path"])
        if video_dir is None and not video.exists():
            rep.note(f"{tag}: video file not available, frame count not checked")
        else:
            rep.check(video.exists(), f"{tag}: video file {video} missing")
            if video.exists() and have_av:
                counted = count_video_frames(video)
                if counted is None:
                    have_av = False
                    rep.note("PyAV not installed: video frame counts were not checked")
                else:
                    n, first_key = counted
                    diff = n - info["frame_count"]
                    if info["final"] and not strict_tail and 0 < abs(diff) <= TAIL_SLACK:
                        rep.tail_diff = diff
                        rep.note(
                            f"{tag}: video has {n} frames, frame log has {info['frame_count']}; "
                            "the difference is at the end of the recording and readers leave it out"
                        )
                    else:
                        rep.check(diff == 0, f"{tag}: video has {n} frames, frame log has {info['frame_count']}")
                    rep.check(first_key == 1, f"{tag}: video does not start with a keyframe")

    rep.note(f"{len(segments)} segment(s), {sum(s.info['frame_count'] for s in segments)} frames, timebase {num}/{den}")
    rep.note(f"largest deviation of frame spacing from {frame_ns / 1e6:.3f} ms: {max_dev_ns / 1e6:.4f} ms")
    for seg in segments:
        i = seg.info
        dur = (i["end_cts_ns"] - i["first_cts_ns"]) / 1e9
        rep.note(f"  seg {i['index']}: {i['frame_count']} frames, {dur:.3f} s, {i['event_count']} events, {i['video_file']}")
    return rep


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session_dir", type=Path)
    ap.add_argument("--video-dir", type=Path, help="look for the video files here instead of their recorded paths")
    ap.add_argument("--expect-segments-min", type=int, default=1)
    ap.add_argument(
        "--strict-tail",
        action="store_true",
        help="fail when the last segment's video and frame log differ by a frame or two (normally reported as a note)",
    )
    args = ap.parse_args()

    rep = verify(args.session_dir, args.video_dir, args.expect_segments_min, strict_tail=args.strict_tail)
    for n in rep.notes:
        print(n)
    for e in rep.errors:
        print("ERROR:", e)
    print("FAILED" if rep.errors else "OK")
    return 1 if rep.errors else 0


if __name__ == "__main__":
    sys.exit(main())
