#!/usr/bin/env bash
# Idempotent installer/uninstaller for Gamecap OBS Studio plugin (macOS).
#
# Usage:
#   bash install.sh
#   bash install.sh --server-url http://192.168.1.10:8080
#   bash install.sh --uninstall
#   bash install.sh --plugin-root /custom/plugins/dir
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
plugin_root="$HOME/Library/Application Support/obs-studio/plugins"
config_file="$HOME/Library/Application Support/obs-studio/plugin_config/gamecap/config.json"
server_url=""
uninstall=0

usage() {
	cat <<'EOF'
Usage: bash install.sh [options]

Options:
  --server-url URL     Pre-configure server_url in Gamecap config.json (must include http:// or https://)
  --plugin-root DIR    Override OBS plugins directory (default: ~/Library/Application Support/obs-studio/plugins)
  --uninstall          Remove the installed gamecap.plugin (keeps settings and recorded sessions)
  -h, --help           Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
	case "$1" in
	--uninstall)
		uninstall=1
		shift
		;;
	--server-url)
		[ "$#" -ge 2 ] || { echo "error: --server-url requires a value" >&2; exit 2; }
		server_url="$2"
		shift 2
		;;
	--server-url=*)
		server_url="${1#*=}"
		shift
		;;
	--plugin-root)
		[ "$#" -ge 2 ] || { echo "error: --plugin-root requires a value" >&2; exit 2; }
		plugin_root="$2"
		shift 2
		;;
	--plugin-root=*)
		plugin_root="${1#*=}"
		shift
		;;
	-h|--help)
		usage
		exit 0
		;;
	*)
		echo "error: unknown argument: $1" >&2
		usage >&2
		exit 2
		;;
	esac
done

if pgrep -xq OBS; then
	echo "OBS Studio is currently running. Please quit OBS completely and run this script again." >&2
	exit 1
fi

if pgrep -xq gamecap-uploader; then
	echo "Stopping running gamecap-uploader process..."
	pkill -x gamecap-uploader 2>/dev/null || true
	for _ in 1 2 3 4 5 6 7 8 9 10; do
		pgrep -xq gamecap-uploader || break
		sleep 0.5
	done
fi

dest="$plugin_root/gamecap.plugin"

if [ "$uninstall" -eq 1 ]; then
	if [ -e "$dest" ]; then
		rm -rf "$dest"
		echo "Removed $dest (settings and recordings kept)."
	else
		echo "Gamecap is not installed at $dest (nothing to remove)."
	fi
	exit 0
fi

src_bundle="$script_dir/gamecap.plugin"
if [ ! -d "$src_bundle" ] || [ ! -f "$src_bundle/Contents/MacOS/gamecap" ]; then
	echo "error: gamecap.plugin not found next to install.sh ($script_dir)." >&2
	echo "Please extract the entire release zip archive before running this script." >&2
	exit 1
fi

mkdir -p "$plugin_root"
tmp="$dest.tmp.$$"
trap 'rm -rf "$tmp"' EXIT
rm -rf "$tmp"
cp -R "$src_bundle" "$tmp"
chmod +x "$tmp/Contents/MacOS/gamecap"
if [ -f "$tmp/Contents/MacOS/gamecap-uploader" ]; then
	chmod +x "$tmp/Contents/MacOS/gamecap-uploader"
fi
xattr -dr com.apple.quarantine "$tmp" 2>/dev/null || true

rm -rf "$dest"
mv "$tmp" "$dest"
trap - EXIT

echo "Installed Gamecap to $dest"

if [ -n "$server_url" ]; then
	if ! command -v python3 >/dev/null 2>&1; then
		echo "warning: python3 not found; skipped writing --server-url to config.json" >&2
	else
		python3 - "$config_file" "$server_url" <<'PY'
import json, os, sys
from pathlib import Path
from urllib.parse import urlparse

cfg_path = Path(sys.argv[1])
raw_url = sys.argv[2].strip().rstrip("/")
if raw_url and not raw_url.startswith(("http://", "https://")):
    print(f"warning: --server-url '{raw_url}' had no scheme; prepending http://", file=sys.stderr)
    raw_url = "http://" + raw_url
parsed = urlparse(raw_url)
if parsed.scheme not in ("http", "https") or not parsed.netloc:
    sys.exit(f"error: invalid --server-url '{sys.argv[2]}'. Expected format: http://host:port")

cfg_path.parent.mkdir(parents=True, exist_ok=True)
data = {}
if cfg_path.exists():
    text = cfg_path.read_text(encoding="utf-8").strip()
    if text:
        data = json.loads(text)
data["server_url"] = raw_url
tmp = cfg_path.with_name(f"{cfg_path.name}.tmp.{os.getpid()}")
tmp.write_text(json.dumps(data, ensure_ascii=False, indent=4), encoding="utf-8")
tmp.replace(cfg_path)
print(f"Configured server_url = {raw_url} in {cfg_path}")
PY
	fi
fi

echo ""
echo "Installation complete."
echo "Next steps:"
echo "  1. Start OBS Studio and confirm Tools -> Gamecap Settings... appears."
echo "  2. Enable OBS under System Settings -> Privacy & Security -> Input Monitoring, then restart OBS."
echo "  3. Launch your game, open Tools -> Gamecap Settings..., select the game, and verify the Server address."
