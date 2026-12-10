#!/usr/bin/env bash
# macOS: installs (or removes) the built plugin for the current user. Close
# OBS first.
#
#   scripts/install.sh
#   scripts/install.sh --uninstall
#
# The bundle goes to ~/Library/Application Support/obs-studio/plugins, the
# per-user plugin location OBS scans; the OBS.app itself is not touched.
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/mac-common.sh"

root="$HOME/Library/Application Support/obs-studio/plugins"
dest="$root/gamecap.plugin"

if pgrep -xq OBS; then
	echo "OBS is running. Quit it and run this script again." >&2
	exit 1
fi
pkill -x gamecap-uploader 2>/dev/null || true

if [ "${1:-}" = "--uninstall" ]; then
	rm -rf "$dest"
	echo "Removed $dest (recorded sessions and settings are kept)"
	exit 0
fi

bundle="$plugin_dir/dist/gamecap.plugin"
[ -d "$bundle" ] || { echo "Build the plugin first: $bundle not found" >&2; exit 1; }
mkdir -p "$root"
rm -rf "$dest"
cp -R "$bundle" "$dest"
[ -x "$dest/Contents/MacOS/gamecap-uploader" ] ||
	echo "warning: the uploader was not built; sessions will only be stored locally" >&2

echo "Installed to $dest"
echo 'Start OBS, then open Tools > "Gamecap Settings" to pick the game and set the server address.'
echo 'OBS must be allowed under System Settings > Privacy & Security > Input Monitoring.'
