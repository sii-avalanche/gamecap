"""HTTP API. Implements docs/upload-protocol.md plus read-only listings."""

from __future__ import annotations

import errno
import json
import re
from contextlib import asynccontextmanager
from pathlib import Path

from fastapi import FastAPI, Request
from fastapi.concurrency import run_in_threadpool
from fastapi.responses import JSONResponse, Response

from .jobs import InProcessRunner, Jobs
from .storage import InsufficientStorage, Storage, StorageError
from .tokens import Tokens, clean_nickname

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
    min_free_bytes: int = 0,
    tokens_file: Path | None = None,
) -> FastAPI:
    """background_jobs=False (tests): nothing runs until the caller asks
    for it with app.state.jobs.run_pending(), and it runs in this process.

    tokens_file: when given, only requests with a token from that file may
    upload (see tokens.py)."""
    tokens = Tokens(tokens_file) if tokens_file else None
    storage = Storage(Path(data_dir), min_free_bytes=min_free_bytes)
    jobs = Jobs(
        storage,
        export_dir,
        runner=None if background_jobs else InProcessRunner(),
        workers=workers,
        finish_workers=finish_workers,
        partial=partial,
        min_free_bytes=min_free_bytes,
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
    app.state.tokens = tokens

    @app.exception_handler(StorageError)
    async def storage_error(_request: Request, err: StorageError):
        return JSONResponse({"error": str(err), **err.extra}, status_code=err.status)

    def client_id(request: Request) -> str:
        raw = request.headers.get("x-gamecap-client", "") or "unknown"
        return _CLIENT_RE.sub("_", raw)[:64] or "unknown"

    async def who(request: Request, naming: bool = False) -> tuple[str, dict | None, bool]:
        """The client and the contributor a request comes from, and whether
        the contributor's nickname has just changed. Refuses the request
        when tokens are in use and it has no good one.

        naming: the request may give the contributor a new nickname. Only
        the first request of a session does, so that two machines sharing a
        token do not rename each other with every request."""
        client = client_id(request)
        nickname = clean_nickname(request.headers.get("x-gamecap-nickname"))
        if tokens is None:
            # Nobody is checked, so this is only what the recorder says.
            return client, ({"nickname": nickname} if nickname else None), False
        scheme, _, token = request.headers.get("authorization", "").partition(" ")
        token = token.strip() if scheme.lower() == "bearer" else ""
        if naming:
            contributor, changed = await run_in_threadpool(tokens.named, token, nickname)
        else:
            contributor, changed = await run_in_threadpool(tokens.check, token), False
        return client, contributor.as_dict(), changed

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

    def summary(state: dict) -> dict:
        found = storage.summary(state)
        if not jobs.partial:
            found["pending_segments"] = 0
        return found

    @app.get("/healthz")
    async def healthz():
        return {"ok": True, "tokens_required": tokens is not None, **await run_in_threadpool(storage.disk)}

    @app.post("/api/v1/hello")
    async def hello(request: Request):
        """What a recorder asks before it has anything to send: whether its
        token is good, and under which name its uploads will show."""
        _client, contributor, renamed = await who(request, naming=True)
        if renamed:
            await run_in_threadpool(jobs.contributor_renamed, contributor)
        return {"tokens_required": tokens is not None, "contributor": contributor}

    @app.put("/api/v1/sessions/{sid}/meta", status_code=204)
    async def put_meta(sid: str, request: Request):
        client, contributor, renamed = await who(request, naming=True)
        body = await read_body(request, MAX_JSON)
        await run_in_threadpool(storage.put_meta, sid, client, body, contributor)
        if renamed:
            await run_in_threadpool(jobs.contributor_renamed, contributor)
        return Response(status_code=204)

    @app.get("/api/v1/sessions/{sid}/segments/{index}/files/{kind}")
    async def get_file(sid: str, index: int, kind: str, request: Request):
        client, contributor, _ = await who(request)
        size = await run_in_threadpool(storage.file_size, sid, client, index, kind, contributor)
        return {"size": size}

    @app.put("/api/v1/sessions/{sid}/segments/{index}/files/{kind}")
    async def put_file(sid: str, index: int, kind: str, request: Request, offset: int = 0):
        client, contributor, _ = await who(request)
        declared = request.headers.get("content-length")
        if declared and int(declared) > MAX_CHUNK:
            raise StorageError("request body too large")
        # The body goes to the file as it arrives, so a request never holds
        # more than one network read in memory, however many upload at once.
        f = await run_in_threadpool(
            storage.begin_append, sid, client, index, kind, offset, int(declared or 0), contributor
        )
        failure: StorageError | None = None
        try:
            received = 0
            async for chunk in request.stream():
                received += len(chunk)
                if received > MAX_CHUNK:
                    failure = StorageError("request body too large")
                    break
                await run_in_threadpool(f.write, chunk)
        except OSError as err:
            if err.errno != errno.ENOSPC:
                raise
            failure = InsufficientStorage("the server's disk is full; the upload is refused until there is room again")
        finally:
            size = await run_in_threadpool(storage.end_append, sid, index, kind, f)
        if failure:
            raise failure
        return {"size": size}

    @app.delete("/api/v1/sessions/{sid}/segments/{index}/files/{kind}", status_code=204)
    async def delete_file(sid: str, index: int, kind: str, request: Request):
        client, contributor, _ = await who(request)
        await run_in_threadpool(storage.delete_file, sid, client, index, kind, contributor)
        return Response(status_code=204)

    @app.post("/api/v1/sessions/{sid}/segments/{index}/complete", status_code=204)
    async def complete_segment(sid: str, index: int, request: Request):
        client, contributor, _ = await who(request)
        body = await read_json(request)
        sealed = await run_in_threadpool(
            storage.complete_segment, sid, client, index, body.get("segment"), body.get("files"), contributor
        )
        if sealed:
            jobs.segment_sealed(sid)
        return Response(status_code=204)

    @app.post("/api/v1/sessions/{sid}/complete", status_code=204)
    async def complete_session(sid: str, request: Request):
        client, contributor, _ = await who(request)
        body = await read_json(request)
        segments = body.get("segments") or []
        if not isinstance(segments, list) or not all(isinstance(i, int) for i in segments):
            raise StorageError("segments must be a list of integers")
        first = await run_in_threadpool(
            storage.complete_session,
            sid,
            client,
            body.get("manifest"),
            bool(body.get("aborted")),
            segments,
            contributor,
        )
        if first:
            jobs.session_complete(sid)
        return Response(status_code=204)

    @app.get("/api/v1/sessions")
    async def list_sessions():
        states = await run_in_threadpool(storage.list_sessions)
        return {"sessions": [summary(s) for s in states], "jobs": jobs.stats(), "disk": storage.disk()}

    @app.get("/api/v1/sessions/{sid}")
    async def get_session(sid: str):
        state = await run_in_threadpool(storage.load_state, sid)
        return {**summary(state), "detail": state}

    return app
