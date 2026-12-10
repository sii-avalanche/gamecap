"""Work done after a session has been fully received: the cross-file
consistency check and the Lumine2-format export."""

from __future__ import annotations

import logging
import queue
import threading
import time
from pathlib import Path

from .. import export_lumine, verify
from .storage import Storage

log = logging.getLogger("gamecap.server")


class Jobs:
    def __init__(self, storage: Storage, export_dir: Path | None):
        self.storage = storage
        self.export_dir = export_dir
        self._queue: queue.Queue[str | None] = queue.Queue()
        self._thread: threading.Thread | None = None

    def enqueue_unfinished(self) -> None:
        """Queues every received session whose check or export has not run,
        e.g. because the server was stopped in between."""
        for state in self.storage.list_sessions():
            if state["status"] == "receiving":
                continue
            if "validation" not in state or (self.export_dir is not None and "export" not in state):
                self.enqueue(state["session_id"])

    def start(self) -> None:
        self.enqueue_unfinished()
        self._thread = threading.Thread(target=self._run, name="gamecap-jobs", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        if self._thread:
            self._queue.put(None)
            self._thread.join(timeout=30)
            self._thread = None

    def enqueue(self, sid: str) -> None:
        self._queue.put(sid)

    def _run(self) -> None:
        while True:
            sid = self._queue.get()
            if sid is None:
                return
            self.process(sid)

    def run_pending(self) -> None:
        """Processes everything queued, in the calling thread (tests)."""
        while True:
            try:
                sid = self._queue.get_nowait()
            except queue.Empty:
                return
            if sid is not None:
                self.process(sid)

    def process(self, sid: str) -> None:
        """Runs whichever of the two steps the session still lacks."""
        directory = self.storage.session_dir(sid)
        try:
            state = self.storage.load_state(sid)
        except Exception:
            log.exception("session %s: cannot read its state", sid)
            return
        if "validation" not in state:
            self._validate(sid, directory, state)
        if self.export_dir is not None and "export" not in state:
            self._export(sid, directory)

    def _validate(self, sid: str, directory: Path, state: dict) -> None:
        try:
            aborted = state["status"] == "aborted"
            report = verify.verify(directory, require_manifest=not aborted)
            flags = [f"segment {i}: {flag}" for i, seal in sorted(state["segments"].items()) for flag in seal["flags"]]
            validation = {
                "ok": not report.errors and not flags,
                "errors": report.errors + flags,
                "notes": report.notes,
                # Video frames minus frame records at the end of the
                # recording; not an error, but worth telling apart.
                "tail_diff": report.tail_diff,
                "checked_at": time.time(),
            }
        except Exception as err:  # a broken upload must not stop the queue
            log.exception("session %s: validation crashed", sid)
            validation = {"ok": False, "errors": [f"validation crashed: {err}"], "notes": [], "checked_at": time.time()}
        self.storage.update_state(sid, validation=validation)
        log.info("session %s: validation %s", sid, "ok" if validation["ok"] else f"FAILED {validation['errors']}")

    def _export(self, sid: str, directory: Path) -> None:
        try:
            result = export_lumine.export_session(directory, self.export_dir)
            export = {
                "video": str(result.video),
                "macro_events": str(result.macro_events),
                "cursor_events": str(result.cursor_events),
                "frames": result.frames,
                "duration_s": result.duration_s,
                "notes": result.notes,
                "exported_at": time.time(),
            }
            log.info("session %s: exported to %s", sid, result.video)
        except Exception as err:
            log.exception("session %s: export failed", sid)
            export = {"error": str(err), "exported_at": time.time()}
        self.storage.update_state(sid, export=export)
