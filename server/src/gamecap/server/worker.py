"""The work the server does on a session's files, and the two ways to run it.

Reading video is done by a native library that a damaged file can crash, and
copying a long recording keeps a core busy for a while. So each piece of
work runs in a process of its own: the server stays up and stays responsive
whatever the file does, and several sessions are worked on at once.

    python -m gamecap.server.worker      reads one request as JSON on stdin,
                                         writes its result as JSON on stdout
"""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path


def advance(session_dir: str, out_dir: str, previous: dict | None) -> dict:
    from .. import export_partial

    # Files are named after the directory the server chose for the session,
    # never after what the uploaded meta.json says.
    return export_partial.advance(Path(session_dir), Path(out_dir), previous, key=Path(session_dir).name)


def validate(session_dir: str, require_manifest: bool) -> dict:
    from .. import verify

    report = verify.verify(Path(session_dir), require_manifest=require_manifest)
    return {"errors": report.errors, "notes": report.notes, "tail_diff": report.tail_diff}


def export(session_dir: str, out_dir: str) -> dict:
    from .. import export_lumine

    result = export_lumine.export_session(Path(session_dir), Path(out_dir), key=Path(session_dir).name)
    return {
        "video": str(result.video),
        "macro_events": str(result.macro_events),
        "cursor_events": str(result.cursor_events),
        "frames": result.frames,
        "duration_s": result.duration_s,
        "notes": result.notes,
    }


WORK = {"advance": advance, "validate": validate, "export": export}


class WorkerError(RuntimeError):
    """The work could not be done; the message says why."""


class InProcessRunner:
    """Runs the work in the calling thread. For tests and one-off tools."""

    def run(self, name: str, timeout: float | None = None, **arguments) -> dict:
        return WORK[name](**arguments)


class SubprocessRunner:
    """Runs each piece of work in a fresh Python process."""

    def run(self, name: str, timeout: float | None = None, **arguments) -> dict:
        request = json.dumps({"work": name, "arguments": arguments})
        try:
            done = subprocess.run(
                [sys.executable, "-m", "gamecap.server.worker"],
                input=request,
                capture_output=True,
                text=True,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            raise WorkerError(f"{name} did not finish within {timeout:.0f} s and was stopped") from None
        if done.returncode != 0:
            tail = (done.stderr or "").strip().splitlines()[-1:] or ["no message"]
            if done.returncode < 0:
                raise WorkerError(f"{name} was killed by signal {-done.returncode}: {tail[0]}")
            raise WorkerError(f"{name} failed: {tail[0]}")
        try:
            return json.loads(done.stdout)
        except ValueError:
            raise WorkerError(f"{name} returned no result") from None


def main() -> int:
    request = json.load(sys.stdin)
    result = WORK[request["work"]](**request["arguments"])
    json.dump(result, sys.stdout)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
