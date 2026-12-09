#!/usr/bin/env bash
# Runs the Windows Go toolchain on this module from inside WSL.
#
# Go cannot lock go.mod on the WSL filesystem, so the sources are mirrored to
# a Windows-local directory first. On Windows itself just use `go` directly.
#
#   ./wsl-go.sh test ./...
#   ./wsl-go.sh build            # writes dist/gamecap-uploader.exe
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
go_exe="$(command -v go.exe || true)"
[ -n "$go_exe" ] || go_exe="/mnt/c/Program Files/Go/bin/go.exe"
local_app="$(cmd.exe /d /c 'echo %LOCALAPPDATA%' 2>/dev/null | tr -d '\r')"
mirror="$(wslpath "$local_app")/gamecap-uploader-src"

rm -rf "$mirror"
mkdir -p "$mirror"
cp "$here"/go.mod "$here"/*.go "$mirror/"

cd "$mirror"
if [ "${1:-}" = "build" ]; then
	"$go_exe" build -buildvcs=false -trimpath -ldflags "-s -w" -o gamecap-uploader.exe .
	mkdir -p "$here/dist"
	cp gamecap-uploader.exe "$here/dist/"
	echo "built $here/dist/gamecap-uploader.exe"
else
	"$go_exe" "$@"
fi
