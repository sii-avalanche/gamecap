"""Uploads that need a token, and what the server remembers about who sent what."""

import json
import sys
from pathlib import Path
from urllib.parse import quote

import pytest
from fastapi.testclient import TestClient

from gamecap.server import cli
from gamecap.server import tokens as tk
from gamecap.server.app import create_app

from conftest import SessionBuilder
from test_server import upload_all, upload_segment


def headers(token: str | None, nickname: str | None = None, client: str = "client-a") -> dict:
    found = {"X-Gamecap-Client": client}
    if token:
        found["Authorization"] = f"Bearer {token}"
    if nickname:
        found["X-Gamecap-Nickname"] = quote(nickname)
    return found


@pytest.fixture
def guarded(tmp_path):
    """A server that takes uploads with a token only, and two tokens."""
    file = tmp_path / "tokens.json"
    first, second = tk.add_tokens(file, 2)
    app = create_app(tmp_path / "data", tmp_path / "data" / "exports" / "lumine", background_jobs=False, tokens_file=file)
    with TestClient(app) as client:
        yield client, app, tmp_path / "data", file, first, second


def entries(file: Path) -> dict[str, dict]:
    return {e["token"]: e for e in json.loads(file.read_text())["tokens"]}


def description(data: Path, sid: str, game: str = "testgame") -> dict:
    return json.loads((data / "exports" / "lumine" / game / f"{sid}.json").read_text())


def test_uploads_need_a_token_that_is_in_the_file(guarded, session):
    client, _app, data, file, first, _second = guarded
    meta = (session.dir / "meta.json").read_bytes()
    url = f"/api/v1/sessions/{session.sid}/meta"

    assert client.put(url, content=meta, headers=headers(None, "ann")).status_code == 401
    assert client.put(url, content=meta, headers=headers("gc_made_up", "ann")).status_code == 401
    assert client.get(f"/api/v1/sessions/{session.sid}/segments/0/files/video", headers=headers(None)).status_code == 401
    assert not (data / "sessions" / session.sid).exists()
    # Refused before any of the body is taken.
    r = client.put(f"/api/v1/sessions/{session.sid}/segments/0/files/video", content=b"x" * 1000, headers=headers(None))
    assert r.status_code == 401 and not (data / "sessions" / session.sid).exists()

    assert client.put(url, content=meta, headers=headers(first, "ann")).status_code == 204
    # Reading what is there, and whether the server is up, stays open.
    assert client.get("/api/v1/sessions").status_code == 200
    assert client.get("/healthz").json()["tokens_required"] is True


def test_the_first_upload_names_the_token_and_the_export_says_who(guarded, session):
    client, app, data, file, first, second = guarded
    client.headers.update(headers(first, "小明 Ann"))
    assert upload_all(client, session).status_code == 204
    app.state.jobs.run_pending()

    assert entries(file)[first]["nickname"] == "小明 Ann"
    assert entries(file)[second]["nickname"] == ""
    listed = client.get("/api/v1/sessions").json()["sessions"][0]
    assert listed["contributor"] == "小明 Ann" and listed["exported"] is True
    assert description(data, session.sid) == {"contributor": "小明 Ann", "contributor_id": tk.contributor_id(first)}

    # The token is in the tokens file and nowhere else.
    for path in data.rglob("*"):
        if path.is_file():
            assert first.encode() not in path.read_bytes(), path


def test_a_nickname_is_asked_for_once(guarded, session):
    client, _app, _data, file, first, _second = guarded
    meta = (session.dir / "meta.json").read_bytes()
    url = f"/api/v1/sessions/{session.sid}/meta"
    r = client.put(url, content=meta, headers=headers(first))
    assert r.status_code == 403 and r.json()["code"] == "nickname_required"
    assert client.put(url, content=meta, headers=headers(first, "  ann\t\n")).status_code == 204
    assert entries(file)[first]["nickname"] == "ann"
    # Known from then on, also when a request does not say it.
    assert client.put(url, content=meta, headers=headers(first)).status_code == 204
    assert client.get("/api/v1/sessions").json()["sessions"][0]["contributor"] == "ann"


def test_a_new_nickname_goes_to_everything_the_contributor_sent(guarded, tmp_path):
    client, app, data, file, first, second = guarded
    old = SessionBuilder(tmp_path / "local-1", sid="20260101-000000-aaaaaaaa")
    old.build()
    other = SessionBuilder(tmp_path / "local-2", sid="20260101-000000-bbbbbbbb")
    other.build()
    new = SessionBuilder(tmp_path / "local-3", sid="20260101-000000-cccccccc")
    new.build()

    client.headers.update(headers(first, "ann"))
    assert upload_all(client, old).status_code == 204
    client.headers.update(headers(second, "bob", client="client-b"))
    assert upload_all(client, other).status_code == 204
    app.state.jobs.run_pending()
    # Someone marks the recording by hand; that has to stay.
    path = data / "exports" / "lumine" / "testgame" / f"{old.sid}.json"
    path.write_text(json.dumps({**json.loads(path.read_text()), "split": "train"}))

    client.headers.update(headers(first, "Ann Lee"))
    # Only the start of a session renames: a later request does not.
    assert client.get(f"/api/v1/sessions/{old.sid}/segments/0/files/video").status_code == 200
    assert entries(file)[first]["nickname"] == "ann"
    assert upload_all(client, new).status_code == 204
    app.state.jobs.run_pending()

    assert entries(file)[first]["nickname"] == "Ann Lee"
    assert description(data, old.sid) == {
        "contributor": "Ann Lee",
        "contributor_id": tk.contributor_id(first),
        "split": "train",
    }
    assert description(data, new.sid)["contributor"] == "Ann Lee"
    assert description(data, other.sid)["contributor"] == "bob"
    by_sid = {s["session_id"]: s["contributor"] for s in client.get("/api/v1/sessions").json()["sessions"]}
    assert by_sid == {old.sid: "Ann Lee", new.sid: "Ann Lee", other.sid: "bob"}


def test_editing_the_file_takes_effect_without_a_restart(guarded, session):
    client, _app, _data, file, first, _second = guarded
    meta = (session.dir / "meta.json").read_bytes()
    url = f"/api/v1/sessions/{session.sid}/meta"
    assert client.put(url, content=meta, headers=headers(first, "ann")).status_code == 204

    document = json.loads(file.read_text())
    document["tokens"][0]["enabled"] = False
    document["tokens"].append({"token": "typed-in-by-hand"})
    file.write_text(json.dumps(document))
    r = client.put(url, content=meta, headers=headers(first, "ann"))
    assert r.status_code == 403 and r.json()["code"] == "token_disabled"
    other = f"/api/v1/sessions/20260101-000000-dddddddd/meta"
    assert client.put(other, content=meta, headers=headers("typed-in-by-hand", "cy", client="client-c")).status_code == 204

    # Saved half-way through an edit: the tokens read before stay in force.
    file.write_text('{"tokens": [')
    assert client.put(other, content=meta, headers=headers("typed-in-by-hand", client="client-c")).status_code == 204
    assert client.put(url, content=meta, headers=headers(first, "ann")).status_code == 403


def test_hello_says_whether_the_token_is_good_and_takes_the_nickname(guarded, session):
    client, app, data, file, first, _second = guarded
    assert client.post("/api/v1/hello", headers=headers(None, "ann")).json()["code"] == "token_required"
    r = client.post("/api/v1/hello", headers=headers("gc_made_up", "ann"))
    assert r.status_code == 401 and r.json()["code"] == "token_unknown"

    r = client.post("/api/v1/hello", headers=headers(first, "ann"))
    assert r.status_code == 200
    assert r.json() == {"tokens_required": True, "contributor": {"id": tk.contributor_id(first), "nickname": "ann"}}
    client.headers.update(headers(first, "ann"))
    assert upload_all(client, session).status_code == 204
    app.state.jobs.run_pending()

    # A new nickname in the settings shows on what was sent before, at once.
    assert client.post("/api/v1/hello", headers=headers(first, "Ann Lee")).json()["contributor"]["nickname"] == "Ann Lee"
    assert entries(file)[first]["nickname"] == "Ann Lee"
    assert description(data, session.sid)["contributor"] == "Ann Lee"


def test_a_session_belongs_to_the_contributor_who_started_it(guarded, session):
    client, _app, _data, _file, first, second = guarded
    meta = (session.dir / "meta.json").read_bytes()
    url = f"/api/v1/sessions/{session.sid}/meta"
    assert client.put(url, content=meta, headers=headers(first, "ann")).status_code == 204
    r = client.put(url, content=meta, headers=headers(second, "bob"))
    assert r.status_code == 409 and "another contributor" in r.json()["error"]


def test_a_session_that_is_still_arriving_says_who_already(guarded, session):
    client, app, data, _file, first, _second = guarded
    client.headers.update(headers(first, "ann"))
    assert client.put(f"/api/v1/sessions/{session.sid}/meta", content=(session.dir / "meta.json").read_bytes()).status_code == 204
    assert upload_segment(client, session, 0).status_code == 204
    app.state.jobs.run_pending()
    folder = data / "exports" / "lumine" / "testgame"
    assert (folder / f"{session.sid}.m3u8").exists() and not (folder / f"{session.sid}.mp4").exists()
    assert description(data, session.sid)["contributor"] == "ann"


def test_without_a_tokens_file_the_nickname_is_taken_as_said(tmp_path, session):
    app = create_app(tmp_path / "data", tmp_path / "data" / "exports" / "lumine", background_jobs=False)
    with TestClient(app) as client:
        client.headers.update(headers(None, "ann"))
        assert upload_all(client, session).status_code == 204
        app.state.jobs.run_pending()
        assert client.get("/healthz").json()["tokens_required"] is False
        assert client.post("/api/v1/hello").json() == {"tokens_required": False, "contributor": {"nickname": "ann"}}
        assert client.get("/api/v1/sessions").json()["sessions"][0]["contributor"] == "ann"
    assert description(tmp_path / "data", session.sid) == {"contributor": "ann"}


def test_the_command_line_makes_lists_and_turns_off_tokens(tmp_path, capsys, monkeypatch):
    file = tmp_path / "deep" / "tokens.json"

    def run(*words) -> tuple[int, str]:
        monkeypatch.setattr(sys, "argv", ["gamecap-server", "token", *words, "--tokens", str(file)])
        code = cli.main()
        return code, capsys.readouterr().out

    code, out = run("add", "-n", "2", "--note", "team a")
    made = out.split()
    assert code == 0 and len(made) == 2 and all(t.startswith("gc_") for t in made)
    assert file.stat().st_mode & 0o077 == 0
    assert [e["note"] for e in json.loads(file.read_text())["tokens"]] == ["team a", "team a"]

    tk.Tokens(file).named(made[0], "ann")
    code, out = run("list")
    assert code == 0 and made[0] in out and "ann" in out and "(not used yet)" in out

    assert run("disable", "ann")[0] == 0
    with pytest.raises(tk.Forbidden):
        tk.Tokens(file).check(made[0])
    assert run("enable", tk.contributor_id(made[0]))[0] == 0
    assert tk.Tokens(file).check(made[0]).nickname == "ann"
    assert run("disable", "nobody")[0] == 1


def test_a_tokens_file_that_does_not_read_stops_the_server_from_starting(tmp_path):
    file = tmp_path / "tokens.json"
    file.write_text('{"tokens": [{"nickname": "no token here"}]}')
    with pytest.raises(ValueError):
        create_app(tmp_path / "data", None, background_jobs=False, tokens_file=file)
