"""Exports a session while it is still being recorded.

Every segment that has arrived is written once, as a fragmented MP4 "part",
and a playlist that lists the parts is replaced atomically. Whoever reads the
playlist sees a complete video of what has arrived so far, and never a file
that is still being written:

    <out_dir>/<game>/<key>.m3u8                          HLS playlist of the parts so far
    <out_dir>/<game>/<key>.parts/init-<hash>.mp4         what a player needs before any part
    <out_dir>/<game>/<key>.parts/00000.m4s ...           one part per segment, never rewritten
    <out_dir>/<game>/<key>.macroEvents.jsonl             the events so far, replaced atomically
    <out_dir>/<game>/<key>.mouseMoveToMacroEvents.jsonl

The parts sit on the session's timeline: frame n is at n / fps whichever part
it is in, so each playlist is the previous one made longer. When the session
is finished, export_lumine writes the single MP4 and these files are removed.

A part is a minute of video, tens of megabytes, and a player takes a whole
playlist entry before it shows any of it. So the playlist does not list
parts: it lists the fragments inside them, one per group of pictures, each
as a byte range of its part. Starting to play or jumping anywhere then costs
one fragment, a few seconds of video.

Streams are copied, never re-encoded. The work per segment does not depend on
how long the session already is.
"""

from __future__ import annotations

import errno
import hashlib
import json
import math
import os
import shutil
import struct
import time
from fractions import Fraction
from pathlib import Path

import av

from . import reader as gr
from .export_lumine import _add_stream, _segment_video, audio_in_segment, convert_events, game_folder_name

PLAYLIST = ".m3u8"
PARTS = ".parts"
MACRO_EVENTS = ".macroEvents.jsonl"
CURSOR_EVENTS = ".mouseMoveToMacroEvents.jsonl"
DESCRIPTION = ".json"

# A fragment per keyframe, nothing in the header that depends on the samples
# (so every part of a session has the same header), timestamps kept as given
# instead of starting again at zero, and composition offsets that may be
# negative, which lets the first frame of a part sit exactly at the part's
# start although frames are stored in decode order.
_MOVFLAGS = "frag_keyframe+empty_moov+default_base_moof+negative_cts_offsets+skip_trailer+frag_discont"
# A fragment starts at a keyframe, but not at every one: an encoder may put
# keyframes a few frames apart (scene changes, all-intra settings), and a
# playlist entry per tenth of a second would mean a request per tenth of a
# second. Entries are at least this long, video permitting.
ENTRY_SECONDS = 2.0


def _replace(path: Path, text: str) -> None:
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(text, encoding="utf-8")
    tmp.replace(path)


def _first_fragment_offset(path: Path) -> int:
    """Where the header of a fragmented MP4 ends and its first fragment starts."""
    with path.open("rb") as f:
        offset = 0
        while True:
            head = f.read(16)
            if len(head) < 8:
                raise ValueError(f"{path.name}: no video or audio was written")
            size, kind = struct.unpack_from(">I4s", head)
            if size == 1 and len(head) == 16:
                size = struct.unpack_from(">Q", head, 8)[0]
            if kind == b"moof":
                return offset
            if size < 8:
                raise ValueError(f"{path.name}: malformed MP4")
            offset += size
            f.seek(offset)


def _boxes(f, start: int, end: int):
    """(type, offset, size) of the boxes between two offsets of an open file."""
    offset = start
    while offset + 8 <= end:
        f.seek(offset)
        head = f.read(16)
        size, kind = struct.unpack_from(">I4s", head)
        if size == 1 and len(head) == 16:
            size = struct.unpack_from(">Q", head, 8)[0]
        if size < 8:
            raise ValueError("malformed MP4")
        yield kind, offset, size
        offset += size


def part_fragments(path: Path, timescale: int, start: Fraction, duration: Fraction) -> list[dict]:
    """The fragments of a part, as byte ranges with their length in seconds.

    The muxer starts a fragment at every video keyframe, so each one can be
    played on its own. `start` and `duration` are the part's, in seconds; a
    fragment lasts until the next one starts.
    """
    size = path.stat().st_size
    found: list[tuple[int, Fraction]] = []  # offset, start in seconds
    with path.open("rb") as f:
        for kind, offset, length in list(_boxes(f, 0, size)):
            if kind != b"moof":
                continue
            begins = None
            for inner, at, inner_size in list(_boxes(f, offset + 8, offset + length)):
                if inner != b"traf":
                    continue
                track = decode_time = None
                for leaf, leaf_at, _ in list(_boxes(f, at + 8, at + inner_size)):
                    f.seek(leaf_at + 8)
                    if leaf == b"tfhd":
                        track = struct.unpack(">I", f.read(8)[4:])[0]
                    elif leaf == b"tfdt":
                        version = f.read(4)[0]
                        decode_time = struct.unpack(">Q" if version else ">I", f.read(8 if version else 4))[0]
                if track == 1 and decode_time is not None:  # the video is the first track
                    begins = Fraction(decode_time, timescale)
            if begins is None:  # sound only: it goes with the fragment before it
                if not found:
                    begins = start
                else:
                    continue
            found.append((offset, begins))
    if not found:
        raise ValueError(f"{path.name}: no fragments")
    out = []
    for i, (offset, begins) in enumerate(found):
        until = found[i + 1][1] if i + 1 < len(found) else start + duration
        next_offset = found[i + 1][0] if i + 1 < len(found) else size
        out.append({"offset": offset, "size": next_offset - offset, "duration_s": float(max(until - begins, Fraction(0)))})
    return out


def export_part(session: gr.Session, seg: gr.Segment, parts_dir: Path) -> dict:
    """Writes one segment as a part and returns what the playlist needs to
    know about it."""
    num, den = session.timebase
    # Same fine timebase as the single MP4, so frame times are exact.
    vtb = Fraction(1, den * 256)
    step = num * 256
    recs = seg.frames()
    if not recs:
        raise ValueError(f"segment {seg.index}: no frames")
    # Decode order runs ahead of display order by this many frames.
    rank = {f.pts: i for i, f in enumerate(sorted(recs, key=lambda f: f.pts))}
    delay = max(i - rank[f.pts] for i, f in enumerate(recs))
    first = seg.info["first_pts"] // num
    start = Fraction(seg.info["first_pts"], den)
    end = None if seg.info.get("final") else start + Fraction(seg.info["frame_count"] * num, den)

    video = _segment_video(session, seg)
    if not video.is_file():
        raise FileNotFoundError(f"segment {seg.index}: its video {seg.info['video_file']} is not there")
    parts_dir.mkdir(parents=True, exist_ok=True)
    name = f"{seg.index:05d}.m4s"
    whole = parts_dir / f"{name}.whole.tmp"
    notes: list[str] = []
    vi = extra = 0
    last = recs[0].pts
    out = av.open(
        str(whole),
        mode="w",
        format="mp4",
        options={"movflags": _MOVFLAGS, "min_frag_duration": str(int(ENTRY_SECONDS * 1_000_000))},
    )
    try:
        with av.open(str(video)) as src:
            v_in = src.streams.video[0]
            a_in = list(src.streams.audio)
            v_out = _add_stream(out, v_in)
            v_out.time_base = vtb
            a_out = []
            for a in a_in:
                s = _add_stream(out, a)
                s.time_base = a.time_base
                a_out.append(s)
            # A bit rate would be written into the header, and it differs
            # from segment to segment. Without it every part of a session
            # has the same header and a player sets up its decoder once.
            for s in (v_out, *a_out):
                s.codec_context.bit_rate = 0
            a_dur = [1] * len(a_in)
            for packet in src.demux(v_in, *a_in):
                if packet.size == 0 or packet.dts is None and packet.pts is None:
                    continue
                if packet.stream.type == "video":
                    if vi >= len(recs):
                        extra += 1
                        continue
                    rec = recs[vi]
                    packet.pts = rec.pts * 256
                    packet.dts = (first + vi - delay) * step
                    packet.time_base = vtb
                    packet.duration = step
                    packet.stream = v_out
                    last = max(last, rec.pts)
                    vi += 1
                    out.mux(packet)
                else:
                    k = a_in.index(packet.stream)
                    tb = a_in[k].time_base
                    a_dur[k] = packet.duration or a_dur[k]
                    pts = (packet.pts if packet.pts is not None else packet.dts) + int(round(start / tb))
                    if not audio_in_segment(pts, a_dur[k], tb, start, end):
                        continue
                    packet.pts = packet.dts = pts
                    packet.stream = a_out[k]
                    out.mux(packet)
    finally:
        out.close()
    try:
        if vi == 0:
            raise ValueError(f"segment {seg.index}: its video holds no frames")
        if extra:
            notes.append(f"segment {seg.index}: video has {extra} packet(s) more than the frame log; left out")
        if vi != len(recs):
            notes.append(f"segment {seg.index}: video has {vi} packets, frame log has {len(recs)}")

        offset = _first_fragment_offset(whole)
        with whole.open("rb") as f:
            init = f.read(offset)
            init_name = f"init-{hashlib.sha256(init).hexdigest()[:12]}.mp4"
            if not (parts_dir / init_name).exists():
                tmp = parts_dir / f"{init_name}.tmp"
                tmp.write_bytes(init)
                tmp.replace(parts_dir / init_name)
            tmp = parts_dir / f"{name}.tmp"
            with tmp.open("wb") as dst:
                shutil.copyfileobj(f, dst, 1 << 20)
            tmp.replace(parts_dir / name)
    finally:
        whole.unlink(missing_ok=True)

    # From the first frame to the end of the last one that is there.
    duration = Fraction(last - recs[0].pts + num, den)
    return {
        "index": seg.index,
        "file": name,
        "init": init_name,
        "frames": vi,
        "start_s": float(Fraction(recs[0].pts, den)),
        "duration_s": float(duration),
        "bytes": (parts_dir / name).stat().st_size,
        "fragments": part_fragments(parts_dir / name, den * 256, Fraction(recs[0].pts, den), duration),
        "notes": notes,
    }


def playlist_entries(fragments: list[dict]) -> list[dict]:
    """Fragments that follow one another, joined until an entry is at least
    ENTRY_SECONDS long. They are adjacent in the file, so an entry is still
    one byte range that starts with a keyframe."""
    entries: list[dict] = []
    for fragment in fragments:
        if entries and entries[-1]["duration_s"] < ENTRY_SECONDS:
            entries[-1]["size"] += fragment["size"]
            entries[-1]["duration_s"] += fragment["duration_s"]
        else:
            entries.append(dict(fragment))
    # A short tail joins the entry before it rather than standing alone.
    if len(entries) > 1 and entries[-1]["duration_s"] < ENTRY_SECONDS / 2:
        tail = entries.pop()
        entries[-1]["size"] += tail["size"]
        entries[-1]["duration_s"] += tail["duration_s"]
    return entries


def playlist_text(key: str, parts: list[dict]) -> str:
    longest = max(e["duration_s"] for p in parts for e in playlist_entries(p["fragments"]))
    lines = [
        "#EXTM3U",
        "#EXT-X-VERSION:7",
        f"#EXT-X-TARGETDURATION:{max(1, math.ceil(longest))}",
        "#EXT-X-MEDIA-SEQUENCE:0",
        "#EXT-X-PLAYLIST-TYPE:VOD",
        "#EXT-X-INDEPENDENT-SEGMENTS",
    ]
    init = None
    for part in parts:
        if part["init"] != init:
            init = part["init"]
            lines.append(f'#EXT-X-MAP:URI="{key}{PARTS}/{init}"')
        for entry in playlist_entries(part["fragments"]):
            lines.append(f"#EXTINF:{entry['duration_s']:.6f},")
            lines.append(f"#EXT-X-BYTERANGE:{entry['size']}@{entry['offset']}")
            lines.append(f"{key}{PARTS}/{part['file']}")
    # Each playlist is a whole video of what has arrived, not a live stream:
    # a player shows all of it and does not wait for more.
    lines.append("#EXT-X-ENDLIST")
    return "\n".join(lines) + "\n"


def partial_paths(folder: Path, key: str) -> list[Path]:
    """Everything this module keeps for one session in its game folder."""
    return [folder / f"{key}{suffix}" for suffix in (PLAYLIST, PARTS, MACRO_EVENTS, CURSOR_EVENTS, DESCRIPTION)]


def remove_partial(folder: Path, key: str, keep_events: bool = False) -> None:
    """Removes a session's playlist and parts, once its single MP4 is there."""
    (folder / f"{key}{PLAYLIST}").unlink(missing_ok=True)
    shutil.rmtree(folder / f"{key}{PARTS}", ignore_errors=True)
    if not keep_events:
        # The single MP4 went to another folder; nothing of the session stays here.
        for suffix in (MACRO_EVENTS, CURSOR_EVENTS, DESCRIPTION):
            (folder / f"{key}{suffix}").unlink(missing_ok=True)


def advance(
    session_dir: Path, out_dir: Path, previous: dict | None = None, game: str | None = None, key: str | None = None
) -> dict:
    """Brings a session's partial export up to date with the segments that
    have arrived, and returns its state.

    `previous` is what the last call returned. Segments are taken in order
    from where it stopped; one that cannot be exported stops the export
    there, is remembered in "failed" and is not tried again.
    """
    session = gr.Session(session_dir)
    key = key or session.meta.get("session_id") or Path(session_dir).name
    folder = Path(out_dir) / (game or game_folder_name(session))
    state: dict = {"parts": [], "failed": {}}
    if previous:
        state["parts"] = list(previous.get("parts") or [])
        state["failed"] = dict(previous.get("failed") or {})
        old = Path(previous["folder"]) if previous.get("folder") else folder
        if old != folder and state["parts"]:
            # The game became known (or changed) after the first parts were
            # written: take what is there along.
            folder.mkdir(parents=True, exist_ok=True)
            for src in partial_paths(old, key):
                if src.exists():
                    os.replace(src, folder / src.name)
    folder.mkdir(parents=True, exist_ok=True)
    parts_dir = folder / f"{key}{PARTS}"

    by_index = {seg.index: seg for seg in session.segments}
    changed = False
    while True:
        index = len(state["parts"])
        seg = by_index.get(index)
        if seg is None or str(index) in state["failed"]:
            break
        try:
            state["parts"].append(export_part(session, seg, parts_dir))
            changed = True
        except OSError as err:
            if err.errno == errno.ENOSPC:
                raise  # nothing wrong with the segment: it is exported once there is room
            state["failed"][str(index)] = f"{type(err).__name__}: {err}"
            break
        except Exception as err:  # one bad segment must not take the others with it
            state["failed"][str(index)] = f"{type(err).__name__}: {err}"
            break

    parts = state["parts"]
    # Parts written before the playlist listed fragments: look into them now.
    den = session.timebase[1]
    for part in parts:
        if "fragments" not in part:
            begins = Fraction(by_index[part["index"]].info["first_pts"], den)
            part["fragments"] = part_fragments(
                parts_dir / part["file"], den * 256, begins, Fraction(part["duration_s"]).limit_denominator(den * 256)
            )
            changed = True
    if parts and (changed or not (folder / f"{key}{PLAYLIST}").exists()):
        session.segments = [by_index[p["index"]] for p in parts]
        macro, cursor = convert_events(session, {p["index"]: p["frames"] for p in parts})
        for suffix, events in ((MACRO_EVENTS, macro), (CURSOR_EVENTS, cursor)):
            _replace(folder / f"{key}{suffix}", "".join(json.dumps(e, separators=(",", ":")) + "\n" for e in events))
        # Last, so that a reader of the playlist finds every part it names.
        _replace(folder / f"{key}{PLAYLIST}", playlist_text(key, parts))

    state.update(
        folder=str(folder),
        playlist=str(folder / f"{key}{PLAYLIST}") if parts else None,
        segments=len(parts),
        frames=sum(p["frames"] for p in parts),
        duration_s=sum(p["duration_s"] for p in parts),
        updated_at=time.time(),
    )
    return state
