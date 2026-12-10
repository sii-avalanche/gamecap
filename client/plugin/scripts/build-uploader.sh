#!/usr/bin/env bash
# macOS: builds the uploader as a universal binary into
# ../uploader/dist/gamecap-uploader, where build.sh picks it up.
#
#   scripts/build-uploader.sh        # needs Go 1.22 or newer; GO=/path/to/go overrides
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/mac-common.sh"

go="${GO:-go}"
command -v "$go" >/dev/null || { echo "Go not found; install it or set GO=/path/to/go" >&2; exit 1; }
uploader="$plugin_dir/../uploader"
out="$uploader/dist"
mkdir -p "$out"
for arch in arm64 amd64; do
	(cd "$uploader" && CGO_ENABLED=0 GOOS=darwin GOARCH="$arch" \
		"$go" build -trimpath -ldflags "-s -w" -o "$out/gamecap-uploader-$arch" .)
done
lipo -create "$out/gamecap-uploader-arm64" "$out/gamecap-uploader-amd64" -output "$out/gamecap-uploader"
rm "$out/gamecap-uploader-arm64" "$out/gamecap-uploader-amd64"
echo "Built $out/gamecap-uploader ($(lipo -archs "$out/gamecap-uploader"))"
