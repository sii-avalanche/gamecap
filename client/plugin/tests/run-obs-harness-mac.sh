#!/usr/bin/env bash
# macOS: runs the headless OBS integration test against an OBS.app, then
# checks the recorded session against the video files.
#
#   tests/run-obs-harness-mac.sh [--obs /path/to/OBS.app] [output_id] [ext] [seconds] [segment_seconds] [encoder_id] [media file]
#
# output_id / ext: ffmpeg_muxer mkv (default), mp4_output mp4, mov_output mov
# encoder_id: obs_x264 (default), com.apple.videotoolbox.videoencoder.ave.avc,
#             com.apple.videotoolbox.videoencoder.ave.hevc
# KEEP=1 leaves the run directory in place for inspection.
#
# Build first:  scripts/build.sh --tests
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$here/../scripts/mac-common.sh"

obs=""
if [ "${1:-}" = "--obs" ]; then
	obs="$2"
	shift 2
fi
obs="$(resolve_obs_app "$obs")"
output_id="${1:-ffmpeg_muxer}"
ext="${2:-mkv}"
seconds="${3:-17}"
segment="${4:-5}"
encoder="${5:-}"
media="${6:-}"

# OBS looks for its mux helper next to the running executable, and the
# helper looks for its libraries in ../Frameworks; give the test program
# the same surroundings the OBS executable has.
run="$(mktemp -d "${TMPDIR:-/tmp}/gamecap-harness.XXXXXX")"
[ "${KEEP:-0}" = 1 ] || trap 'rm -rf "$run"' EXIT
mkdir -p "$run/Contents/MacOS" "$run/work"
cp "$plugin_dir/dist/obs_harness" "$run/Contents/MacOS/"
ln -s "$obs/Contents/Frameworks" "$run/Contents/Frameworks"
ln -s "$obs/Contents/MacOS/obs-ffmpeg-mux" "$run/Contents/MacOS/obs-ffmpeg-mux"
cp -R "$plugin_dir/dist/gamecap.plugin" "$run/gamecap.plugin"

"$run/Contents/MacOS/obs_harness" "$obs" "$run/gamecap.plugin/Contents/MacOS/gamecap" \
	"$run/gamecap.plugin/Contents/Resources" "$run/work" \
	"$output_id" "$ext" "$seconds" "$segment" "$encoder" "$media" 2>&1 |
	grep -E '^\[harness\]|gamecap|error|Error|fail' || true

# The harness saved settings through the plugin's settings source.
config="$(find "$run/work/obs-config" -name config.json | head -n 1)"
if [ -z "$config" ] || ! grep -q '"segment_seconds": 30' "$config" || ! grep -q 'example.test:8080' "$config" ||
	! grep -q '"token": "gc_harness"' "$config" || ! grep -q '"nickname": "harness"' "$config"; then
	echo "settings were not saved to config.json" >&2
	exit 1
fi
echo "settings: saved to $(basename "$(dirname "$config")")/config.json"

session="$(find "$run/work/data/sessions" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | head -n 1)"
if [ -z "$session" ]; then
	echo "no session directory was produced" >&2
	exit 1
fi
echo "session: $session"
uv run --quiet --project "$plugin_dir/../../server" gamecap-verify "$session" \
	--video-dir "$session" --expect-segments-min "${MIN_SEGMENTS:-2}" --strict-tail
