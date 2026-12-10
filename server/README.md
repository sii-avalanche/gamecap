# Gamecap Server

**English** | [简体中文](README.zh-CN.md)

Ingestion, validation, and export server for Gamecap recordings. It receives segmented uploads from multiple recording machines concurrently, generates playable incremental exports while recordings are still in progress, verifies frame-to-video alignment upon completion, and converts finished sessions to the [Lumine2-data](https://huggingface.co/datasets/LumineResearch/Lumine2-data) layout. The same Python package also provides offline CLI tools for local sessions.

---

## Quick Start

Requires Python >= 3.10 and [uv](https://docs.astral.sh/uv/):

```bash
cd server
uv sync --frozen
uv run --no-sync gamecap-server --data /srv/gamecap --port 8080
```

Configure each recording machine's OBS plugin under **Tools → Gamecap Settings… → Server address** with `http://<server-address>:8080`.

> [!CAUTION]
> - **No built-in authentication**: Any client able to reach this port can upload data. Deploy only on a trusted network or behind an access-controlled proxy.
> - **Single-process only**: Session locks and job queues are held in process memory. Never run multiple server processes or container replicas against the same `--data` directory.

---

## CLI Options

| Flag | Default | Description |
|---|---|---|
| `--data` | *(required)* | Root directory for stored raw sessions |
| `--host` | `0.0.0.0` | Bind address |
| `--port` | `8080` | Bind port |
| `--export-dir` | `<data>/exports/lumine` | Output directory for exported Lumine2 datasets |
| `--no-export` | `false` | Store and validate sessions only; disable all exports |
| `--no-partial-export` | `false` | Export only after session completion (disable live segment-by-segment HLS export) |
| `--workers` | `min(cpu_count, 4)` | Concurrent worker processes for incremental segment exports |
| `--finish-workers` | `1` | Concurrent worker processes for final session validation and MP4 merging |
| `--min-free-gb` | `5.0` | Minimum free disk space (GiB); below this threshold, uploads return `507` and exports pause |
| `--tokens` | *(off)* | Tokens file; when given, only uploads with a valid token are accepted (see below). Created if missing |

---

## Contributors and Tokens

To tell apart what different people upload, give each of them a token and make the server take uploads with a token only:

```bash
# Make 3 tokens (printed, and written to the file)
uv run gamecap-server token add --tokens /srv/gamecap/tokens.json -n 3 --note "first batch"

# Started with --tokens, the server refuses uploads without a valid token
uv run gamecap-server --data /srv/gamecap --tokens /srv/gamecap/tokens.json

uv run gamecap-server token list    --tokens /srv/gamecap/tokens.json   # id, state, token, nickname, note
uv run gamecap-server token disable --tokens /srv/gamecap/tokens.json <token, id or nickname>
uv run gamecap-server token enable  --tokens /srv/gamecap/tokens.json <token, id or nickname>
```

- **The tokens file is plain JSON** and can be edited by hand (add or remove tokens, set `enabled` to `false`, write notes). The server checks whether the file changed before every check, so no restart is needed. The file is readable by its owner only; whoever can read it can upload as any contributor, so keep it out of the export directory.
- **Nicknames come from the people recording.** They enter the token and a nickname once in the plugin's settings. The first use of a token writes the nickname into the tokens file; when they change it later, the file and everything they have already uploaded follow. A nickname edited in the file does not last: the recorder's own nickname replaces it at their next upload.
- **Description file in the export directory**: next to each session there is a `<session_id>.json` in which `contributor` is the nickname and `contributor_id` an 8-character id made from the token (it tells apart two people with the same nickname). Other fields that others wrote into this file (such as `split`, `keys`) are kept. The viewer shows who contributed each video from it.
- **Without `--tokens`** the server behaves as before and checks nothing; a nickname entered in the plugin is still recorded and shown, but nobody verified it.
- **Older clients cannot upload once tokens are on.** Their recordings stay on the recording machine, and are uploaded after the update once a token is entered.
- Tokens travel in clear text with each request. Put an HTTPS reverse proxy in front of a server that is reachable from the internet.

---

## Storage Layout

```text
<data>/
  sessions/<session_id>/
    meta.json, manifest.json
    seg_00000.json / .frames / .events
    2026-12-10 01-48-56.mkv             # Segment video (original client filename)
    server.json                         # Ownership, digests, validation & export status
    .upload/                            # In-flight uploads (removed on completion)

<export-dir>/
  <game>/
    <session_id>.mp4                    # Final merged video (no re-encoding)
    <session_id>.macroEvents.jsonl
    <session_id>.mouseMoveToMacroEvents.jsonl
    <session_id>.json                   # Description: contributor nickname and id (fields written by other tools are kept)
    <session_id>.m3u8                   # Temporary HLS playlist during upload (removed on finish)
    <session_id>.parts/                 # Temporary CMAF segments during upload (removed on finish)
```

- **Single source of truth**: Stored raw sessions use the exact same directory format as local recordings (see [docs/data-format.md](../docs/data-format.md)). Exports can be regenerated at any time.
- **Game folder naming**:
  - **Windows**: Named after the game's executable stem (e.g. `yuanshen.exe` → `yuanshen/`), falling back to window title if unavailable.
  - **macOS**: Named after the application name (e.g. `Baba Is You` → `baba_is_you/`), since macOS executables are often named after the underlying engine.

---

## Processing Pipeline

### 1. Incremental Export During Upload (HLS)

Unless `--no-partial-export` is set, every sealed segment extends a playable preview immediately:

1. Remuxes the segment into a fragmented MP4 (CMAF) chunk under `<session_id>.parts/` without re-encoding, placed on the session's unified `n / fps` timeline and sharing a single `init-*.mp4` header across segments.
2. Atomically rewrites both event JSONL files covering all segments received so far.
3. Atomically replaces `<session_id>.m3u8` (an HLS VOD playlist listing keyframe-aligned byte-range fragments of at least 2 seconds each, so playback start and seeking fetch only one GOP instead of an entire 60-second part).

Notes:
- Playlists are directly readable by `ffmpeg`, PyAV, Safari, and `hls.js`. Each segment's work is `O(segment size)`, independent of total session length.
- Segments are exported strictly in order. If a segment cannot be exported (e.g. missing video), incremental export stops there (recorded in `server.json` under `partial.failed`), while final validation and export still run on completion.
- Reading B-frame HLS playlists via `ffmpeg` may show a constant 1–2 frame display shift (not present in browsers or the final MP4); audio at part boundaries may have a sub-packet gap (~10 ms).

### 2. Completion, Validation & Final Export

Once the client calls `POST /api/v1/sessions/{sid}/complete`:

1. **Validation**: Verifies video frame counts against `.frames` logs, segment PTS/CTS continuity, keyframe starts, and event timestamp bounds. Results are written to `server.json`; failing sessions are flagged rather than discarded.
   - A 1–2 frame discrepancy on the final segment (due to OBS muxer stop timing) is tolerated, recorded in `validation.tail_diff`, and trimmed to the overlapping frame range during export.
2. **Final Export**: Losslessly merges all video segments into `<session_id>.mp4` (stream copy, exact `n / fps` timestamps), writes final JSONL event files, and removes temporary `.m3u8` and `.parts/`.
3. **Restart Recovery**: On startup, the server automatically resumes unfinished work—pending segments for active sessions, unvalidated finished sessions, and validated-but-unexported sessions. Failed exports are not retried automatically.

---

## Concurrency & Durability

- **Streaming disk writes**: Incoming upload chunks are streamed directly to disk rather than buffered in memory, keeping RAM usage flat as concurrent uploaders scale. Interrupted uploads retain received bytes and resume from the server-reported offset.
- **Process isolation**: Segment exports, validation, and final merges execute in isolated child processes so a malformed media file crashing `libav` cannot bring down the server or affect other sessions.
- **Separate worker pools**: Per-session work is serialized to preserve order while different sessions run in parallel (`--workers`). Long final merges run in a separate queue (`--finish-workers`) so they do not block incoming segments.
- **Durable sealing**: Segment files and metadata are `fsync`'d to disk before returning `204` to the uploader, guaranteeing data safety before the client deletes local copies after its retention period.
- **Disk-space protection**: When free space drops below `--min-free-gb`, uploads are rejected with HTTP `507` (clients retry safely later) and exports are deferred and retried every 10 minutes once space recovers.

---

## Monitoring & Query Endpoints

```bash
curl http://localhost:8080/healthz                      # Liveness & disk status
curl http://localhost:8080/api/v1/sessions              # All sessions, job queue & disk status
curl http://localhost:8080/api/v1/sessions/<session_id> # Full detail for one session
```

Key operational indicators in `GET /api/v1/sessions`:
- `jobs`: Queued and active counts for `advance` (incremental) and `finish` (final), plus `oldest_waiting_s`. Sustained growth in `oldest_waiting_s` indicates `--workers` should be increased.
- Per-session `pending_segments` / `partial_segments`: Export lag for active recordings.
- `disk`: `free_bytes`, `min_free_bytes`, and `accepting_uploads` (also exposed at `GET /healthz`).

---

## Lumine2-data Format Differences

Exports follow the [Lumine2-data](https://huggingface.co/datasets/LumineResearch/Lumine2-data) schema (filenames, fields, Windows virtual-key codes, millisecond timestamps). Three capture-level differences cannot be removed by conversion:

- **No key auto-repeat**: Holding a key records a single press event rather than repeated OS auto-repeat events.
- **Foreground-only input**: On focus loss, synthetic release events are emitted for held keys/buttons; on focus return, synthetic presses restore still-held inputs to keep the stream consistent.
- **Cursor visibility**: Absolute cursor coordinates are recorded only when the cursor is visible (e.g. menus), scaled from game window dimensions to video resolution.

Video frames are never re-encoded; bitrate and codec parameters remain identical to the original OBS recording, with timestamps rebuilt to exact `n / fps`.

---

## Offline CLI Tools & Testing

All tools operate directly on either local or server-stored session directories:

```bash
uv run gamecap-verify <session_dir> [--strict-tail]   # Consistency & video frame count check
uv run gamecap-aggregate <session_dir> -o out.jsonl   # Per-frame aggregated JSONL
uv run gamecap-export-lumine <session_dir> <out_dir>  # Standalone Lumine2 export
```

Run the test suite (synthesizes real encoded videos and tests upload, validation, and export end-to-end):

```bash
uv run pytest
```

For wire-level specifications, see [docs/upload-protocol.md](../docs/upload-protocol.md) and [docs/data-format.md](../docs/data-format.md).
