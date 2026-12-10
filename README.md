# Gamecap

**English** | [简体中文](README.zh-CN.md)

An OBS Studio plugin for frame-accurate gameplay video and keyboard/mouse input recording, with automatic segmented upload in the background.

---

## Requirements

| Item | Requirement |
|---|---|
| **Operating System** | Windows 10/11 (64-bit) or macOS 12.5+ (Apple Silicon & Intel) |
| **OBS Studio** | Version **31.0 or newer** |
| **Recording Type** | Standard (not Custom Output / FFmpeg) |
| **Recording Format** | **MKV** recommended (`MKV`, Hybrid MP4, or Hybrid MOV on OBS 33+) |

> [!WARNING]
> **OBS Studio older than 33 must use MKV.** Earlier versions of OBS drop the final frame when writing Hybrid MP4/MOV segments, which breaks frame-to-input alignment.

---

## Installation

### Windows

1. Close OBS Studio.
2. Install or update directly from GitHub in PowerShell *(if prompted for permissions, run PowerShell as administrator)*:
   ```powershell
   irm https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.ps1 | iex
   ```
   With upload settings pre-configured (`-BaseUrl` defaults to `http://117.135.59.65:10325` when unset; re-running without arguments updates the plugin and keeps existing settings):
   ```powershell
   & ([scriptblock]::Create((irm https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.ps1))) `
     -Token YOUR_TOKEN -Contributor YOUR_NAME
   ```
   *(Also supports `-BaseUrl http://117.135.59.65:10325`, `-Version`, `-ObsDir "D:\Portable\OBS Studio"`, `-PluginRoot`, and `-Uninstall`.)*

   Or download and extract a release zip, then double-click `install.bat` (or run `powershell -ExecutionPolicy Bypass -File .\install.ps1`).
3. Launch OBS Studio. Installation is complete when **Tools → Gamecap Settings…** appears in the menu bar.

<details>
<summary>Manual installation & uninstall (Windows)</summary>

- **Manual install**: Copy the `gamecap` folder into `C:\ProgramData\obs-studio\plugins\` (paste `%ProgramData%\obs-studio\plugins` in File Explorer). For portable-mode OBS, copy `gamecap\bin\64bit\*` into `<OBS>\obs-plugins\64bit\` and `gamecap\data\*` into `<OBS>\data\obs-plugins\gamecap\`.
- **Uninstall**: Close OBS and run `& ([scriptblock]::Create((irm https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.ps1))) -Uninstall` (or delete `C:\ProgramData\obs-studio\plugins\gamecap`). Settings and recordings are preserved.

</details>

### macOS

1. Quit OBS Studio.
2. Install or update directly from GitHub in Terminal (safe to re-run; automatically removes the macOS quarantine attribute):
   ```bash
   curl -fsSL https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.sh | sh
   ```
   With upload settings pre-configured (`--base-url` defaults to `http://117.135.59.65:10325` when unset; re-running without arguments updates the plugin and keeps existing settings):
   ```bash
   curl -fsSL https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.sh | sh -s -- \
     --token YOUR_TOKEN --contributor YOUR_NAME
   ```
   *(Also supports `--base-url http://117.135.59.65:10325`, `--version`, `--plugin-root`, and `--uninstall`.)*

   Or download and extract a release zip, then run `bash install.sh` inside the extracted folder.
3. Launch OBS Studio and confirm **Tools → Gamecap Settings…** appears in the menu bar.
4. Grant **Input Monitoring** permission so keyboard input can be captured:
   - Open **System Settings → Privacy & Security → Input Monitoring**
   - Enable **OBS**
   - **Restart OBS Studio**

   *(You can check the permission status under the **Input Monitoring** row inside **Tools → Gamecap Settings…**.)*

<details>
<summary>Manual installation & uninstall (macOS)</summary>

- **Manual install**: Copy `gamecap.plugin` into `~/Library/Application Support/obs-studio/plugins/` and run:
  ```bash
  xattr -dr com.apple.quarantine ~/Library/Application\ Support/obs-studio/plugins/gamecap.plugin
  ```
- **Uninstall**: Quit OBS and run `curl -fsSL https://raw.githubusercontent.com/sii-avalanche/gamecap/main/install.sh | sh -s -- --uninstall` (or delete `~/Library/Application Support/obs-studio/plugins/gamecap.plugin`). Settings and recordings are preserved.

</details>

---

## Quick Start

1. **Launch your game first.**
2. In OBS Studio, open **Tools → Gamecap Settings…**:
   - **Game window**: Select the running game. *(Click **Refresh window list** if it does not appear.)*
   - **Server address**: Enter the upload server URL provided by your administrator (leave empty to record locally without uploading).
   - **Contributor token** and **Nickname**: If your administrator gave you a token, enter it and the name you want to be shown under, once. Click **Save and check upload**; when **Upload status** says the token is accepted, they are right.
   - Click **OK**.
3. **Start and stop recording** in OBS as usual.

> [!IMPORTANT]
> - **Include `http://` in Server address** (for example, `http://192.168.1.10:8080`). Omitting `http://` prevents uploads from starting.
> - **macOS users must select a game.** macOS has no automatic Game Capture mode; if no game is selected, no keyboard or mouse input is recorded.

### What Happens Automatically

- **Scene & audio setup**: When you select a game and click **OK**, the plugin points your current scene's capture source at that game (creating one if needed — *Game Capture* on Windows, *macOS Screen Capture* on macOS), captures only that game's audio, and mutes desktop audio and microphone in the mixer.
- **Segmented upload**: Recordings are split every ~60 seconds and uploaded segment-by-segment in the background while you play.
- **Safe to close OBS after recording**: Once OBS finishes stopping the recording (the button returns to *Start Recording*), you may close OBS immediately. The uploader runs as an independent background process and continues until all segments are uploaded and cleaned up. If your computer shuts down mid-upload, it resumes automatically the next time OBS opens.
- **Automatic cleanup**: After the server confirms a segment, its local files are kept for the configured retention period (default: 10 minutes) and then deleted automatically. Unconfirmed files are never deleted.

---

## OBS Settings Requirements

- **Output Type**: Use **Standard** (do not use *Custom Output (FFmpeg)*).
- **Recording Quality**: Do **not** select *Lossless* (capture does not work in lossless mode). *Same as stream* works, but the plugin will not override your codec.
- **Recording Format**: Use **MKV** on OBS < 33; MKV, Hybrid MP4, or Hybrid MOV are supported on OBS 33+.
- **Encoder**: By default, the plugin configures OBS to use your hardware **HEVC** encoder (roughly 20% smaller files than H.264 at comparable quality). If no hardware HEVC encoder is available, OBS's existing encoder is kept.
- **Bandwidth**: At 1080p60 (*High Quality, Medium File Size*), HEVC averages ~8–10 Mbps (higher for fast-paced scenes). If upload bandwidth is slower than the recording bitrate, no data is lost—segments queue locally and finish uploading after recording ends.

---

## Settings Reference

Open **Tools → Gamecap Settings…** to configure. Changes apply the next time recording starts (except **Recording codec**, which requires restarting OBS).

| Setting | Default | Description |
|---|---|---|
| **Game window** | Automatic *(Win)* / None *(macOS)* | Target game to capture. On Windows, *Automatic* leaves your scene unchanged and follows the existing Game Capture source. |
| **Server address** | Empty | Upload server base URL, e.g. `http://192.168.1.10:8080`. Leave empty to keep recordings local (no upload, no deletion). |
| **Contributor token** | Empty | The token your administrator gave you; it says whose recordings these are. Enter it once. Leave empty for a server that does not use tokens. |
| **Nickname** | Empty | The name your recordings are shown under. Enter it once; changing it later also renames what you have already uploaded. |
| **Save and check upload** | — | Saves the three settings above now and asks the server whether uploads are accepted. The answer appears in **Upload status**. |
| **Upload status** | — | Whether uploading works: connected (and under which name), token unknown or turned off, nickname missing, server unreachable. Recordings that cannot be uploaded stay on this computer and are sent once the problem is fixed. |
| **Capture input while recording** | On | Master switch. When off, the plugin takes no action during recording. |
| **Segment length** | 60 s | Target duration per segment. Actual splits occur at the next keyframe. |
| **Keep local files after upload** | 10 min | Delay before deleting locally stored segments after server confirmation. |
| **Session folder** | `<OBS recording path>/gamecap` | Root directory for recorded sessions (`sessions/<session_id>/`). While enabled, recordings are written here instead of OBS's default recording folder. |
| **Record only the chosen game's sound** | On | Captures target game audio only and mutes global desktop/mic devices in the mixer (reversible anytime). |
| **Recording codec** | HEVC | Configures OBS to use hardware HEVC encoding, or selects *Leave OBS's setting alone*. Restart OBS after changing. |
| **Recording resolution** | 1080p | Sets OBS's output (scaled) resolution to this height, keeping the canvas's shape and never exceeding the canvas: 720p / 1080p / 1440p / 2160p, or *Leave OBS's setting alone*. Applies as soon as you confirm, unless OBS is recording or streaming. |
| **Local disk warning threshold** | 50 GB | Logs a warning when unuploaded local recordings exceed this size; never deletes unuploaded data. |
| **Automatically update Gamecap** | On | Checks GitHub Releases in the background and installs newer versions after OBS closes. |
| **Plugin version** | — | Current installed version and pending update status. |

- **Config file location**:
  - Windows: `%APPDATA%\obs-studio\plugin_config\gamecap\config.json`
  - macOS: `~/Library/Application Support/obs-studio/plugin_config/gamecap/config.json`
- **Upload log** (for checking upload progress or troubleshooting errors): `<Session folder>/uploader.log`

---

## Important Notes & Known Limitations

> [!CAUTION]
> **Privacy notice**: Keyboard and mouse input is captured whenever the selected game window is in the foreground. **In-game chat messages and login/password fields inside the game window will also be recorded.**

- **Foreground-only capture**: Switching away from the game pauses input recording until the game regains focus.
- **Game restarts on macOS**: If you restart the game on macOS and the OBS preview turns black, open **Tools → Gamecap Settings…** and click **OK** again to rebind the screen capture source.
- **Non-game desktop apps (Windows)**: Auto-setup uses OBS's *Game Capture* source, which may show a black screen for standard desktop apps. Add a *Window Capture* source manually if needed.
- **macOS key mapping & input details**: `Command` is mapped to the Windows key and `Option` to `Alt`; scroll wheel values include macOS scroll acceleration; cursor coordinates are normalized to the full captured display area.
- **Windows mouse timing**: Windows 11 coalesces background Raw Input mouse motion to ~8 ms intervals (displacement is merged, not dropped). Keyboard input is unaffected.
- **Unsigned binaries**: Neither the Windows nor macOS binaries are commercially code-signed; antivirus software on Windows may require an allowlist entry. Anti-cheat compatibility has not been individually tested across all games.

---

## Local Session Layout

Each recording creates a folder under `<Session folder>/sessions/<session_id>/` (accessible via **Tools → Gamecap: Open session folder**):

```text
<Session folder>/sessions/<session_id>/
  2026-12-10 01-48-56.mkv            # Segmented video files (~60 s each)
  seg_00000.frames / .events / .json # Per-segment frame timestamps, input events, metadata
  meta.json                          # Session metadata
  manifest.json                      # Written upon normal recording stop
```

---

*For server deployment, data format specifications, upload protocol, and build/development instructions, refer to `server/README.md` and `docs/` (`data-format.md`, `upload-protocol.md`, `development.md`) in the source repository.*
