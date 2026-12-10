"""Drives the HTTP API the way the uploader does."""

import hashlib
import json
from pathlib import Path

import pytest
from fastapi.testclient import TestClient

from gamecap import reader as gr
from gamecap.server.app import create_app
from gamecap.server.storage import safe_video_name

from conftest import SessionBuilder

HEADERS = {"X-Gamecap-Client": "client-a"}


@pytest.fixture
def server(tmp_path):
    app = create_app(tmp_path / "data", tmp_path / "data" / "exports" / "lumine", background_jobs=False)
    with TestClient(app) as client:
        client.headers.update(HEADERS)
        yield client, app, tmp_path / "data"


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
    assert restarted.state.jobs._queue.empty()


def test_restart_leaves_unfinished_uploads_alone(server, session):
    client, app, _data = server
    client.put(f"/api/v1/sessions/{session.sid}/meta", content=(session.dir / "meta.json").read_bytes())
    assert upload_segment(client, session, 0).status_code == 204
    app.state.jobs.enqueue_unfinished()
    assert app.state.jobs._queue.empty()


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
