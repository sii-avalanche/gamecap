#!/usr/bin/env bash
# macOS: builds the uploader as a universal binary into
# ../uploader/dist/gamecap-uploader, where build.sh picks it up.
#
#   scripts/build-uploader.sh        # needs a current Go; GO=/path/to/go overrides
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/mac-common.sh"

go="${GO:-go}"
command -v "$go" >/dev/null || { echo "Go not found; install it or set GO=/path/to/go" >&2; exit 1; }
uploader="$plugin_dir/../uploader"
out="$uploader/dist"
mkdir -p "$out"
version="$(gamecap_version)"
for arch in arm64 amd64; do
	(cd "$uploader" && CGO_ENABLED=0 GOOS=darwin GOARCH="$arch" \
		"$go" build -trimpath -ldflags "-s -w -X main.version=$version" -o "$out/gamecap-uploader-$arch" .)
done
# Go 1.22 and earlier leave out the LC_UUID load command, and recent macOS
# refuses to start a program without it.
for arch in arm64 amd64; do
	otool -l "$out/gamecap-uploader-$arch" | grep -q LC_UUID || {
		echo "$("$go" version) builds programs that recent macOS will not start; use a newer Go" >&2
		exit 1
	}
done
lipo -create "$out/gamecap-uploader-arm64" "$out/gamecap-uploader-amd64" -output "$out/gamecap-uploader"
rm "$out/gamecap-uploader-arm64" "$out/gamecap-uploader-amd64"
echo "Built $out/gamecap-uploader ($(lipo -archs "$out/gamecap-uploader"))"
