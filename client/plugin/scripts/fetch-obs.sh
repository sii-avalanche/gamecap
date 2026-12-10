#!/usr/bin/env bash
# macOS: downloads an official OBS Studio release and copies its OBS.app out
# of the disk image, for machines that have no OBS installed (CI). The
# result can be passed to build.sh.
#
#   scripts/fetch-obs.sh <version> <arch: arm64|x86_64> <out dir>
#   scripts/fetch-obs.sh 33.0.3 arm64 obs-arm64      # -> obs-arm64/OBS.app
set -euo pipefail

version="${1:?usage: fetch-obs.sh <version> <arm64|x86_64> <out dir>}"
arch="${2:?usage: fetch-obs.sh <version> <arm64|x86_64> <out dir>}"
out="${3:?usage: fetch-obs.sh <version> <arm64|x86_64> <out dir>}"

if [ -d "$out/OBS.app/Contents/Frameworks/libobs.framework" ]; then
	echo "OBS already present at $out/OBS.app"
	exit 0
fi
case "$arch" in
arm64) name="OBS-Studio-$version-macOS-Apple.dmg" ;;
x86_64) name="OBS-Studio-$version-macOS-Intel.dmg" ;;
*) echo "unknown architecture: $arch" >&2; exit 2 ;;
esac
url="https://github.com/obsproject/obs-studio/releases/download/$version/$name"

work="$(mktemp -d)"
mount="$work/mnt"
cleanup() {
	hdiutil detach "$mount" -quiet 2>/dev/null || true
	rm -rf "$work"
}
trap cleanup EXIT

echo "Downloading $url"
curl -fsSL --retry 3 -o "$work/obs.dmg" "$url"
mkdir -p "$mount" "$out"
hdiutil attach "$work/obs.dmg" -nobrowse -readonly -mountpoint "$mount" -quiet
cp -R "$mount/OBS.app" "$out/OBS.app"
[ -d "$out/OBS.app/Contents/Frameworks/libobs.framework" ] || { echo "unexpected disk image layout" >&2; exit 1; }
echo "OBS $version ($arch) copied to $out/OBS.app"
