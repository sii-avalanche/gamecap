"""On-disk storage for uploaded sessions.

A stored session has the same layout the recorder writes locally (see
docs/data-format.md), so every tool that reads a local session reads a
stored one:

    <root>/sessions/<session_id>/
        meta.json, manifest.json
        seg_00000.json / .frames / .events, <video file>
        server.json          what the server knows: owner, seals, validation
        .upload/             files still being received
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import threading
import time
from collections import defaultdict
from pathlib import Path
from typing import BinaryIO

from .. import reader as gr

KINDS = ("frames", "events", "video")
_SID_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$")
_VIDEO_EXTENSIONS = {".mkv", ".mp4", ".mov", ".ts", ".flv", ".m4v"}
MAX_SEGMENT_INDEX = 99999


class StorageError(Exception):
    status = 400

    def __init__(self, message: str, **extra):
        super().__init__(message)
        self.extra = extra


class NotFound(StorageError):
    status = 404


class Conflict(StorageError):
    status = 409


class Unprocessable(StorageError):
    status = 422


class InsufficientStorage(StorageError):
    """The disk is too full to take more. The uploader keeps its files and
    tries again later, like after any other failure."""

    status = 507


def _sync_file(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _sync_dir(path: Path) -> None:
    """Makes renames and new names in a directory survive a power loss."""
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError:
        return  # not possible on this platform
    try:
        os.fsync(fd)
    except OSError:
        pass
    finally:
        os.close(fd)


def _write_json(path: Path, value, durable: bool = False) -> None:
    tmp = path.with_name(path.name + ".tmp")
    with tmp.open("w", encoding="utf-8") as f:
        f.write(json.dumps(value, ensure_ascii=False, indent=1))
        if durable:
            f.flush()
            os.fsync(f.fileno())
    tmp.replace(path)
    if durable:
        _sync_dir(path.parent)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def safe_video_name(name: str, index: int) -> str:
    """A file name taken from the client, made safe to use inside a session."""
    base = re.split(r"[\\/]", name or "")[-1]
    base = re.sub(r"[^0-9A-Za-z._ -]", "_", base).strip(" .")
    suffix = Path(base).suffix.lower()
    if not base or suffix not in _VIDEO_EXTENSIONS or base.startswith("seg_"):
        return f"seg_{index:05d}{suffix if suffix in _VIDEO_EXTENSIONS else '.mkv'}"
    return base


class Storage:
    def __init__(self, root: Path, min_free_bytes: int = 0):
        self.root = Path(root)
        self.sessions_root = self.root / "sessions"
        self.sessions_root.mkdir(parents=True, exist_ok=True)
        # Uploads are refused while less than this would be left free.
        self.min_free_bytes = min_free_bytes
        self._locks: dict[str, threading.Lock] = defaultdict(threading.Lock)
        self._locks_guard = threading.Lock()
        # Files a request is appending to right now.
        self._writing: set[tuple[str, int, str]] = set()

    # -- helpers -----------------------------------------------------------

    def _lock(self, sid: str) -> threading.Lock:
        with self._locks_guard:
            return self._locks[sid]

    def session_dir(self, sid: str) -> Path:
        if not _SID_RE.match(sid):
            raise StorageError("invalid session id")
        return self.sessions_root / sid

    @staticmethod
    def _check_segment(index: int, kind: str | None = None) -> None:
        if not 0 <= index <= MAX_SEGMENT_INDEX:
            raise StorageError("invalid segment index")
        if kind is not None and kind not in KINDS:
            raise StorageError("invalid file kind")

    def _state_path(self, sid: str) -> Path:
        return self.session_dir(sid) / "server.json"

    def load_state(self, sid: str) -> dict:
        path = self._state_path(sid)
        if not path.exists():
            raise NotFound("unknown session")
        return json.loads(path.read_text(encoding="utf-8"))

    def _save_state(self, sid: str, state: dict, durable: bool = False) -> None:
        state["updated_at"] = time.time()
        _write_json(self._state_path(sid), state, durable)

    def disk(self) -> dict:
        """Free space where sessions are stored, and whether uploads are taken."""
        free = shutil.disk_usage(self.sessions_root).free
        return {"free_bytes": free, "min_free_bytes": self.min_free_bytes, "accepting_uploads": free >= self.min_free_bytes}

    def check_space(self, incoming: int = 0) -> None:
        free = shutil.disk_usage(self.sessions_root).free
        if free - incoming < self.min_free_bytes:
            raise InsufficientStorage(
                "not enough free disk space on the server; the upload is refused until there is room again",
                free_bytes=free,
                min_free_bytes=self.min_free_bytes,
            )

    def _open_session(self, sid: str, client_id: str, contributor: dict | None = None) -> dict:
        """Returns the session state, creating the session on first contact.
        A session belongs to the client that started it, and to the
        contributor ({"id", "nickname"}) whose token it was started with.
        Caller holds the lock."""
        directory = self.session_dir(sid)
        path = directory / "server.json"
        if path.exists():
            state = json.loads(path.read_text(encoding="utf-8"))
            if state["client_id"] != client_id:
                raise Conflict("session belongs to another client")
            have = state.get("contributor") or {}
            if contributor and not (have.get("id") and not contributor.get("id")):
                if have.get("id") and have["id"] != contributor["id"]:
                    raise Conflict("session belongs to another contributor")
                # What is known stays where the request says nothing.
                merged = {**have, **{k: v for k, v in contributor.items() if v}}
                if merged != have:
                    state["contributor"] = merged
                    self._save_state(sid, state)
            return state
        directory.mkdir(parents=True, exist_ok=True)
        state = {
            "session_id": sid,
            "client_id": client_id,
            "status": "receiving",
            "created_at": time.time(),
            "segments": {},
        }
        if contributor:
            state["contributor"] = dict(contributor)
        self._save_state(sid, state)
        return state

    def _partial(self, sid: str, index: int, kind: str) -> Path:
        return self.session_dir(sid) / ".upload" / f"seg_{index:05d}.{kind}"

    def _sealed_path(self, sid: str, index: int, kind: str, seal: dict) -> Path:
        directory = self.session_dir(sid)
        if kind == "video":
            return directory / seal["video_file"]
        return directory / f"seg_{index:05d}.{kind}"

    # -- protocol operations -------------------------------------------------

    def put_meta(
        self, sid: str, client_id: str, body: bytes, contributor: dict | None = None
    ) -> None:
        try:
            meta = json.loads(body)
        except ValueError:
            raise StorageError("meta is not valid JSON") from None
        if not isinstance(meta, dict):
            raise StorageError("meta must be a JSON object")
        with self._lock(sid):
            self._open_session(sid, client_id, contributor)
            _write_json(self.session_dir(sid) / "meta.json", meta)

    def file_size(
        self, sid: str, client_id: str, index: int, kind: str, contributor: dict | None = None
    ) -> int:
        self._check_segment(index, kind)
        with self._lock(sid):
            state = self._open_session(sid, client_id, contributor)
            seal = state["segments"].get(str(index))
            if seal:
                if kind not in seal["files"]:
                    raise NotFound("no such file")
                return seal["files"][kind]["size"]
            partial = self._partial(sid, index, kind)
            if not partial.exists():
                raise NotFound("no such file")
            return partial.stat().st_size

    def begin_append(
        self,
        sid: str,
        client_id: str,
        index: int,
        kind: str,
        offset: int,
        incoming: int = 0,
        contributor: dict | None = None,
    ) -> BinaryIO:
        """Opens a file of a segment for appending at `offset`, for one
        request to write into as its body arrives. Raises Conflict carrying
        the real size when the offset is not where the file currently ends.
        The caller must hand the file back with end_append()."""
        self._check_segment(index, kind)
        with self._lock(sid):
            state = self._open_session(sid, client_id, contributor)
            seal = state["segments"].get(str(index))
            if seal:
                raise Conflict("segment already sealed", size=seal["files"].get(kind, {}).get("size", 0))
            partial = self._partial(sid, index, kind)
            current = partial.stat().st_size if partial.exists() else 0
            if (sid, index, kind) in self._writing:
                raise Conflict("another request is writing this file", size=current)
            if offset != current:
                raise Conflict("offset mismatch", size=current)
            self.check_space(incoming)
            partial.parent.mkdir(parents=True, exist_ok=True)
            f = partial.open("ab")
            self._writing.add((sid, index, kind))
            return f

    def end_append(self, sid: str, index: int, kind: str, f: BinaryIO) -> int:
        """Closes a file opened by begin_append() and returns its size. What
        was written stays, also when the request broke off half way: it is
        the start of what the client meant to send, and the client asks for
        the size before it continues."""
        try:
            f.close()
        finally:
            with self._lock(sid):
                self._writing.discard((sid, index, kind))
        return self._partial(sid, index, kind).stat().st_size

    def append(
        self, sid: str, client_id: str, index: int, kind: str, offset: int, data: bytes, contributor: dict | None = None
    ) -> int:
        """Appends a whole chunk at `offset`."""
        f = self.begin_append(sid, client_id, index, kind, offset, len(data), contributor)
        try:
            f.write(data)
        finally:
            size = self.end_append(sid, index, kind, f)
        return size

    def delete_file(
        self, sid: str, client_id: str, index: int, kind: str, contributor: dict | None = None
    ) -> None:
        self._check_segment(index, kind)
        with self._lock(sid):
            state = self._open_session(sid, client_id, contributor)
            if str(index) in state["segments"]:
                raise Conflict("segment already sealed")
            if (sid, index, kind) in self._writing:
                raise Conflict("another request is writing this file")
            self._partial(sid, index, kind).unlink(missing_ok=True)

    def complete_segment(
        self, sid: str, client_id: str, index: int, segment: dict, files: dict, contributor: dict | None = None
    ) -> bool:
        """Checks the uploaded files against their digests and seals the
        segment. Returns False when it was sealed already."""
        self._check_segment(index)
        if not isinstance(segment, dict) or not isinstance(files, dict):
            raise StorageError("malformed request")
        if segment.get("index") != index:
            raise StorageError("segment index does not match the URL")
        if "frames" not in files or "events" not in files or set(files) - set(KINDS):
            raise StorageError("files must contain frames and events, and optionally video")

        with self._lock(sid):
            state = self._open_session(sid, client_id, contributor)
            if state["status"] != "receiving":
                raise Conflict("session already completed")
            existing = state["segments"].get(str(index))
            if existing:
                same = all(
                    existing["files"].get(k, {}).get("sha256") == v.get("sha256") for k, v in files.items()
                ) and set(existing["files"]) == set(files)
                if same:
                    return False  # repeated request for a segment we already hold
                raise Conflict("segment already sealed with different content")

            if any((sid, index, kind) in self._writing for kind in files):
                raise Conflict("a file of this segment is still being written")
            mismatch = []
            for kind, expected in files.items():
                partial = self._partial(sid, index, kind)
                if (
                    not partial.exists()
                    or partial.stat().st_size != expected.get("size")
                    or sha256_file(partial) != expected.get("sha256")
                ):
                    mismatch.append(kind)
            if mismatch:
                raise Unprocessable("digest mismatch", mismatch=sorted(mismatch))

            seal = {
                "sealed_at": time.time(),
                "files": {k: {"size": v["size"], "sha256": v["sha256"]} for k, v in files.items()},
                "video_file": safe_video_name(str(segment.get("video_file", "")), index),
                "flags": [],
            }
            # Cheap structural checks now; the full cross-check runs once the
            # session is complete. Problems are recorded, not rejected: the
            # data is already here and a flagged copy beats no copy.
            for kind, read, count_key in (
                ("frames", gr.read_frames, "frame_count"),
                ("events", gr.read_events, "event_count"),
            ):
                try:
                    count = len(read(self._partial(sid, index, kind)))
                    if count != segment.get(count_key):
                        seal["flags"].append(f"{kind}: {count} records, segment says {segment.get(count_key)}")
                except (ValueError, OSError) as err:
                    seal["flags"].append(f"{kind}: unreadable ({err})")
            if "video" not in files:
                seal["flags"].append("video: not uploaded")

            # Answering "sealed" lets the recording machine delete its copy a
            # few minutes later, so the data has to be on the disk by then,
            # not only in memory waiting to be written.
            for kind in files:
                _sync_file(self._partial(sid, index, kind))
                self._partial(sid, index, kind).replace(self._sealed_path(sid, index, kind, seal))
            stored = dict(segment)
            stored["video_file"] = seal["video_file"]
            stored["frames_file"] = f"seg_{index:05d}.frames"
            stored["events_file"] = f"seg_{index:05d}.events"
            _write_json(self.session_dir(sid) / f"seg_{index:05d}.json", stored, durable=True)

            state["segments"][str(index)] = seal
            self._save_state(sid, state, durable=True)
            return True

    def complete_session(
        self, sid: str, client_id: str, manifest, aborted: bool, segments: list, contributor: dict | None = None
    ) -> bool:
        """Marks the session finished. Returns False when it already was."""
        with self._lock(sid):
            state = self._open_session(sid, client_id, contributor)
            if state["status"] != "receiving":
                return False
            missing = [i for i in segments if str(i) not in state["segments"]]
            if missing:
                raise Conflict("segments not uploaded", missing=missing)
            if manifest is not None:
                if not isinstance(manifest, dict):
                    raise StorageError("manifest must be a JSON object or null")
                _write_json(self.session_dir(sid) / "manifest.json", manifest, durable=True)
            state["status"] = "aborted" if aborted else "complete"
            state["completed_at"] = time.time()
            self._save_state(sid, state, durable=True)
            upload = self.session_dir(sid) / ".upload"
            if upload.is_dir():
                for leftover in upload.iterdir():
                    leftover.unlink()
                upload.rmdir()
            return True

    # -- reading ---------------------------------------------------------------

    def update_state(self, sid: str, **fields) -> None:
        with self._lock(sid):
            state = self.load_state(sid)
            state.update(fields)
            self._save_state(sid, state)

    def list_sessions(self) -> list[dict]:
        out = []
        for directory in sorted(self.sessions_root.iterdir()):
            path = directory / "server.json"
            if path.exists():
                try:
                    out.append(json.loads(path.read_text(encoding="utf-8")))
                except ValueError:
                    continue
        return out

    def summary(self, state: dict) -> dict:
        """What a listing shows for one session."""
        sid = state["session_id"]
        directory = self.session_dir(sid)
        game = ""
        try:
            meta = json.loads((directory / "meta.json").read_text(encoding="utf-8"))
            targets = meta.get("targets") or []
            game = targets[0].get("title") or targets[0].get("exe", "") if targets else ""
        except (OSError, ValueError):
            pass
        frames = 0
        for index in state["segments"]:
            try:
                seg = json.loads((directory / f"seg_{int(index):05d}.json").read_text(encoding="utf-8"))
                frames += seg.get("frame_count", 0)
            except (OSError, ValueError):
                pass
        return {
            "session_id": sid,
            "client_id": state["client_id"],
            "contributor": (state.get("contributor") or {}).get("nickname") or None,
            "status": state["status"],
            "game": game,
            "segments": len(state["segments"]),
            "frames": frames,
            "bytes": sum(f["size"] for s in state["segments"].values() for f in s["files"].values()),
            "created_at": state["created_at"],
            "completed_at": state.get("completed_at"),
            "validation_ok": (state.get("validation") or {}).get("ok"),
            "tail_diff": (state.get("validation") or {}).get("tail_diff", 0),
            # Segments that can already be played through the session's
            # playlist while it is still arriving.
            "partial_segments": len((state.get("partial") or {}).get("parts") or []),
            # Segments that have arrived but are not in the playlist yet:
            # how far the export is behind while the session is arriving.
            "pending_segments": (
                len(state["segments"]) - len((state.get("partial") or {}).get("parts") or [])
                if state["status"] == "receiving"
                else 0
            ),
            "exported": bool((state.get("export") or {}).get("video")),
        }
