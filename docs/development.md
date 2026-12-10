# Development Guide

This document covers repository layout, frame-alignment architecture, local builds, tests, and the CI/release workflow for **Gamecap**.

## Repository Structure

| Path | Description |
|---|---|
| `client/plugin` | OBS Studio plugin (C++, Windows & macOS): per-frame timestamps, keyboard/mouse capture, segmentation, settings UI |
| `client/uploader` | Standalone uploader daemon (Go): chunked resumable upload and retention-based local cleanup |
| `server` | Storage, validation, incremental HLS export, and Lumine2 export server & CLI tools (Python); see [server/README.md](../server/README.md) |
| `docs/data-format.md` | Local session binary & JSON format specification |
| `docs/upload-protocol.md` | Client–server HTTP upload protocol (v1) |

## Frame-to-Input Alignment

Alignment relies on stamping both video frames and input events from the same monotonic clock:

- The plugin registers a per-packet callback on OBS's recording output to capture the composition timestamp of each encoded video frame.
- On Windows, keyboard and mouse events are captured via Raw Input and stamped immediately using the same clock; on macOS, events are captured via a read-only event tap using the system event timestamp, which shares OBS's clock.
- At each configured segment boundary, the plugin instructs OBS to split the output file at the next keyframe. Every segment produces one video file, one `.frames` log, and one `.events` log covering the exact same time span.
- The server verifies frame log counts against actual video packet counts on ingest and flags any mismatch.

In real recordings, frame intervals match `1/60 s` with zero drift; end-to-end mouse-to-pixel latency is consistently 2–3 frames across segments (reflecting actual game input processing, rendering, and capture latency).

## Server & Offline CLI Quick Reference

```bash
cd server
uv run gamecap-server --data /srv/gamecap --port 8080
```

Offline tools work directly on local session directories without running a server:

```bash
cd server
uv run gamecap-verify <session_dir>                  # Consistency check (including video frame counts)
uv run gamecap-aggregate <session_dir> -o out.jsonl  # Per-frame aggregated JSONL
uv run gamecap-export-lumine <session_dir> <out_dir> # Export to Lumine2-data layout
```

See [server/README.md](../server/README.md) for concurrency, incremental export, monitoring, and deployment options.

## Building

### Windows

Prerequisites:
- Visual Studio 2022 or newer (Desktop development with C++ workload)
- Go 1.22 or newer
- An OBS Studio installation (or download an official release via `client\plugin\scripts\fetch-obs.ps1`)

```powershell
# Plugin (first run downloads matching OBS headers and generates import libs)
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\build.ps1 -ObsDir "D:\path\to\OBS Studio"

# Uploader
cd client\uploader
go build -o dist\gamecap-uploader.exe .

# Install locally (close OBS first) or build a release zip
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\install.ps1
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\package.ps1
```

If OBS is installed via the standard installer, `-ObsDir` can be omitted. From WSL:

```bash
powershell.exe -ExecutionPolicy Bypass -File "$(wslpath -w client/plugin/scripts/build.ps1)" -ObsDir 'D:\path\to\OBS Studio'
client/uploader/wsl-go.sh build
```

### macOS

Prerequisites:
- Xcode Command Line Tools
- Current stable Go (binaries linked by Go 1.22 lack `LC_UUID` and fail to launch on recent macOS)
- An `OBS.app` installation (or download via `client/plugin/scripts/fetch-obs.sh`)

```bash
cd client/plugin
scripts/build-uploader.sh        # Uploader (universal binary)
scripts/build.sh --tests         # Plugin and test binaries (first run fetches matching OBS headers)
scripts/install.sh               # Install locally (quit OBS first); --uninstall to remove
scripts/package.sh               # Build release zip
```

`build.sh` auto-detects `/Applications/OBS.app` and Steam installations for the host architecture; pass `--obs <path>` to override. For universal release binaries, pass `--obs-arm64` and `--obs-x86_64`.

> [!NOTE]
> OBS refuses to load plugins built against a newer OBS SDK than the running OBS version. Official releases are therefore built against **OBS 31.0**.

To test raw input permissions, key mapping, mouse deltas, and cursor-lock detection directly against a game without OBS:

```bash
client/plugin/dist/input_probe <bundle_id_or_exe_name> [seconds]
```

*(The terminal running `input_probe` requires macOS Input Monitoring permission.)*

## Testing

```bash
client/plugin/tests/run-core-tests.sh        # Plugin core unit tests (any C++17 compiler)
cd server && uv run pytest                   # Server and data tools
cd client/uploader && go test ./...          # Uploader (in WSL: ./wsl-go.sh test ./...)
```

Headless libobs integration tests (build with `-Tests` / `--tests` first):

```powershell
# Windows
client\plugin\tests\run-obs-harness.ps1 -ObsDir "D:\path\to\OBS Studio"
client\plugin\tests\run-obs-harness.ps1 -ObsDir "D:\path\to\OBS Studio" -OutputId mp4_output -Ext mp4
```

```bash
# macOS
client/plugin/tests/run-obs-harness-mac.sh                          # MKV, x264
client/plugin/tests/run-obs-harness-mac.sh mov_output mov           # Hybrid MOV
client/plugin/tests/run-obs-harness-mac.sh ffmpeg_muxer mkv 17 5 com.apple.videotoolbox.videoencoder.ave.hevc
```

WSL uses `client/plugin/tests/run-obs-harness.sh`, which also supports specifying an encoder (e.g. `obs_nvenc_hevc_tex`) and replaying a video source.

Input capture, focus tracking, settings UI, and automatic scene setup depend on a live OBS frontend and game window and should be manually verified after changes.

## CI & Release

- **CI** ([`.github/workflows/ci.yml`](../.github/workflows/ci.yml)): Runs on every push and PR—executes all unit tests, builds Windows and macOS plugins against OBS 31.0, and runs integration tests across OBS 31.0 and newer releases (Windows 31.1 / 32.2 / 33.0, macOS 33.0).
- **Release** ([`.github/workflows/release.yml`](../.github/workflows/release.yml)):
  1. Update `GAMECAP_VERSION` in `client/plugin/src/obs/version.h` (and matching version strings) and commit.
  2. Create and push a matching tag (e.g. `git tag v0.2.1 && git push origin v0.2.1`).
  3. The workflow builds and attaches `gamecap-<version>-windows-x64.zip` and `gamecap-<version>-macos-universal.zip` (each containing the plugin, uploader, idempotent installer script(s), `INSTALL.txt`, `README.md`, and `README.zh-CN.md`). Release fails if the tag does not match `version.h`.
