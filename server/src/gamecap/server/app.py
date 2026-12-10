"""HTTP API. Implements docs/upload-protocol.md plus read-only listings."""

from __future__ import annotations

import json
import re
from contextlib import asynccontextmanager
from pathlib import Path

from fastapi import FastAPI, Request
from fastapi.concurrency import run_in_threadpool
from fastapi.responses import JSONResponse, Response

from .jobs import InProcessRunner, Jobs
from .storage import Storage, StorageError

MAX_CHUNK = 64 << 20
MAX_JSON = 16 << 20
_CLIENT_RE = re.compile(r"[^0-9A-Za-z_.-]")


def create_app(
    data_dir: Path,
    export_dir: Path | None,
    background_jobs: bool = True,
    *,
    workers: int | None = None,
    finish_workers: int = 1,
    partial: bool = True,
) -> FastAPI:
    """background_jobs=False (tests): nothing runs until the caller asks
    for it with app.state.jobs.run_pending(), and it runs in this process."""
    storage = Storage(Path(data_dir))
    jobs = Jobs(
        storage,
        export_dir,
        runner=None if background_jobs else InProcessRunner(),
        workers=workers,
        finish_workers=finish_workers,
        partial=partial,
    )

    @asynccontextmanager
    async def lifespan(_app: FastAPI):
        if background_jobs:
            jobs.start()
        yield
        jobs.stop()

    app = FastAPI(title="gamecap server", lifespan=lifespan)
    app.state.storage = storage
    app.state.jobs = jobs

    @app.exception_handler(StorageError)
    async def storage_error(_request: Request, err: StorageError):
        return JSONResponse({"error": str(err), **err.extra}, status_code=err.status)

    def client_id(request: Request) -> str:
        raw = request.headers.get("x-gamecap-client", "") or "unknown"
        return _CLIENT_RE.sub("_", raw)[:64] or "unknown"

    async def read_body(request: Request, limit: int) -> bytes:
        declared = request.headers.get("content-length")
        if declared and int(declared) > limit:
            raise StorageError("request body too large")
        chunks = []
        size = 0
        async for chunk in request.stream():
            size += len(chunk)
            if size > limit:
                raise StorageError("request body too large")
            chunks.append(chunk)
        return b"".join(chunks)

    async def read_json(request: Request) -> dict:
        try:
            value = json.loads(await read_body(request, MAX_JSON))
        except ValueError:
            raise StorageError("body is not valid JSON") from None
        if not isinstance(value, dict):
            raise StorageError("body must be a JSON object")
        return value

    @app.get("/healthz")
    async def healthz():
        return {"ok": True}

    @app.put("/api/v1/sessions/{sid}/meta", status_code=204)
    async def put_meta(sid: str, request: Request):
        body = await read_body(request, MAX_JSON)
        await run_in_threadpool(storage.put_meta, sid, client_id(request), body)
        return Response(status_code=204)

    @app.get("/api/v1/sessions/{sid}/segments/{index}/files/{kind}")
    async def get_file(sid: str, index: int, kind: str, request: Request):
        size = await run_in_threadpool(storage.file_size, sid, client_id(request), index, kind)
        return {"size": size}

    @app.put("/api/v1/sessions/{sid}/segments/{index}/files/{kind}")
    async def put_file(sid: str, index: int, kind: str, request: Request, offset: int = 0):
        data = await read_body(request, MAX_CHUNK)
        size = await run_in_threadpool(storage.append, sid, client_id(request), index, kind, offset, data)
        return {"size": size}

    @app.delete("/api/v1/sessions/{sid}/segments/{index}/files/{kind}", status_code=204)
    async def delete_file(sid: str, index: int, kind: str, request: Request):
        await run_in_threadpool(storage.delete_file, sid, client_id(request), index, kind)
        return Response(status_code=204)

    @app.post("/api/v1/sessions/{sid}/segments/{index}/complete", status_code=204)
    async def complete_segment(sid: str, index: int, request: Request):
        body = await read_json(request)
        sealed = await run_in_threadpool(
            storage.complete_segment, sid, client_id(request), index, body.get("segment"), body.get("files")
        )
        if sealed:
            jobs.segment_sealed(sid)
        return Response(status_code=204)

    @app.post("/api/v1/sessions/{sid}/complete", status_code=204)
    async def complete_session(sid: str, request: Request):
        body = await read_json(request)
        segments = body.get("segments") or []
        if not isinstance(segments, list) or not all(isinstance(i, int) for i in segments):
            raise StorageError("segments must be a list of integers")
        first = await run_in_threadpool(
            storage.complete_session, sid, client_id(request), body.get("manifest"), bool(body.get("aborted")), segments
        )
        if first:
            jobs.session_complete(sid)
        return Response(status_code=204)

    @app.get("/api/v1/sessions")
    async def list_sessions():
        states = await run_in_threadpool(storage.list_sessions)
        return {"sessions": [storage.summary(s) for s in states], "jobs": jobs.stats()}

    @app.get("/api/v1/sessions/{sid}")
    async def get_session(sid: str):
        state = await run_in_threadpool(storage.load_state, sid)
        return {**storage.summary(state), "detail": state}

    return app
