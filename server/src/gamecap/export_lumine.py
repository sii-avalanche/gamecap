#!/usr/bin/env python3
"""Converts a gamecap session into the Lumine2-data layout.

    gamecap-export-lumine <session_dir> <out_dir> [--game NAME] [--key KEY]

Writes, under <out_dir>/<game>/:

    <key>.mp4                            all segments joined, streams copied (no re-encode)
    <key>.macroEvents.jsonl              keys, mouse buttons, relative mouse motion, wheel
    <key>.mouseMoveToMacroEvents.jsonl   absolute cursor positions
    <key>.json                           things said about the recording (the server
                                         puts the contributor there; others may add more)

following https://huggingface.co/datasets/LumineResearch/Lumine2-data :
one JSON object per line, `time` in milliseconds from the start of the video,
`keyCode` a Windows virtual-key code with left/right modifiers told apart.

Differences from the original dataset that cannot be converted away:

* Key auto-repeat is not present (gamecap records one key-down per press).
* Input is only recorded while the game window has focus. When focus is lost
  every held key and button gets a synthetic release, and on return the ones
  that are held again get a press, so the stream stays self-consistent.
* Absolute cursor positions exist only while the cursor is visible (menus);
  they are scaled from the game window to the video resolution.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from bisect import bisect_right
from dataclasses import dataclass, field
from fractions import Fraction
from pathlib import Path

import av

from . import reader as gr

# Lumine2 event types
LT_KEY_DOWN, LT_KEY_UP, LT_ABS_MOVE, LT_REL_MOVE, LT_BUTTON_DOWN, LT_BUTTON_UP, LT_WHEEL = range(7)

_BUTTON_NAMES = {gr.MBTN_LEFT: "Left", gr.MBTN_RIGHT: "Right", gr.MBTN_MIDDLE: "Middle"}

VK_SHIFT, VK_CONTROL, VK_MENU = 0x10, 0x11, 0x12
_SCAN_RIGHT_SHIFT = 0x36


def lumine_key_code(e: gr.Event) -> int:
    """Virtual-key code the way a low-level keyboard hook reports it.

    Raw Input gives the generic Shift/Ctrl/Alt codes; the side is in the scan
    code (Shift) or the E0 prefix (Ctrl, Alt).
    """
    vk = e.b
    if vk == VK_SHIFT:
        return 161 if e.a == _SCAN_RIGHT_SHIFT else 160
    if vk == VK_CONTROL:
        return 163 if e.flags & gr.EVF_E0 else 162
    if vk == VK_MENU:
        return 165 if e.flags & gr.EVF_E0 else 164
    return vk


def game_folder_name(session: gr.Session) -> str:
    """Folder a session is exported into, named after the game.

    Windows: the executable name. It stays the same from one recording to
    the next; a window title does not (language, version or frame rate in
    the title), so that is only the fallback.

    macOS: the application name, which is what "title" holds there and is as
    stable as the executable name. The executable is the fallback: it is
    often named after the engine ("Chowdren", "UnityPlayer"), not the game.
    """
    targets = session.meta.get("targets") or []
    target = targets[0] if targets else {}
    names = [Path(target.get("exe") or "").stem, target.get("title") or ""]
    if session.meta.get("platform") == "macos":
        names.reverse()
    for raw in names:
        # \w keeps letters of any script, so a non-Latin name survives.
        name = re.sub(r"\W+", "_", raw.lower()).strip("_")
        if name:
            return name
    return "unknown"


@dataclass
class ExportResult:
    video: Path
    macro_events: Path
    cursor_events: Path
    frames: int = 0
    duration_s: float = 0.0
    macro_count: int = 0
    cursor_count: int = 0
    notes: list[str] = field(default_factory=list)


def _segment_video(session: gr.Session, seg: gr.Segment) -> Path:
    local = session.dir / seg.info["video_file"]
    return local if local.exists() else Path(seg.info["video_path"])


class _Timeline:
    """Maps the event clock onto video time, frame by frame.

    Going through the per-frame timestamps (instead of one offset) keeps the
    mapping right across pauses, where the clock jumps and the video does not.
    """

    def __init__(self, session: gr.Session, video_frames: dict[int, int] | None = None):
        _num, den = session.timebase
        # Only frames that are in the video: at the very end of a recording
        # the frame log can hold a record or two more (docs/data-format.md).
        limits = video_frames or {}
        frames = sorted(
            (f for seg in session.segments for f in seg.frames()[: limits.get(seg.index)]), key=lambda f: f.pts
        )
        self.cts = [f.cts_ns for f in frames]
        self.video_ms = [f.pts * 1000.0 / den for f in frames]
        self.frame_ns = session.frame_ns
        self.count = len(frames)

    def to_video_ms(self, t_ns: int) -> float | None:
        i = bisect_right(self.cts, t_ns) - 1
        if i < 0:
            return None  # before the first frame
        into = t_ns - self.cts[i]
        if i == self.count - 1 and into > self.frame_ns:
            return None  # after the last frame
        return self.video_ms[i] + min(into, self.frame_ns) / 1e6


def convert_events(session: gr.Session, video_frames: dict[int, int] | None = None) -> tuple[list[dict], list[dict]]:
    """Returns (macro events, absolute cursor events) as Lumine2 dicts.

    video_frames: per segment index, how many of its frame records are in
    the video (default: all of them).
    """
    timeline = _Timeline(session, video_frames)
    video = session.meta.get("video", {})
    out_w, out_h = video.get("width", 1920), video.get("height", 1080)

    macro: list[dict] = []
    cursor: list[dict] = []
    held_keys: dict[int, int] = {}  # gamecap key id -> Lumine key code
    held_buttons: set[int] = set()
    window: tuple[int, int] | None = None
    paused = False

    def ms(t_ns: int) -> float | None:
        v = timeline.to_video_ms(t_ns)
        return None if v is None else round(v, 4)

    def key_event(kind: int, code: int, t: float) -> None:
        macro.append({"type": kind, "keyCode": code, "mouseX": 0, "mouseY": 0, "time": t})

    def button_event(kind: int, button: int, t: float) -> None:
        macro.append({"type": kind, "mouseX": 0, "mouseY": 0, "mouseButton": _BUTTON_NAMES[button], "time": t})

    for seg in session.segments:
        for e in seg.events():
            if e.type == gr.EV_PAUSE:
                paused = e.down
                continue
            if e.type == gr.EV_WINDOW:
                window = (e.a, e.b) if e.a > 0 and e.b > 0 else window
                continue
            t = ms(e.t_ns)
            if t is None or (paused and not e.snapshot):
                continue

            if e.type == gr.EV_FOCUS:
                if not e.down:
                    # Nothing is recorded while unfocused: release what is held.
                    for code in held_keys.values():
                        key_event(LT_KEY_UP, code, t)
                    for button in sorted(held_buttons):
                        button_event(LT_BUTTON_UP, button, t)
                    held_keys.clear()
                    held_buttons.clear()
            elif e.type == gr.EV_KEY:
                code = lumine_key_code(e)
                if e.down:
                    # Snapshots repeat what is already held (segment starts);
                    # only a genuinely new press becomes an event.
                    if e.key_id in held_keys:
                        continue
                    held_keys[e.key_id] = code
                    key_event(LT_KEY_DOWN, code, t)
                elif held_keys.pop(e.key_id, None) is not None:
                    key_event(LT_KEY_UP, code, t)
            elif e.type == gr.EV_MOUSE_BUTTON:
                if e.a not in _BUTTON_NAMES:
                    continue
                if e.down:
                    if e.a in held_buttons:
                        continue
                    held_buttons.add(e.a)
                    button_event(LT_BUTTON_DOWN, e.a, t)
                elif e.a in held_buttons:
                    held_buttons.discard(e.a)
                    button_event(LT_BUTTON_UP, e.a, t)
            elif e.type == gr.EV_MOUSE_MOVE and not e.snapshot:
                macro.append({"type": LT_REL_MOVE, "mouseX": e.a, "mouseY": e.b, "time": t})
            elif e.type == gr.EV_MOUSE_WHEEL and not e.snapshot:
                if not e.flags & gr.EVF_HORIZONTAL:
                    macro.append({"type": LT_WHEEL, "mouseX": 0, "mouseY": e.a, "time": t})
            elif e.type == gr.EV_CURSOR and e.down and window:
                x = round(e.a * out_w / window[0])
                y = round(e.b * out_h / window[1])
                cursor.append({"type": LT_ABS_MOVE, "mouseX": x, "mouseY": y, "time": t})

    macro.sort(key=lambda d: d["time"])  # stable: keeps same-time order
    cursor.sort(key=lambda d: d["time"])
    return macro, cursor


def audio_in_segment(pts: int, duration: int, time_base: Fraction, start: Fraction, end: Fraction | None) -> bool:
    """Whether an audio packet belongs to the segment that covers
    [start, end) of the session, in seconds; `end` is None for the last one.

    Each segment's file holds a little audio from either side of its own
    video. A packet goes to the segment its midpoint lies in, so no stretch
    of sound is taken twice and none is pushed later to make room.
    """
    middle = (pts + Fraction(duration, 2)) * time_base
    return middle >= start and (end is None or middle < end)


def _add_stream(out, template):
    """Output stream that receives the template's packets unchanged."""
    if hasattr(out, "add_stream_from_template"):
        try:
            # opaque: take the codec parameters as they are instead of
            # looking for an encoder of the same name. Needed for codecs
            # that can be decoded but not encoded here, such as AV1.
            return out.add_stream_from_template(template, opaque=True)
        except TypeError:
            return out.add_stream_from_template(template)
    return out.add_stream(template=template)  # PyAV < 13


def join_video(session: gr.Session, dst: Path, notes: list[str]) -> tuple[int, float, dict[int, int]]:
    """Joins the segment videos into one MP4 without re-encoding.

    Video timestamps are rebuilt from the frame log, so frame n of the
    session sits at exactly n / fps; audio is shifted by each segment's start.
    A video packet and a frame record belong together when they are at the
    same position in their segment; whatever one side has beyond the other
    is left out. Returns (video frames, duration in seconds, frames written
    per segment index).
    """
    num, den = session.timebase
    # A fine timebase that represents frame times exactly.
    vtb = Fraction(1, den * 256)
    step = num * 256

    out = av.open(str(dst), mode="w", format="mp4")
    v_out = None
    a_out: list = []
    frames_written = 0
    per_segment: dict[int, int] = {}
    last_end = 0.0
    a_next: list[int] = []
    a_dur: list[int] = []  # last known packet duration per audio track

    # B-frames: decode order runs ahead of display order by a fixed number of
    # frames; dts must stay behind pts by at least that much.
    delay = 0
    for seg in session.segments:
        recs = seg.frames()
        rank = {f.pts: i for i, f in enumerate(sorted(recs, key=lambda f: f.pts))}
        delay = max([delay] + [i - rank[f.pts] for i, f in enumerate(recs)])

    decode_index = 0
    try:
        for seg in session.segments:
            src_path = _segment_video(session, seg)
            recs = seg.frames()
            seg_offset_s = Fraction(seg.info["first_pts"], den)
            seg_end_s = None if seg.info.get("final") else seg_offset_s + Fraction(seg.info["frame_count"] * num, den)
            with av.open(str(src_path)) as src:
                v_in = src.streams.video[0]
                a_in = list(src.streams.audio)
                if v_out is None:
                    v_out = _add_stream(out, v_in)
                    v_out.time_base = vtb
                    for a in a_in:
                        s = _add_stream(out, a)
                        s.time_base = a.time_base
                        a_out.append(s)
                        a_next.append(0)
                        a_dur.append(1)
                elif len(a_in) != len(a_out):
                    raise ValueError(f"segment {seg.index}: number of audio tracks changed")

                vi = 0
                extra = 0
                for packet in src.demux(v_in, *a_in):
                    if packet.size == 0 or packet.dts is None and packet.pts is None:
                        continue
                    if packet.stream.type == "video":
                        if vi >= len(recs):
                            extra += 1
                            continue
                        rec = recs[vi]
                        vi += 1
                        packet.pts = rec.pts * 256
                        packet.dts = (decode_index - delay) * step
                        packet.time_base = vtb
                        packet.duration = step
                        packet.stream = v_out
                        decode_index += 1
                        frames_written += 1
                        last_end = max(last_end, (rec.pts + num) / den)
                        out.mux(packet)
                    else:
                        k = a_in.index(packet.stream)
                        tb = a_in[k].time_base
                        shift = int(round(seg_offset_s / tb))
                        pts = (packet.pts if packet.pts is not None else packet.dts) + shift
                        # The last packet of a file can come without a
                        # duration; timestamps must still strictly increase.
                        a_dur[k] = packet.duration or a_dur[k]
                        if not audio_in_segment(pts, a_dur[k], tb, seg_offset_s, seg_end_s):
                            continue
                        # What is left can overlap the previous segment by
                        # less than half a packet.
                        pts = max(pts, a_next[k])
                        packet.pts = packet.dts = pts
                        a_next[k] = pts + a_dur[k]
                        packet.stream = a_out[k]
                        out.mux(packet)
                per_segment[seg.index] = vi
                if extra:
                    notes.append(f"segment {seg.index}: video has {extra} packet(s) more than the frame log; left out")
                if vi != len(recs):
                    notes.append(f"segment {seg.index}: video has {vi} packets, frame log has {len(recs)}")
    finally:
        out.close()
    return frames_written, last_end, per_segment


def update_description(folder: Path, key: str, **fields) -> bool:
    """Sets fields in <key>.json, the file next to a recording that says
    things about it. Whatever else is in the file stays: other tools and
    people write there too. Returns whether the file changed."""
    path = Path(folder) / f"{key}.json"
    try:
        current = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        current = {}
    if not isinstance(current, dict):
        raise ValueError(f"{path} is not a JSON object; left as it is")
    wanted = {**current, **fields}
    if wanted == current:
        return False
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(wanted, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    tmp.replace(path)
    return True


def export_session(session_dir: Path, out_dir: Path, game: str | None = None, key: str | None = None) -> ExportResult:
    session = gr.Session(session_dir)
    if not session.segments:
        raise ValueError(f"{session_dir}: no segments")
    key = key or session.meta.get("session_id") or Path(session_dir).name
    folder = Path(out_dir) / (game or game_folder_name(session))
    folder.mkdir(parents=True, exist_ok=True)

    result = ExportResult(
        video=folder / f"{key}.mp4",
        macro_events=folder / f"{key}.macroEvents.jsonl",
        cursor_events=folder / f"{key}.mouseMoveToMacroEvents.jsonl",
    )

    # Write to temporary names so an interrupted export leaves nothing that
    # looks complete.
    tmp_video = result.video.with_suffix(".mp4.tmp")
    result.frames, result.duration_s, per_segment = join_video(session, tmp_video, result.notes)
    macro, cursor = convert_events(session, per_segment)
    for path, events in ((result.macro_events, macro), (result.cursor_events, cursor)):
        tmp = path.with_suffix(path.suffix + ".tmp")
        with tmp.open("w", encoding="utf-8") as f:
            for e in events:
                f.write(json.dumps(e, separators=(",", ":")) + "\n")
        tmp.replace(path)
    tmp_video.replace(result.video)
    result.macro_count = len(macro)
    result.cursor_count = len(cursor)
    return result


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session_dir", type=Path)
    ap.add_argument("out_dir", type=Path)
    ap.add_argument("--game", help="game folder name (default: derived from the recorded window title)")
    ap.add_argument("--key", help="recording key (default: the session id)")
    args = ap.parse_args()

    r = export_session(args.session_dir, args.out_dir, args.game, args.key)
    print(f"{r.video}  ({r.frames} frames, {r.duration_s:.1f} s)")
    print(f"{r.macro_events}  ({r.macro_count} events)")
    print(f"{r.cursor_events}  ({r.cursor_count} events)")
    for n in r.notes:
        print("note:", n)
    return 0


if __name__ == "__main__":
    sys.exit(main())
