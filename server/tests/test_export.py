import json

import av

from gamecap import export_lumine, verify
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
    assert result.video.parent.name == "test_game_deluxe"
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
