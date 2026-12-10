"""Drives the HTTP API the way the uploader does."""

import hashlib
import json
import os
import shutil
import struct
import threading
import time
from pathlib import Path

import av
import pytest
from fastapi.testclient import TestClient

from gamecap import reader as gr
from gamecap.server.app import create_app
from gamecap.server.jobs import Jobs
from gamecap.server.storage import Storage, safe_video_name
from gamecap.server.worker import SubprocessRunner, WorkerError

from conftest import SessionBuilder

HEADERS = {"X-Gamecap-Client": "client-a"}


@pytest.fixture
def server(tmp_path):
    app = create_app(tmp_path / "data", tmp_path / "data" / "exports" / "lumine", background_jobs=False)
    with TestClient(app) as client:
        client.headers.update(HEADERS)
        yield client, app, tmp_path / "data"


def nothing_waiting(jobs) -> bool:
    stats = jobs.stats()
    return not any(stats["waiting"].values()) and not any(stats["running"].values())


def digest(path: Path) -> dict:
    data = path.read_bytes()
    return {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}


def files_of(session: SessionBuilder, index: int) -> dict[str, Path]:
    info = session.segments[index]
    return {
        "frames": session.dir / info["frames_file"],
        "events": session.dir / info["events_file"],
        "video": session.dir / info["video_file"],
    }


def upload_file(client, sid, index, kind, path: Path, chunk=4000, start=0):
    data = path.read_bytes()
    offset = start
    while offset < len(data):
        r = client.put(
            f"/api/v1/sessions/{sid}/segments/{index}/files/{kind}",
            params={"offset": offset},
            content=data[offset : offset + chunk],
        )
        assert r.status_code == 200, r.text
        offset += chunk
        assert r.json()["size"] == min(offset, len(data))


def upload_segment(client, session: SessionBuilder, index: int, kinds=("frames", "events", "video")):
    sid = session.sid
    paths = files_of(session, index)
    for kind in kinds:
        upload_file(client, sid, index, kind, paths[kind])
    body = {"segment": session.segments[index], "files": {k: digest(paths[k]) for k in kinds}}
    return client.post(f"/api/v1/sessions/{sid}/segments/{index}/complete", json=body)


def upload_all(client, session: SessionBuilder):
    sid = session.sid
    assert client.put(f"/api/v1/sessions/{sid}/meta", content=(session.dir / "meta.json").read_bytes()).status_code == 204
    for index in range(len(session.segments)):
        assert upload_segment(client, session, index).status_code == 204
    manifest = json.loads((session.dir / "manifest.json").read_text())
    return client.post(
        f"/api/v1/sessions/{sid}/complete",
        json={"manifest": manifest, "aborted": False, "segments": list(range(len(session.segments)))},
    )


def test_full_upload_is_stored_checked_and_exported(server, session):
    client, app, data = server
    assert upload_all(client, session).status_code == 204

    stored = data / "sessions" / session.sid
    # Byte-identical copies, in the recorder's own layout.
    for index in range(2):
        for kind, src in files_of(session, index).items():
            assert (stored / src.name).read_bytes() == src.read_bytes()
    assert not (stored / ".upload").exists()
    assert gr.Session(stored).manifest["segment_count"] == 2

    app.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{session.sid}").json()
    assert detail["status"] == "complete"
    assert detail["validation_ok"] is True, detail["detail"]["validation"]
    assert detail["tail_diff"] == 0
    assert detail["frames"] == 150 and detail["segments"] == 2 and detail["game"] == "Test Game: Deluxe"
    assert detail["exported"] is True
    export = detail["detail"]["export"]
    assert Path(export["video"]).exists() and export["frames"] == 150
    assert Path(export["macro_events"]).parent == data / "exports" / "lumine" / "testgame"

    listing = client.get("/api/v1/sessions").json()["sessions"]
    assert [s["session_id"] for s in listing] == [session.sid]


def test_difference_at_the_end_is_marked_not_failed(server, tmp_path):
    client, app, _data = server
    session = SessionBuilder(tmp_path / "local", tail=-1)  # the video's last packet has no frame record
    session.build()
    assert upload_all(client, session).status_code == 204
    app.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{session.sid}").json()
    assert detail["validation_ok"] is True and detail["tail_diff"] == 1
    assert detail["detail"]["validation"]["tail_diff"] == 1
    assert detail["exported"] is True and detail["detail"]["export"]["frames"] == 149


def test_restart_finishes_an_interrupted_export(server, session, monkeypatch):
    client, app, data = server
    assert upload_all(client, session).status_code == 204

    # The server is stopped while the export is running.
    def killed(*_args, **_kwargs):
        raise KeyboardInterrupt

    with monkeypatch.context() as patch:
        patch.setattr("gamecap.export_lumine.export_session", killed)
        with pytest.raises(KeyboardInterrupt):
            app.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{session.sid}").json()
    assert detail["validation_ok"] is True and detail["exported"] is False
    checked_at = detail["detail"]["validation"]["checked_at"]

    # Started again on the same data: the export is made up for, the check is not repeated.
    restarted = create_app(data, data / "exports" / "lumine", background_jobs=False)
    restarted.state.jobs.enqueue_unfinished()
    restarted.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{session.sid}").json()
    assert detail["exported"] is True and Path(detail["detail"]["export"]["video"]).exists()
    assert detail["detail"]["validation"]["checked_at"] == checked_at

    # Nothing is left to do after that, and sessions still uploading are left alone.
    restarted.state.jobs.enqueue_unfinished()
    assert nothing_waiting(restarted.state.jobs)


def test_restart_leaves_unfinished_uploads_alone(server, session):
    client, app, _data = server
    client.put(f"/api/v1/sessions/{session.sid}/meta", content=(session.dir / "meta.json").read_bytes())
    assert upload_segment(client, session, 0).status_code == 204
    app.state.jobs.run_pending()  # the segment's own export
    app.state.jobs.enqueue_unfinished()
    assert nothing_waiting(app.state.jobs)


def test_resume_and_offset_conflict(server, session):
    client, _app, _data = server
    sid = session.sid
    video = files_of(session, 0)["video"]
    url = f"/api/v1/sessions/{sid}/segments/0/files/video"

    assert client.get(url).status_code == 404  # nothing yet: the client starts at 0
    client.put(url, params={"offset": 0}, content=video.read_bytes()[:3000])
    assert client.get(url).json() == {"size": 3000}

    # A chunk at the wrong place is refused and tells the client where to go.
    r = client.put(url, params={"offset": 5000}, content=b"x" * 10)
    assert r.status_code == 409 and r.json()["size"] == 3000

    upload_file(client, sid, 0, "video", video, start=3000)
    assert client.get(url).json() == {"size": video.stat().st_size}


def test_corrupted_upload_is_rejected_then_accepted(server, session):
    client, _app, data = server
    sid = session.sid
    paths = files_of(session, 0)
    upload_file(client, sid, 0, "frames", paths["frames"])
    upload_file(client, sid, 0, "events", paths["events"])
    broken = bytearray(paths["video"].read_bytes())
    broken[100] ^= 0xFF
    client.put(f"/api/v1/sessions/{sid}/segments/0/files/video", params={"offset": 0}, content=bytes(broken))

    body = {"segment": session.segments[0], "files": {k: digest(p) for k, p in paths.items()}}
    r = client.post(f"/api/v1/sessions/{sid}/segments/0/complete", json=body)
    assert r.status_code == 422 and r.json()["mismatch"] == ["video"]
    assert not (data / "sessions" / sid / "seg_00000.json").exists()  # not sealed

    assert client.delete(f"/api/v1/sessions/{sid}/segments/0/files/video").status_code == 204
    upload_file(client, sid, 0, "video", paths["video"])
    assert client.post(f"/api/v1/sessions/{sid}/segments/0/complete", json=body).status_code == 204


def test_repeated_requests_are_harmless(server, session):
    client, app, _data = server
    assert upload_all(client, session).status_code == 204
    sid = session.sid

    # The uploader lost its markers and starts over: sizes are reported,
    # nothing needs to be sent, completing again succeeds.
    paths = files_of(session, 1)
    url = f"/api/v1/sessions/{sid}/segments/1/files/video"
    assert client.get(url).json() == {"size": paths["video"].stat().st_size}
    r = client.put(url, params={"offset": 0}, content=b"again")
    assert r.status_code == 409 and r.json()["size"] == paths["video"].stat().st_size
    manifest = json.loads((session.dir / "manifest.json").read_text())
    again = client.post(f"/api/v1/sessions/{sid}/complete", json={"manifest": manifest, "aborted": False, "segments": [0, 1]})
    assert again.status_code == 204
    app.state.jobs.run_pending()
    assert client.get(f"/api/v1/sessions/{sid}").json()["validation_ok"] is True


def test_aborted_session_without_manifest(server, session):
    client, app, _data = server
    sid = session.sid
    client.put(f"/api/v1/sessions/{sid}/meta", content=(session.dir / "meta.json").read_bytes())
    assert upload_segment(client, session, 0).status_code == 204
    r = client.post(f"/api/v1/sessions/{sid}/complete", json={"manifest": None, "aborted": True, "segments": [0]})
    assert r.status_code == 204
    app.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{sid}").json()
    assert detail["status"] == "aborted" and detail["segments"] == 1
    assert detail["validation_ok"] is True, detail["detail"]["validation"]


def test_segment_without_video_is_flagged(server, session):
    client, app, _data = server
    sid = session.sid
    client.put(f"/api/v1/sessions/{sid}/meta", content=(session.dir / "meta.json").read_bytes())
    assert upload_segment(client, session, 0, kinds=("frames", "events")).status_code == 204
    client.post(f"/api/v1/sessions/{sid}/complete", json={"manifest": None, "aborted": True, "segments": [0]})
    app.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{sid}").json()
    assert detail["validation_ok"] is False
    assert any("video: not uploaded" in e for e in detail["detail"]["validation"]["errors"])


def test_completing_with_missing_segments_is_refused(server, session):
    client, _app, _data = server
    sid = session.sid
    assert upload_segment(client, session, 0).status_code == 204
    r = client.post(f"/api/v1/sessions/{sid}/complete", json={"manifest": None, "aborted": False, "segments": [0, 1]})
    assert r.status_code == 409 and r.json()["missing"] == [1]


def test_sessions_belong_to_their_client(server, session):
    client, _app, _data = server
    sid = session.sid
    assert client.put(f"/api/v1/sessions/{sid}/meta", content=b"{}").status_code == 204
    r = client.put(f"/api/v1/sessions/{sid}/meta", content=b"{}", headers={"X-Gamecap-Client": "someone-else"})
    assert r.status_code == 409


@pytest.mark.parametrize(
    "path",
    [
        "/api/v1/sessions/..%2F..%2Fetc/meta",
        "/api/v1/sessions/a.b/meta",
        "/api/v1/sessions/" + "x" * 80 + "/meta",
    ],
)
def test_bad_session_ids_are_rejected(server, path):
    client, _app, data = server
    assert client.put(path, content=b"{}").status_code in (400, 404)
    assert list((data / "sessions").iterdir()) == []


def test_bad_kinds_and_indices_are_rejected(server):
    client, _app, _data = server
    assert client.put("/api/v1/sessions/s1/segments/0/files/passwd", params={"offset": 0}, content=b"x").status_code == 400
    assert client.put("/api/v1/sessions/s1/segments/-1/files/video", params={"offset": 0}, content=b"x").status_code == 400
    assert client.put("/api/v1/sessions/s1/segments/abc/files/video", params={"offset": 0}, content=b"x").status_code == 422


def test_video_names_from_clients_cannot_escape(server, session):
    assert safe_video_name("..\\..\\windows\\evil.mkv", 3) == "evil.mkv"
    assert safe_video_name("../../etc/passwd", 3) == "seg_00003.mkv"
    assert safe_video_name("seg_00000.json", 0) == "seg_00000.mkv"
    assert safe_video_name("server.json", 1) == "seg_00001.mkv"
    assert safe_video_name("2026-01-01 00-00-00.mkv", 0) == "2026-01-01 00-00-00.mkv"

    client, _app, data = server
    sid = session.sid
    info = dict(session.segments[0], video_file="..\\..\\..\\escape.mkv")
    paths = files_of(session, 0)
    for kind, p in paths.items():
        upload_file(client, sid, 0, kind, p)
    body = {"segment": info, "files": {k: digest(p) for k, p in paths.items()}}
    assert client.post(f"/api/v1/sessions/{sid}/segments/0/complete", json=body).status_code == 204
    assert (data / "sessions" / sid / "escape.mkv").exists()
    assert not (data.parent / "escape.mkv").exists()


# -- exporting while the session is still arriving -----------------------------


def playlist_frames(playlist: Path) -> list[float]:
    """Display times of every video frame a player gets from the playlist."""
    with av.open(str(playlist)) as c:
        v = c.streams.video[0]
        return sorted(float(p.pts * p.time_base) for p in c.demux(v) if p.size)


def first_decode_time(part: Path, timescale: int) -> float:
    """Where the part says its video starts on the session's timeline."""
    data = part.read_bytes()
    at = data.index(b"tfdt")
    version = data[at + 4]
    return struct.unpack_from(">Q" if version else ">I", data, at + 8)[0] / timescale


def test_each_sealed_segment_extends_the_partial_export(server, session):
    client, app, data = server
    sid = session.sid
    folder = data / "exports" / "lumine" / "testgame"
    playlist = folder / f"{sid}.m3u8"
    events = folder / f"{sid}.macroEvents.jsonl"
    client.put(f"/api/v1/sessions/{sid}/meta", content=(session.dir / "meta.json").read_bytes())

    # First segment: one part, already a complete video of what has arrived.
    assert upload_segment(client, session, 0).status_code == 204
    app.state.jobs.run_pending()
    assert client.get(f"/api/v1/sessions/{sid}").json()["partial_segments"] == 1
    text = playlist.read_text()
    assert text.count("#EXTINF") == 1 and text.rstrip().endswith("#EXT-X-ENDLIST")
    times = playlist_frames(playlist)
    assert len(times) == 90
    first_part = folder / f"{sid}.parts" / "00000.m4s"
    before = (first_part.stat().st_mtime_ns, first_part.read_bytes())
    lines_before = events.read_text().splitlines()
    assert lines_before and json.loads(lines_before[-1])["time"] < 90 * 1000 / 60

    # Second segment: the same video made longer; the first part is not touched.
    assert upload_segment(client, session, 1).status_code == 204
    app.state.jobs.run_pending()
    assert client.get(f"/api/v1/sessions/{sid}").json()["partial_segments"] == 2
    assert playlist.read_text().count("#EXTINF") == 2
    times = playlist_frames(playlist)
    assert len(times) == 150
    assert all(abs((b - a) * 60 - 1) < 1e-6 for a, b in zip(times, times[1:]))
    assert (first_part.stat().st_mtime_ns, first_part.read_bytes()) == before
    # The second part starts where the first one ends, to the frame.
    assert first_decode_time(folder / f"{sid}.parts" / "00001.m4s", 60 * 256) == 90 / 60
    with av.open(str(playlist)) as c:
        assert sum(1 for _ in c.decode(video=0)) == 150
    lines = events.read_text().splitlines()
    assert lines[: len(lines_before)] == lines_before and len(lines) > len(lines_before)
    assert not list(folder.rglob("*.tmp"))

    # Complete: the single file replaces the playlist and its parts.
    manifest = json.loads((session.dir / "manifest.json").read_text())
    r = client.post(f"/api/v1/sessions/{sid}/complete", json={"manifest": manifest, "aborted": False, "segments": [0, 1]})
    assert r.status_code == 204
    app.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{sid}").json()
    assert detail["exported"] is True and detail["validation_ok"] is True and detail["partial_segments"] == 0
    assert (folder / f"{sid}.mp4").exists() and events.exists()
    assert not playlist.exists() and not (folder / f"{sid}.parts").exists()
    assert events.read_text().splitlines() == lines  # the same events, now final


def test_partial_export_can_be_turned_off(tmp_path, session):
    app = create_app(tmp_path / "data", tmp_path / "data" / "exports" / "lumine", background_jobs=False, partial=False)
    with TestClient(app) as client:
        client.headers.update(HEADERS)
        client.put(f"/api/v1/sessions/{session.sid}/meta", content=(session.dir / "meta.json").read_bytes())
        assert upload_segment(client, session, 0).status_code == 204
        app.state.jobs.run_pending()
        assert not (tmp_path / "data" / "exports").exists()


def test_a_segment_that_cannot_be_exported_stops_the_partial_export_there(server, session):
    client, app, data = server
    sid = session.sid
    client.put(f"/api/v1/sessions/{sid}/meta", content=(session.dir / "meta.json").read_bytes())
    assert upload_segment(client, session, 0, kinds=("frames", "events")).status_code == 204  # no video
    assert upload_segment(client, session, 1).status_code == 204
    app.state.jobs.run_pending()
    partial = client.get(f"/api/v1/sessions/{sid}").json()["detail"]["partial"]
    assert partial["parts"] == [] and list(partial["failed"]) == ["0"]
    assert not list((data / "exports").rglob("*.m3u8"))
    # It is not tried again and again.
    app.state.jobs.enqueue_unfinished()
    assert nothing_waiting(app.state.jobs)


def test_restart_catches_up_on_segments_that_arrived_before_it(server, session):
    client, app, data = server
    sid = session.sid
    client.put(f"/api/v1/sessions/{sid}/meta", content=(session.dir / "meta.json").read_bytes())
    assert upload_segment(client, session, 0).status_code == 204
    assert upload_segment(client, session, 1).status_code == 204
    # Stopped before any of it was exported.
    restarted = create_app(data, data / "exports" / "lumine", background_jobs=False)
    restarted.state.jobs.enqueue_unfinished()
    restarted.state.jobs.run_pending()
    assert client.get(f"/api/v1/sessions/{sid}").json()["partial_segments"] == 2
    restarted.state.jobs.enqueue_unfinished()
    assert nothing_waiting(restarted.state.jobs)


def test_exports_are_named_by_the_server_not_by_the_uploaded_meta(server, session):
    client, app, data = server
    sid = session.sid
    meta = json.loads((session.dir / "meta.json").read_text())
    meta["session_id"] = "../../escaped"
    client.put(f"/api/v1/sessions/{sid}/meta", content=json.dumps(meta).encode())
    for index in range(2):
        assert upload_segment(client, session, index).status_code == 204
    app.state.jobs.run_pending()
    folder = data / "exports" / "lumine" / "testgame"
    assert (folder / f"{sid}.m3u8").exists()
    manifest = json.loads((session.dir / "manifest.json").read_text())
    client.post(f"/api/v1/sessions/{sid}/complete", json={"manifest": manifest, "aborted": False, "segments": [0, 1]})
    app.state.jobs.run_pending()
    assert (folder / f"{sid}.mp4").exists()
    assert not list(data.parent.rglob("escaped*"))


# -- running the work ------------------------------------------------------------


class RecordingRunner:
    """Stands in for the real work and notes what ran when."""

    def __init__(self, seconds=0.05):
        self.seconds = seconds
        self.lock = threading.Lock()
        self.active: dict[str, int] = {}
        self.peak_per_session: dict[str, int] = {}
        self.peak = {"advance": 0, "finish": 0}
        self.now = {"advance": 0, "finish": 0}
        self.calls: list[tuple[str, str]] = []

    def run(self, name, timeout=None, **arguments):
        sid = Path(arguments["session_dir"]).name
        lane = "advance" if name == "advance" else "finish"
        with self.lock:
            self.calls.append((name, sid))
            self.active[sid] = self.active.get(sid, 0) + 1
            self.peak_per_session[sid] = max(self.peak_per_session.get(sid, 0), self.active[sid])
            self.now[lane] += 1
            self.peak[lane] = max(self.peak[lane], self.now[lane])
        time.sleep(self.seconds)
        with self.lock:
            self.active[sid] -= 1
            self.now[lane] -= 1
        if name == "advance":
            parts = (arguments["previous"] or {}).get("parts") or []
            return {"parts": parts + [{"index": len(parts)}], "failed": {}}
        if name == "validate":
            return {"errors": [], "notes": [], "tail_diff": 0}
        return {"video": "/nowhere/x.mp4", "macro_events": "", "cursor_events": "", "frames": 0, "duration_s": 0, "notes": []}


def wait_until(condition, seconds=10.0):
    deadline = time.time() + seconds
    while time.time() < deadline:
        if condition():
            return True
        time.sleep(0.01)
    return False


def test_sessions_are_worked_on_in_parallel_and_each_in_order(tmp_path):
    storage = Storage(tmp_path / "data")
    sids = [f"s{i}" for i in range(6)]
    for sid in sids:
        storage.put_meta(sid, "client-a", b"{}")
    runner = RecordingRunner()
    jobs = Jobs(storage, tmp_path / "exports", runner=runner, workers=3, finish_workers=1)
    jobs.start()
    try:
        for _ in range(3):  # three segments each, arriving faster than they are exported
            for sid in sids:
                jobs.segment_sealed(sid)
        assert wait_until(lambda: nothing_waiting(jobs))
        # Several sessions at once, never more than the workers there are ...
        assert 2 <= runner.peak["advance"] <= 3
        # ... and never two pieces of work on one session.
        assert set(runner.peak_per_session.values()) == {1}
        # Segments that piled up were taken in one go, not one run each.
        assert all(1 <= sum(1 for name, s in runner.calls if s == sid) <= 3 for sid in sids)

        for sid in sids:
            storage.update_state(sid, status="complete")
            jobs.session_complete(sid)
        assert wait_until(lambda: nothing_waiting(jobs))
        assert runner.peak["finish"] == 1  # one at a time, as configured
        assert all(storage.load_state(sid)["validation"]["ok"] for sid in sids)
    finally:
        jobs.stop()


def test_finishing_does_not_hold_up_segments_of_other_sessions(tmp_path):
    storage = Storage(tmp_path / "data")
    for sid in ("long", "live"):
        storage.put_meta(sid, "client-a", b"{}")
    storage.update_state("long", status="complete")

    class Slow(RecordingRunner):
        def run(self, name, timeout=None, **arguments):
            self.seconds = 1.0 if name == "validate" else 0.01
            return super().run(name, timeout, **arguments)

    runner = Slow()
    jobs = Jobs(storage, tmp_path / "exports", runner=runner, workers=1, finish_workers=1)
    jobs.start()
    try:
        jobs.session_complete("long")
        assert wait_until(lambda: jobs.stats()["running"]["finish"] == 1)
        jobs.segment_sealed("live")
        # The live session's segment is exported while the long one is still being checked.
        assert wait_until(lambda: "partial" in storage.load_state("live"), seconds=0.8)
        assert jobs.stats()["running"]["finish"] == 1
    finally:
        jobs.stop()


def test_work_runs_in_a_process_of_its_own(session, tmp_path):
    runner = SubprocessRunner()
    report = runner.run("validate", session_dir=str(session.dir), require_manifest=True)
    assert report == {"errors": [], "notes": report["notes"], "tail_diff": 0} and report["notes"]

    partial = runner.run("advance", session_dir=str(session.dir), out_dir=str(tmp_path / "out"), previous=None)
    assert [p["frames"] for p in partial["parts"]] == [90, 60]
    assert len(playlist_frames(Path(partial["playlist"]))) == 150

    # A process that dies takes nothing else with it; the caller is told why.
    with pytest.raises(WorkerError, match="validate failed"):
        runner.run("validate", session_dir=str(tmp_path / "missing"), require_manifest=True)


# -- many machines, long recordings, a server that can fail --------------------


def disk_with(monkeypatch, free: int):
    usage = shutil.disk_usage(".")
    monkeypatch.setattr(shutil, "disk_usage", lambda _path: usage._replace(free=free))


@pytest.fixture
def guarded(tmp_path):
    """A server that keeps 1 GiB of its disk free."""
    data = tmp_path / "data"
    app = create_app(data, data / "exports" / "lumine", background_jobs=False, min_free_bytes=1 << 30)
    with TestClient(app) as client:
        client.headers.update(HEADERS)
        yield client, app, data


def test_uploads_are_refused_while_the_disk_is_nearly_full(guarded, session, monkeypatch):
    client, _app, data = guarded
    sid = session.sid
    video = files_of(session, 0)["video"]
    url = f"/api/v1/sessions/{sid}/segments/0/files/video"

    disk_with(monkeypatch, 100 << 20)
    r = client.put(url, params={"offset": 0}, content=video.read_bytes()[:3000])
    assert r.status_code == 507 and r.json()["free_bytes"] == 100 << 20 and r.json()["min_free_bytes"] == 1 << 30
    assert client.get(url).status_code == 404  # nothing was taken
    health = client.get("/healthz").json()
    assert health["ok"] is True and health["accepting_uploads"] is False
    assert client.get("/api/v1/sessions").json()["disk"]["accepting_uploads"] is False

    # Room again: the uploader's next attempt goes through from the start.
    disk_with(monkeypatch, 50 << 30)
    upload_file(client, sid, 0, "video", video)
    assert client.get(url).json() == {"size": video.stat().st_size}
    assert client.get("/healthz").json()["accepting_uploads"] is True
    assert not list(data.rglob("*.tmp"))


def test_a_chunk_is_written_as_it_arrives(server, session, monkeypatch):
    client, app, data = server
    sid = session.sid
    video = files_of(session, 0)["video"].read_bytes()
    assert len(video) > 3000
    url = f"/api/v1/sessions/{sid}/segments/0/files/video"

    def pieces(blob, size=700):
        for at in range(0, len(blob), size):
            yield blob[at : at + size]

    r = client.put(url, params={"offset": 0}, content=pieces(video[:1500]))  # no length announced
    assert r.status_code == 200 and r.json() == {"size": 1500}
    assert (data / "sessions" / sid / ".upload" / "seg_00000.video").read_bytes() == video[:1500]

    # Only one request writes a file at a time; a second one is told where the file stands.
    storage = app.state.storage
    f = storage.begin_append(sid, "client-a", 0, "video", 1500)
    f.write(video[1500:2100])
    r = client.put(url, params={"offset": 1500}, content=video[1500:2500])
    assert r.status_code == 409 and "writing" in r.json()["error"]
    body = {"segment": session.segments[0], "files": {k: digest(p) for k, p in files_of(session, 0).items()}}
    assert client.post(f"/api/v1/sessions/{sid}/segments/0/complete", json=body).status_code == 409
    assert client.delete(url).status_code == 409
    # The connection drops there. What arrived is kept, and the client carries on from it.
    assert storage.end_append(sid, 0, "video", f) == 2100
    assert client.get(url).json() == {"size": 2100}
    r = client.put(url, params={"offset": 2100}, content=pieces(video[2100:]))
    assert r.json() == {"size": len(video)}
    assert (data / "sessions" / sid / ".upload" / "seg_00000.video").read_bytes() == video

    # A body larger than a chunk may be is refused before any of it is read.
    monkeypatch.setattr("gamecap.server.app.MAX_CHUNK", 1000)
    events = f"/api/v1/sessions/{sid}/segments/0/files/events"
    assert client.put(events, params={"offset": 0}, content=b"x" * 1001).status_code == 400
    assert client.get(events).status_code == 404
    assert client.put(events, params={"offset": 0}, content=pieces(b"x" * 2100)).status_code == 400


def test_a_sealed_segment_is_on_the_disk_before_the_client_is_told(server, session, monkeypatch):
    client, _app, data = server
    synced: list[str] = []
    real_fsync = os.fsync

    def fsync(fd):
        try:
            synced.append(Path(os.readlink(f"/dev/fd/{fd}")).name)
        except OSError:
            synced.append("?")
        real_fsync(fd)

    monkeypatch.setattr(os, "fsync", fsync)
    sid = session.sid
    paths = files_of(session, 0)
    for kind, path in paths.items():
        upload_file(client, sid, 0, kind, path)
    assert synced == []  # chunks are not synced one by one
    body = {"segment": session.segments[0], "files": {k: digest(p) for k, p in paths.items()}}
    assert client.post(f"/api/v1/sessions/{sid}/segments/0/complete", json=body).status_code == 204
    # Three files, the segment's description, the server's record of the seal,
    # and the directories whose entries changed.
    assert len(synced) >= 5


def test_the_listing_shows_how_far_behind_the_export_is(server, session):
    client, app, _data = server
    sid = session.sid
    client.put(f"/api/v1/sessions/{sid}/meta", content=(session.dir / "meta.json").read_bytes())
    assert upload_segment(client, session, 0).status_code == 204
    assert upload_segment(client, session, 1).status_code == 204
    listing = client.get("/api/v1/sessions").json()
    assert listing["sessions"][0]["pending_segments"] == 2 and listing["sessions"][0]["partial_segments"] == 0
    assert listing["jobs"]["waiting"]["advance"] == 1 and listing["jobs"]["oldest_waiting_s"] >= 0
    assert listing["disk"]["free_bytes"] > 0

    app.state.jobs.run_pending()
    listing = client.get("/api/v1/sessions").json()
    assert listing["sessions"][0]["pending_segments"] == 0 and listing["sessions"][0]["partial_segments"] == 2
    assert listing["jobs"]["waiting"] == {"advance": 0, "finish": 0} and listing["jobs"]["oldest_waiting_s"] == 0


def test_exports_wait_for_room_and_are_then_made_up_for(guarded, session, monkeypatch):
    client, app, data = guarded
    sid = session.sid
    client.put(f"/api/v1/sessions/{sid}/meta", content=(session.dir / "meta.json").read_bytes())
    for index in range(2):
        assert upload_segment(client, session, index).status_code == 204

    disk_with(monkeypatch, 100 << 20)  # filled up after the segments were taken
    app.state.jobs.run_pending()
    partial = client.get(f"/api/v1/sessions/{sid}").json()["detail"]["partial"]
    assert "No space left" in partial["error"] and not partial.get("parts") and not partial.get("failed")
    assert not list((data / "exports").rglob("*.m3u8"))

    # Completing the session needs no room on the server; its export does.
    manifest = json.loads((session.dir / "manifest.json").read_text())
    r = client.post(f"/api/v1/sessions/{sid}/complete", json={"manifest": manifest, "aborted": False, "segments": [0, 1]})
    assert r.status_code == 204
    app.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{sid}").json()
    assert detail["validation_ok"] is True and detail["exported"] is False
    assert detail["detail"]["export"]["retry"] is True

    # What the server does by itself every few minutes, once there is room again.
    disk_with(monkeypatch, 50 << 30)
    app.state.jobs.enqueue_unfinished()
    app.state.jobs.run_pending()
    detail = client.get(f"/api/v1/sessions/{sid}").json()
    assert detail["exported"] is True and "retry" not in detail["detail"]["export"]
    app.state.jobs.enqueue_unfinished()
    assert nothing_waiting(app.state.jobs)
