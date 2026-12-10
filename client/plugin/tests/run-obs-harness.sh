#!/usr/bin/env bash
# Runs the headless OBS integration test from WSL against a Windows OBS
# install, then checks the recorded session against the video files.
#
#   tests/run-obs-harness.sh "<OBS dir as a WSL path>" [output_id] [ext] [seconds] [segment_seconds] [encoder_id] [media file]
#
# encoder_id: obs_x264 (default), obs_nvenc_h264_tex, obs_nvenc_hevc_tex, obs_nvenc_av1_tex
# KEEP=1 leaves the run directory in place for inspection.
#
# Build first:  powershell.exe -File scripts/build.ps1 -Tests
set -euo pipefail

obs_wsl="${1:?usage: run-obs-harness.sh <obs dir> [output_id] [ext] [seconds] [segment_seconds]}"
output_id="${2:-ffmpeg_muxer}"
ext="${3:-mkv}"
seconds="${4:-17}"
segment="${5:-5}"
encoder="${6:-}"
media="${7:-}"
[ -z "$media" ] || media="$(wslpath -m "$media")"

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
plugin_dir="$(dirname "$here")"

# Run from a Windows-local directory; the mux helper process is looked up
# next to the running executable.
local_app="$(cmd.exe /d /c 'echo %LOCALAPPDATA%' 2>/dev/null | tr -d '\r')"
run_wsl="$(wslpath "$local_app")/gamecap-harness"
rm -rf "$run_wsl"
mkdir -p "$run_wsl/plugin/data" "$run_wsl/work"
cp "$plugin_dir/dist/obs_harness.exe" "$run_wsl/"
cp "$plugin_dir/dist/gamecap.dll" "$run_wsl/plugin/"
cp -r "$plugin_dir/data/." "$run_wsl/plugin/data/"
# Helper programs OBS looks up next to the running executable.
cp "$obs_wsl/bin/64bit/obs-ffmpeg-mux.exe" "$obs_wsl/bin/64bit/obs-nvenc-test.exe" "$run_wsl/"

to_win() { wslpath -m "$1"; }

(
	cd "$obs_wsl/bin/64bit"
	"$run_wsl/obs_harness.exe" "$(to_win "$obs_wsl")" "$(to_win "$run_wsl/plugin/gamecap.dll")" \
		"$(to_win "$run_wsl/plugin/data")" "$(to_win "$run_wsl/work")" \
		"$output_id" "$ext" "$seconds" "$segment" "$encoder" "$media"
) | tr -d '\r' | grep -E '^\[harness\]|gamecap|error|Error|fail' || true

# The harness saved settings through the plugin's settings source.
config="$(find "$run_wsl/work/obs-config" -name config.json | head -n 1)"
if [ -z "$config" ] || ! grep -q '"segment_seconds": 30' "$config" || ! grep -q 'example.test:8080' "$config" ||
	! grep -q '"token": "gc_harness"' "$config" || ! grep -q '"nickname": "harness"' "$config"; then
	echo "settings were not saved to config.json" >&2
	exit 1
fi
echo "settings: saved to $(basename "$(dirname "$config")")/config.json"

session="$(find "$run_wsl/work/data/sessions" -mindepth 1 -maxdepth 1 -type d | head -n 1)"
if [ -z "$session" ]; then
	echo "no session directory was produced" >&2
	exit 1
fi
echo "session: $session"
uv run --quiet --project "$plugin_dir/../../server" gamecap-verify "$session" \
	--video-dir "$session" --expect-segments-min "${MIN_SEGMENTS:-2}" --strict-tail
