# Gamecap Client

**English** | [简体中文](README.zh-CN.md)

Client-side components for Gamecap, consisting of the **OBS Studio plugin** (`plugin/`, C++17) and the **background uploader daemon** (`uploader/`, Go). Supports Windows 10/11 (x64) and macOS 12.5+ (Apple Silicon & Intel) with OBS Studio 31.0+.

> [!NOTE]
> Looking to install and record? See the recorder guide in [README.md](../README.md).

---

## Architecture

The client is intentionally split into two separate processes so network latency, retries, or server outages can never affect OBS frame pacing or recording stability:

| Component | Language | Responsibility |
|---|---|---|
| `plugin/` | C++17 / Obj-C++ | OBS hooks, per-packet frame composition timestamps, OS-level keyboard/mouse capture, keyframe-aligned file splitting, automatic scene/audio/codec setup, settings UI |
| `uploader/` | Go | Standalone single-instance daemon: scans session folders, uploads 8 MiB chunks with resume & SHA-256 verification, completes sessions, and deletes confirmed local files after retention |

### Directory Layout

```text
client/
  plugin/
    src/
      core/       # Platform-independent binary format, input state, macOS keymap, async SessionWriter
      obs/        # OBS module entry, output/packet hooks, config, encoder policy, Qt settings dialog
      win/        # Windows Raw Input capture, WASAPI game audio, Win32 process launcher
      mac/        # macOS CGEventTap capture, ScreenCaptureKit source setup, posix_spawn launcher
    data/locale/  # UI translations (en-US.ini, zh-CN.ini)
    scripts/
      release/    # Idempotent end-user installers bundled into release zips (install.ps1/.bat/.sh)
      *.ps1/*.sh  # Developer SDK setup, build, local install, and release packaging scripts
    tests/        # C++ core unit tests, headless libobs harness, macOS input_probe
  uploader/
    main.go       # Daemon loop, single-instance lock, parent-PID lifecycle, uploader.log rotation
    uploader.go   # Segment/session upload state machine, crash handling, retention cleanup
    client.go     # HTTP v1 protocol client (8 MiB chunked resume)
    session.go    # Local session directory & marker reader
    config.go     # Shared config.json loader
```

---

## Runtime Lifecycle

1. **OBS loads plugin**: Spawns `gamecap-uploader` in its own process group (`CREATE_NEW_PROCESS_GROUP` on Windows, `POSIX_SPAWN_SETPGROUP` on macOS) with `--config <config.json> --parent-pid <obs_pid>`. A second instance for the same data directory exits immediately.
2. **Recording starts**: The plugin creates `<data_dir>/sessions/<session_id>/`, writes `meta.json`, hooks OBS's recording output packet callback, and starts capturing foreground game input on the same monotonic clock.
3. **During recording**: At each segment boundary (`segment_seconds`), OBS splits to a new video file at the next keyframe. Once a segment's video handle closes, `gamecap-uploader` streams `frames`, `events`, and `video` to the server and seals the segment.
4. **Recording stops**: The plugin finalizes the last segment and atomically writes `manifest.json`. The uploader finishes remaining segments and calls `POST /api/v1/sessions/{sid}/complete`.
5. **After OBS exits**: `gamecap-uploader` stays alive until all pending uploads and local retention cleanups complete (or exits after 30 minutes of continuous errors if offline, resuming automatically when OBS next launches). Files are never deleted locally until confirmed by the server.

---

## Building & Packaging

> [!IMPORTANT]
> OBS refuses to load plugins compiled against a newer OBS SDK than the running OBS version. Official releases target **OBS 31.0**.

### Windows

Requires Visual Studio 2022+ (Desktop C++ workload), Go 1.22+, and an OBS installation (or `client\plugin\scripts\fetch-obs.ps1`):

```powershell
# Build plugin (first run fetches matching OBS headers and generates import libs)
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\build.ps1 -ObsDir "D:\path\to\OBS Studio"

# Build uploader
cd client\uploader
go build -o dist\gamecap-uploader.exe .

# Install locally for development (close OBS first) or create release zip
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\install.ps1
powershell -ExecutionPolicy Bypass -File client\plugin\scripts\package.ps1
```

From WSL, use `client/uploader/wsl-go.sh build` and invoke `build.ps1` via `powershell.exe`.

### macOS

Requires Xcode Command Line Tools, current stable Go (Go 1.22 binaries lack `LC_UUID` on recent macOS), and `OBS.app` (or `client/plugin/scripts/fetch-obs.sh`):

```bash
cd client/plugin
scripts/build-uploader.sh        # Universal uploader binary
scripts/build.sh --tests         # Plugin + test binaries (pass --obs-arm64 / --obs-x86_64 for universal)
scripts/install.sh               # Install locally for development (quit OBS first)
scripts/package.sh               # Create release zip (includes install.sh, INSTALL.txt, READMEs)
```

---

## Testing & Diagnostics

```bash
client/plugin/tests/run-core-tests.sh   # C++ core unit tests
cd client/uploader && go test ./...     # Uploader unit & protocol tests
```

Headless `libobs` integration tests (build with `-Tests` / `--tests` first):

```powershell
# Windows
client\plugin\tests\run-obs-harness.ps1 -ObsDir "D:\path\to\OBS Studio"
```

```bash
# macOS
client/plugin/tests/run-obs-harness-mac.sh
```

Diagnostics:
- **macOS raw input probe** (verify Input Monitoring permission, key mapping, and mouse deltas without OBS):
  ```bash
  client/plugin/dist/input_probe <bundle_id_or_exe_name> [seconds]
  ```
- **Config & uploader log**:
  - Windows: `%APPDATA%\obs-studio\plugin_config\gamecap\config.json` and `<data_dir>\uploader.log`
  - macOS: `~/Library/Application Support/obs-studio/plugin_config/gamecap/config.json` and `<data_dir>/uploader.log`

---

## Related Documentation

- [README.md](../README.md) — End-user installation and recording guide
- [server/README.md](../server/README.md) — Ingestion server deployment and operations
- [docs/data-format.md](../docs/data-format.md) — Binary & JSON session format specification
- [docs/upload-protocol.md](../docs/upload-protocol.md) — HTTP upload protocol (v1)
- [docs/development.md](../docs/development.md) — Full build, test matrix, and CI/release workflow
