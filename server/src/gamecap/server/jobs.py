"""What the server does with a session's files besides storing them.

While a session is being received, every segment that is sealed brings its
partial export up to date ("advance"). When the session is complete it is
checked as a whole and exported as one file ("finish").

Several sessions are worked on at once, one piece of work per session at a
time, so a session's own work stays in order. The two kinds of work have
their own workers: advancing is quick and happens once a minute per
recording, finishing a long recording takes a while, and a few of those
ending together must not hold up everyone else's segments.
"""

from __future__ import annotations

import logging
import os
import queue
import shutil
import threading
import time
from dataclasses import dataclass
from pathlib import Path

from .. import export_lumine, export_partial
from .storage import Storage
from .worker import InProcessRunner, SubprocessRunner, WorkerError

log = logging.getLogger("gamecap.server")

ADVANCE, FINISH = "advance", "finish"
# Generous limits: they only exist so that a stuck process cannot hold a
# worker for ever.
TIMEOUT_S = {ADVANCE: 30 * 60, FINISH: 6 * 3600}
# How often work that could not be done (no room on the disk) is looked at again.
SWEEP_S = 10 * 60


def default_workers() -> int:
    return max(1, min(4, os.cpu_count() or 1))


@dataclass
class _Session:
    want_advance: bool = False
    want_finish: bool = False
    queued: bool = False
    running: str | None = None
    since: float = 0.0  # when the oldest piece of work still waiting was asked for


class Jobs:
    def __init__(
        self,
        storage: Storage,
        export_dir: Path | None,
        *,
        runner=None,
        workers: int | None = None,
        finish_workers: int = 1,
        partial: bool = True,
        min_free_bytes: int = 0,
    ):
        self.storage = storage
        self.export_dir = export_dir
        self.min_free_bytes = min_free_bytes
        self._stopping = threading.Event()
        self.partial = partial and export_dir is not None
        self.runner = runner or SubprocessRunner()
        self._workers = {ADVANCE: workers or default_workers(), FINISH: max(1, finish_workers)}
        self._ready: dict[str, queue.Queue[str | None]] = {ADVANCE: queue.Queue(), FINISH: queue.Queue()}
        self._sessions: dict[str, _Session] = {}
        self._lock = threading.Lock()
        self._threads: list[threading.Thread] = []

    # -- what the server asks for ---------------------------------------------

    def segment_sealed(self, sid: str) -> None:
        if self.partial:
            self._want(sid, ADVANCE)

    def session_complete(self, sid: str) -> None:
        self._want(sid, FINISH)

    def contributor_renamed(self, contributor: dict) -> None:
        """Gives the new nickname to everything this contributor has sent,
        so that one person does not show under two names."""
        for state in self.storage.list_sessions():
            have = state.get("contributor") or {}
            if have.get("id") != contributor["id"] or have.get("nickname") == contributor["nickname"]:
                continue
            self.storage.update_state(state["session_id"], contributor=dict(contributor))
            self._describe(state["session_id"])

    def _describe(self, sid: str) -> None:
        """Writes who contributed a session next to its export."""
        state = self.storage.load_state(sid)
        contributor = state.get("contributor") or {}
        video = (state.get("export") or {}).get("video")
        partial = state.get("partial") or {}
        folder = Path(video).parent if video else Path(partial["folder"]) if partial.get("playlist") else None
        if folder is None or not contributor.get("nickname") or not folder.is_dir():
            return
        fields = {"contributor": contributor["nickname"]}
        if contributor.get("id"):
            fields["contributor_id"] = contributor["id"]
        try:
            export_lumine.update_description(folder, sid, **fields)
        except (OSError, ValueError) as err:
            log.warning("session %s: its contributor was not written next to the export: %s", sid, err)

    def enqueue_unfinished(self) -> None:
        """Queues whatever a stopped server left undone."""
        for state in self.storage.list_sessions():
            sid = state["session_id"]
            if state["status"] == "receiving":
                # Segments are exported in order: there is something to do
                # when the next one has arrived and has not failed before.
                partial = state.get("partial") or {}
                following = str(len(partial.get("parts") or []))
                if self.partial and following in state["segments"] and following not in (partial.get("failed") or {}):
                    self._want(sid, ADVANCE)
            elif "validation" not in state or (
                self.export_dir is not None and ("export" not in state or state["export"].get("retry"))
            ):
                self._want(sid, FINISH)

    def start(self) -> None:
        self.enqueue_unfinished()
        for kind, count in self._workers.items():
            for n in range(count):
                thread = threading.Thread(target=self._work, args=(kind,), name=f"gamecap-{kind}-{n}", daemon=True)
                thread.start()
                self._threads.append(thread)
        sweeper = threading.Thread(target=self._sweep, name="gamecap-sweep", daemon=True)
        sweeper.start()
        self._threads.append(sweeper)

    def _sweep(self) -> None:
        while not self._stopping.wait(SWEEP_S):
            try:
                self.enqueue_unfinished()
            except Exception:
                log.exception("looking for unfinished work failed")

    def stop(self) -> None:
        self._stopping.set()
        for kind, count in self._workers.items():
            for _ in range(count):
                self._ready[kind].put(None)
        for thread in self._threads:
            thread.join(timeout=30)
        self._threads = []

    def stats(self) -> dict:
        """How much work is waiting and running, by kind."""
        with self._lock:
            sessions = list(self._sessions.values())
        now = time.time()
        waiting = [s for s in sessions if s.want_advance or s.want_finish]
        return {
            "waiting": {
                ADVANCE: sum(1 for s in sessions if s.want_advance and not s.want_finish),
                FINISH: sum(1 for s in sessions if s.want_finish),
            },
            "running": {kind: sum(1 for s in sessions if s.running == kind) for kind in (ADVANCE, FINISH)},
            "workers": dict(self._workers),
            # A number that keeps growing means the workers cannot keep up.
            "oldest_waiting_s": round(max((now - s.since for s in waiting), default=0.0), 1),
        }

    def run_pending(self) -> None:
        """Does everything queued, in the calling thread (tests)."""
        while True:
            for kind in (ADVANCE, FINISH):
                try:
                    sid = self._ready[kind].get_nowait()
                except queue.Empty:
                    continue
                if sid is not None:
                    self._serve(sid, kind)
                break
            else:
                return

    # -- scheduling -------------------------------------------------------------

    @staticmethod
    def _next(session: _Session) -> str | None:
        # Finishing replaces the partial export, so there is no point in
        # advancing it first.
        if session.want_finish:
            return FINISH
        return ADVANCE if session.want_advance else None

    def _want(self, sid: str, kind: str) -> None:
        with self._lock:
            session = self._sessions.setdefault(sid, _Session())
            if not (session.want_advance or session.want_finish):
                session.since = time.time()
            if kind == FINISH:
                session.want_finish = True
            else:
                session.want_advance = True
            self._enqueue(sid, session)

    def _enqueue(self, sid: str, session: _Session) -> None:
        """Hands the session to a worker of the right kind. Caller holds the lock."""
        if session.queued or session.running:
            return
        kind = self._next(session)
        if kind is None:
            self._sessions.pop(sid, None)
            return
        session.queued = True
        self._ready[kind].put(sid)

    def _work(self, kind: str) -> None:
        while True:
            sid = self._ready[kind].get()
            if sid is None:
                return
            self._serve(sid, kind)

    def _serve(self, sid: str, kind: str) -> None:
        with self._lock:
            session = self._sessions.get(sid)
            if session is None:
                return
            session.queued = False
            # What the session needs may have changed while it waited.
            if self._next(session) != kind:
                self._enqueue(sid, session)
                return
            session.want_advance = False
            if kind == FINISH:
                session.want_finish = False
            session.running = kind
        try:
            (self._finish if kind == FINISH else self._advance)(sid)
        except Exception:  # one session's trouble must not stop the worker
            log.exception("session %s: %s failed unexpectedly", sid, kind)
        finally:
            with self._lock:
                session.running = None
                self._enqueue(sid, session)

    # -- the work -----------------------------------------------------------------

    def _advance(self, sid: str) -> None:
        directory = self.storage.session_dir(sid)
        state = self.storage.load_state(sid)
        if state["status"] != "receiving":
            return  # finished meanwhile; the whole export takes over
        try:
            self._check_room()
            partial = self.runner.run(
                ADVANCE,
                timeout=TIMEOUT_S[ADVANCE],
                session_dir=str(directory),
                out_dir=str(self.export_dir),
                previous=state.get("partial"),
            )
        except (WorkerError, OSError) as err:
            # Nothing is marked as failed: the segment is tried again when
            # unfinished work is looked at next.
            log.warning("session %s: partial export failed: %s", sid, err)
            partial = dict(state.get("partial") or {}, error=str(err), updated_at=time.time())
        self.storage.update_state(sid, partial=partial)
        self._describe(sid)
        if partial.get("failed"):
            log.warning("session %s: partial export stopped: %s", sid, partial["failed"])
        log.info("session %s: partial export has %d segment(s)", sid, len(partial.get("parts") or []))

    def _check_room(self) -> None:
        """Refuses to start an export that the disk has no room for, rather
        than leaving half of one behind."""
        if self.export_dir is None or not self.min_free_bytes:
            return
        self.export_dir.mkdir(parents=True, exist_ok=True)
        free = shutil.disk_usage(self.export_dir).free
        if free < self.min_free_bytes:
            raise OSError(28, f"No space left for exports: {free >> 20} MiB free at {self.export_dir}")

    def _finish(self, sid: str) -> None:
        """Runs whichever of the two steps the session still lacks."""
        directory = self.storage.session_dir(sid)
        state = self.storage.load_state(sid)
        if "validation" not in state:
            self._validate(sid, directory, state)
        if self.export_dir is not None and ("export" not in state or state["export"].get("retry")):
            self._export(sid, directory, state)

    def _validate(self, sid: str, directory: Path, state: dict) -> None:
        try:
            report = self.runner.run(
                "validate",
                timeout=TIMEOUT_S[FINISH],
                session_dir=str(directory),
                require_manifest=state["status"] != "aborted",
            )
            flags = [f"segment {i}: {flag}" for i, seal in sorted(state["segments"].items()) for flag in seal["flags"]]
            validation = {
                "ok": not report["errors"] and not flags,
                "errors": report["errors"] + flags,
                "notes": report["notes"],
                # Video frames minus frame records at the end of the
                # recording; not an error, but worth telling apart.
                "tail_diff": report["tail_diff"],
                "checked_at": time.time(),
            }
        except Exception as err:  # a broken upload must not stop the queue
            log.warning("session %s: validation crashed: %s", sid, err)
            validation = {"ok": False, "errors": [f"validation crashed: {err}"], "notes": [], "checked_at": time.time()}
        self.storage.update_state(sid, validation=validation)
        log.info("session %s: validation %s", sid, "ok" if validation["ok"] else f"FAILED {validation['errors']}")

    def _export(self, sid: str, directory: Path, state: dict) -> None:
        try:
            self._check_room()
            export = self.runner.run(
                "export", timeout=TIMEOUT_S[FINISH], session_dir=str(directory), out_dir=str(self.export_dir)
            )
            export["exported_at"] = time.time()
            log.info("session %s: exported to %s", sid, export["video"])
        except Exception as err:
            log.warning("session %s: export failed: %s", sid, err)
            export = {"error": str(err), "exported_at": time.time()}
            if "No space left" in str(err):
                export["retry"] = True  # not the session's fault: tried again when there is room
        fields: dict = {"export": export}
        partial = state.get("partial")
        if partial and partial.get("folder") and "video" in export:
            # The single file is there; the parts it replaces can go. The
            # events were just written anew, unless the game's folder changed.
            folder = Path(partial["folder"])
            export_partial.remove_partial(folder, sid, keep_events=folder == Path(export["video"]).parent)
            fields["partial"] = None
        self.storage.update_state(sid, **fields)
        self._describe(sid)


__all__ = ["Jobs", "InProcessRunner", "SubprocessRunner"]
