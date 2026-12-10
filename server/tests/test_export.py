import json

import av
import pytest

from fractions import Fraction

from gamecap import export_lumine, export_partial, verify
from gamecap import reader as gr

from conftest import FPS, SessionBuilder


def load(path):
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]


def frame_ms(frame: int) -> float:
    return (frame + 0.5) * 1000 / FPS


def test_synthetic_session_is_consistent(session: SessionBuilder):
    report = verify.verify(session.dir)
    assert report.errors == []


def test_export_layout_and_video(session: SessionBuilder, tmp_path):
    result = export_lumine.export_session(session.dir, tmp_path / "out")
    assert result.video.parent.name == "testgame"
    assert result.video.name == f"{session.sid}.mp4"
    assert result.macro_events.name == f"{session.sid}.macroEvents.jsonl"
    assert result.cursor_events.name == f"{session.sid}.mouseMoveToMacroEvents.jsonl"
    assert result.frames == 150 and result.notes == []
    assert not list(result.video.parent.glob("*.tmp"))

    with av.open(str(result.video)) as c:
        v = c.streams.video[0]
        times = sorted(float(p.pts * p.time_base) for p in c.demux(v) if p.size)
    # Every frame of both segments, exactly one frame apart, starting at 0.
    assert len(times) == 150
    assert times[0] == 0
    assert all(abs((b - a) * FPS - 1) < 1e-6 for a, b in zip(times, times[1:]))

    with av.open(str(result.video)) as c:
        assert sum(1 for _ in c.decode(video=0)) == 150
    with av.open(str(result.video)) as c:
        a = c.streams.audio[0]
        packets = [(p.pts, p.duration) for p in c.demux(a) if p.size]
        assert all(b[0] >= a_[0] + a_[1] for a_, b in zip(packets, packets[1:]))  # no overlap
        assert float(packets[-1][0] * a.time_base) > 2.3  # audio of the second segment is there


def test_export_events(session: SessionBuilder, tmp_path):
    result = export_lumine.export_session(session.dir, tmp_path / "out")
    macro = load(result.macro_events)

    def approx(a, b):
        return abs(a - b) < 0.01

    keys = [(e["type"], e["keyCode"], e["time"]) for e in macro if e["type"] in (0, 1)]
    expected = [
        (0, 0x57, 0.0),  # W held when the recording starts
        (0, 160, frame_ms(6)),  # left shift, told apart from right
        (1, 160, frame_ms(8)),
        (0, 163, frame_ms(10)),  # right ctrl
        (1, 163, frame_ms(12)),
        (0, 0x44, frame_ms(50)),
        (1, 0x44, frame_ms(95)),  # released in the second segment, on the joined timeline
        (1, 0x57, frame_ms(100)),  # focus lost: synthetic release
        (0, 0x57, frame_ms(110)),  # focus back with W held: pressed again
        (1, 0x57, frame_ms(130)),
    ]
    assert len(keys) == len(expected)
    for got, want in zip(keys, expected):
        assert got[:2] == want[:2] and approx(got[2], want[2]), (got, want)

    # Key events carry the same fields as the original dataset.
    assert macro[0] == {"type": 0, "keyCode": 0x57, "mouseX": 0, "mouseY": 0, "time": 0.0}

    moves = [e for e in macro if e["type"] == 3]
    assert [(e["mouseX"], e["mouseY"]) for e in moves] == [(5, -2), (-7, 4)]
    assert approx(moves[1]["time"], frame_ms(120))

    buttons = [e for e in macro if e["type"] in (4, 5)]
    assert [(e["type"], e["mouseButton"]) for e in buttons] == [(4, "Left"), (5, "Left")]  # side buttons dropped
    wheel = [e for e in macro if e["type"] == 6]
    assert len(wheel) == 1 and wheel[0]["mouseY"] == -120

    assert [e["time"] for e in macro] == sorted(e["time"] for e in macro)

    cursor = load(result.cursor_events)
    # Window is 3840x2160, video 1920x1080: positions are scaled to the video.
    assert [(e["type"], e["mouseX"], e["mouseY"]) for e in cursor] == [(2, 960, 540), (2, 480, 270)]


def test_lumine_key_code_mapping():
    def key(scan, vk, flags=0):
        return gr.Event(0, gr.EV_KEY, flags, scan, vk, 0)

    assert export_lumine.lumine_key_code(key(0x2A, 0x10)) == 160
    assert export_lumine.lumine_key_code(key(0x36, 0x10)) == 161
    assert export_lumine.lumine_key_code(key(0x1D, 0x11)) == 162
    assert export_lumine.lumine_key_code(key(0x1D, 0x11, gr.EVF_E0)) == 163
    assert export_lumine.lumine_key_code(key(0x38, 0x12)) == 164
    assert export_lumine.lumine_key_code(key(0x38, 0x12, gr.EVF_E0)) == 165
    assert export_lumine.lumine_key_code(key(0x11, 0x57)) == 0x57


def test_game_folder_name():
    def name(*targets, platform="windows"):
        session = gr.Session.__new__(gr.Session)
        session.meta = {"targets": list(targets), "platform": platform}
        return export_lumine.game_folder_name(session)

    # The executable, not the title: titles change with language and version.
    assert name({"exe": "yuanshen.exe", "title": "原神"}) == "yuanshen"
    assert name({"exe": "eldenring.exe", "title": "ELDEN RING™ 1.16 (120 fps)"}) == "eldenring"
    assert name({"exe": "My Game-x64.exe", "title": ""}) == "my_game_x64"
    # No usable executable name: the title, in whatever script it is written.
    assert name({"exe": "", "title": "原神"}) == "原神"
    assert name({"title": "Test Game: Deluxe"}) == "test_game_deluxe"
    assert name({"exe": "", "title": "™ ::"}) == "unknown"
    assert name() == "unknown"
    # macOS: the application name; executables are often named after the engine.
    mac = {"exe": "chowdren", "title": "Baba Is You", "class": "Baba Is You"}
    assert name(mac, platform="macos") == "baba_is_you"
    assert name({"exe": "chowdren", "title": ""}, platform="macos") == "chowdren"


@pytest.mark.parametrize("tail", [1, -1, 2, -2])
def test_difference_at_the_very_end_is_tolerated(tmp_path, tail):
    """Stopping a recording can leave the last packet on one side only."""
    session = SessionBuilder(tmp_path / "local", tail=tail)
    session.build()

    report = verify.verify(session.dir)
    assert report.errors == [] and report.tail_diff == -tail
    assert sum("readers leave it out" in n for n in report.notes) == 1
    assert verify.verify(session.dir, strict_tail=True).errors

    result = export_lumine.export_session(session.dir, tmp_path / "out")
    assert result.frames == 150 + min(tail, 0)
    assert len(result.notes) == 1
    with av.open(str(result.video)) as c:
        assert sum(1 for p in c.demux(c.streams.video[0]) if p.size) == result.frames
    # Events still land on the frames that exist.
    keys = [e for e in load(result.macro_events) if e["type"] in (0, 1)]
    assert abs(keys[-1]["time"] - frame_ms(130)) < 0.01


def test_a_very_short_recording_cut_inside_b_frames_is_consistent(tmp_path):
    """Started and stopped at once: a handful of frames, the last ones in
    display order never written."""

    class Short(SessionBuilder):
        SEGMENTS = (6,)

    session = Short(tmp_path / "local")
    session.build()
    # Cut the stream after its third packet, the way stopping does: in file
    # order, so frames that are displayed earlier but stored later are lost.
    info = session.segments[0]
    frames = session.dir / info["frames_file"]
    frames.write_bytes(frames.read_bytes()[: 16 + 24 * 3])
    info["frame_count"] = 3
    (session.dir / "seg_00000.json").write_text(json.dumps(info), encoding="utf-8")
    manifest = json.loads((session.dir / "manifest.json").read_text())
    manifest["total_frames"] = 3
    (session.dir / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")

    pts = sorted(f.pts for f in gr.Session(session.dir).segments[0].frames())
    assert pts != [0, 1, 2]  # the cut really left a hole
    # The video still holds all six packets here; only the frame log matters.
    report = verify.verify(session.dir, video_dir=tmp_path / "nowhere")
    gap_errors = [e for e in report.errors if "gap" in e]
    assert gap_errors == []
    assert any("cut inside a group of B-frames" in n for n in report.notes)


def test_larger_difference_at_the_end_is_an_error(tmp_path):
    session = SessionBuilder(tmp_path / "local", tail=verify.TAIL_SLACK + 1)
    session.build()
    report = verify.verify(session.dir)
    assert any("video has 60 frames, frame log has 63" in e for e in report.errors) and report.tail_diff == 0


def test_difference_in_an_earlier_segment_is_an_error(session: SessionBuilder):
    # Drop the last record of segment 0: same kind of difference, wrong place.
    info = session.segments[0]
    path = session.dir / info["frames_file"]
    path.write_bytes(path.read_bytes()[:-24])
    info["frame_count"] -= 1
    (session.dir / "seg_00000.json").write_text(json.dumps(info), encoding="utf-8")
    assert any("segment 0: video has 90 frames, frame log has 89" in e for e in verify.verify(session.dir).errors)



def test_audio_goes_to_the_segment_its_middle_lies_in():
    tb = Fraction(1, 48000)
    start, end = Fraction(5), Fraction(10)
    inside = lambda pts: export_lumine.audio_in_segment(pts, 1024, tb, start, end)  # noqa: E731
    assert not inside(5 * 48000 - 600)  # mostly before the segment: the previous one's
    assert inside(5 * 48000 - 500)  # mostly inside
    assert inside(10 * 48000 - 600)
    assert not inside(10 * 48000 - 500)  # mostly after: the next one's
    assert export_lumine.audio_in_segment(99 * 48000, 1024, tb, start, None)  # the last segment has no end


def test_partial_export_segment_by_segment(session: SessionBuilder, tmp_path):
    """The library call the server makes each time a segment has arrived."""
    out = tmp_path / "out"
    second = session.dir / "seg_00001.json"
    held_back = second.read_text()
    second.unlink()  # only the first segment is there yet

    state = export_partial.advance(session.dir, out)
    assert [p["frames"] for p in state["parts"]] == [90] and state["failed"] == {}
    playlist = out / "testgame" / f"{session.sid}.m3u8"
    assert state["playlist"] == str(playlist) and state["segments"] == 1 and state["frames"] == 90
    assert abs(state["duration_s"] - 1.5) < 1e-9

    # Nothing new: nothing is rewritten.
    stamp = playlist.stat().st_mtime_ns
    assert export_partial.advance(session.dir, out, state)["parts"] == state["parts"]
    assert playlist.stat().st_mtime_ns == stamp

    second.write_text(held_back)
    state = export_partial.advance(session.dir, out, state)
    assert [p["frames"] for p in state["parts"]] == [90, 60]
    assert state["parts"][0]["init"] == state["parts"][1]["init"]  # one header for the whole session
    text = playlist.read_text()
    assert text.count("#EXT-X-MAP") == 1 and "#EXTINF:1.500000," in text and "#EXTINF:1.000000," in text
    assert f"{session.sid}.parts/00001.m4s" in text

    # The events are those of the finished export.
    final = export_lumine.export_session(session.dir, tmp_path / "final")
    assert (out / "testgame" / f"{session.sid}.macroEvents.jsonl").read_text() == final.macro_events.read_text()
    assert (out / "testgame" / f"{session.sid}.mouseMoveToMacroEvents.jsonl").read_text() == final.cursor_events.read_text()


def test_partial_export_follows_the_game_to_its_folder(session: SessionBuilder, tmp_path):
    out = tmp_path / "out"
    second = session.dir / "seg_00001.json"
    held_back = second.read_text()
    second.unlink()
    # The first segment arrives before the game is known.
    state = export_partial.advance(session.dir, out, game="unknown")
    assert (out / "unknown" / f"{session.sid}.m3u8").exists()

    second.write_text(held_back)
    state = export_partial.advance(session.dir, out, state)
    folder = out / "testgame"
    assert state["folder"] == str(folder) and len(state["parts"]) == 2
    assert sorted(p.name for p in folder.iterdir()) == sorted(
        f"{session.sid}{suffix}" for suffix in (".m3u8", ".parts", ".macroEvents.jsonl", ".mouseMoveToMacroEvents.jsonl")
    )
    assert not list((out / "unknown").iterdir())
    with av.open(str(folder / f"{session.sid}.m3u8")) as c:
        assert sum(1 for p in c.demux(c.streams.video[0]) if p.size) == 150
