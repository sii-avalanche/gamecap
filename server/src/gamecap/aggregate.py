#!/usr/bin/env python3
"""Turns a session's raw events into one record per video frame.

    gamecap-aggregate <session_dir> [-o frames.jsonl] [--shift N]

Each output line describes one frame of one segment's video file:

    segment, frame          position of the frame inside that video file
    session_frame           frame number across the whole session (can skip a few
                            numbers at the very end, see docs/data-format.md)
    t_ns                    when the frame was composed (event clock)
    focused                 game window had focus at the end of the frame
    keys                    key ids held at the end of the frame
    keys_pressed/released   key ids that went down/up during the frame
    buttons                 mouse buttons held at the end (bit 0 left, 1 right, 2 middle)
    buttons_pressed/released
    dx, dy                  summed raw mouse motion during the frame
    wheel, hwheel           summed wheel motion (120 per notch)
    cursor_visible          None while unknown
    cursor_x, cursor_y      cursor position normalised to 0..1 of the game window
    lagged                  OBS reported lagged/skipped frames during this frame
    paused                  recording was paused at the end of the frame

A frame's interval runs from its own composition time to the next frame's,
so "the input that happened while this frame was on screen". Use --shift to
move the window by whole frames (e.g. --shift -1 for "the input that led to
this frame").

A key id is the scan code plus 0x20000 for E0-prefixed keys and 0x40000 for
E1-prefixed ones, which distinguishes e.g. left and right Ctrl.
"""

from __future__ import annotations

import argparse
import json
import sys
from bisect import bisect_right
from pathlib import Path

from . import reader as gr


class _State:
    def __init__(self) -> None:
        self.focused = False
        self.keys: set[int] = set()
        self.buttons = 0
        self.cursor_visible: bool | None = None
        self.cursor: tuple[int, int] | None = None
        self.window: tuple[int, int] | None = None
        self.paused = False

    def apply(self, e: gr.Event) -> None:
        if e.type == gr.EV_KEY:
            (self.keys.add if e.down else self.keys.discard)(e.key_id)
        elif e.type == gr.EV_MOUSE_BUTTON:
            if e.down:
                self.buttons |= 1 << e.a
            else:
                self.buttons &= ~(1 << e.a)
        elif e.type == gr.EV_FOCUS:
            self.focused = e.down
            if not e.down:
                self.keys.clear()
                self.buttons = 0
                self.cursor_visible = None
                self.cursor = None
        elif e.type == gr.EV_CURSOR:
            self.cursor_visible = e.down
            self.cursor = (e.a, e.b)
        elif e.type == gr.EV_WINDOW:
            self.window = (e.a, e.b)
        elif e.type == gr.EV_PAUSE:
            self.paused = e.down


def aggregate_segment(segment: gr.Segment, shift: int = 0, pts_step: int = 1) -> list[dict]:
    """Per-frame records for one segment, in display order.

    pts_step is the session's timebase_num (pts units per frame).
    """
    info = segment.info
    frames = segment.display_frames()
    if not frames:
        return []
    events = segment.events()

    # Interval i is [bounds[i], bounds[i + 1]).
    bounds = [f.cts_ns for f in frames] + [info["end_cts_ns"]]
    state = _State()
    rows: list[dict] = []
    for i, frame in enumerate(frames):
        rows.append(
            {
                "segment": info["index"],
                "frame": i,
                "session_frame": frame.pts // pts_step,
                "t_ns": frame.cts_ns,
                "keys_pressed": [],
                "keys_released": [],
                "buttons_pressed": 0,
                "buttons_released": 0,
                "dx": 0,
                "dy": 0,
                "wheel": 0,
                "hwheel": 0,
                "lagged": False,
            }
        )

    def finish(row: dict) -> None:
        row["focused"] = state.focused
        row["keys"] = sorted(state.keys)
        row["buttons"] = state.buttons
        row["cursor_visible"] = state.cursor_visible
        if state.cursor is not None and state.window and state.window[0] > 0 and state.window[1] > 0:
            row["cursor_x"] = round(state.cursor[0] / state.window[0], 5)
            row["cursor_y"] = round(state.cursor[1] / state.window[1], 5)
        else:
            row["cursor_x"] = row["cursor_y"] = None
        row["paused"] = state.paused

    done = 0  # rows[:done] are finished
    lag_seen = False
    for e in events:
        if e.snapshot:
            state.apply(e)  # state at the segment start, not an input
            continue
        # Frame whose interval contains the event; late events fall into frame 0.
        idx = max(0, bisect_right(bounds, e.t_ns) - 1) + shift
        idx = min(max(idx, 0), len(frames) - 1)
        while done < idx:
            finish(rows[done])
            done += 1
        row = rows[idx]
        if e.type == gr.EV_KEY:
            row["keys_pressed" if e.down else "keys_released"].append(e.key_id)
        elif e.type == gr.EV_MOUSE_BUTTON:
            row["buttons_pressed" if e.down else "buttons_released"] |= 1 << e.a
        elif e.type == gr.EV_MOUSE_MOVE:
            row["dx"] += e.a
            row["dy"] += e.b
        elif e.type == gr.EV_MOUSE_WHEEL:
            row["hwheel" if e.flags & gr.EVF_HORIZONTAL else "wheel"] += e.a
        elif e.type == gr.EV_LAG:
            # The first record only establishes the counters' starting value.
            row["lagged"] = row["lagged"] or lag_seen
            lag_seen = True
        state.apply(e)
    while done < len(rows):
        finish(rows[done])
        done += 1
    return rows


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session_dir", type=Path)
    ap.add_argument("-o", "--output", type=Path, help="output file (default: stdout)")
    ap.add_argument("--shift", type=int, default=0, help="move every event by this many frames")
    args = ap.parse_args()

    session = gr.Session(args.session_dir)
    out = args.output.open("w", encoding="utf-8") if args.output else sys.stdout
    count = 0
    try:
        for segment in session.segments:
            for row in aggregate_segment(segment, args.shift, session.timebase[0]):
                out.write(json.dumps(row, separators=(",", ":")) + "\n")
                count += 1
    finally:
        if args.output:
            out.close()
    print(f"{count} frames from {len(session.segments)} segment(s)", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
