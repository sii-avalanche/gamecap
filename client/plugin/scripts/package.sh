#!/usr/bin/env bash
# macOS: packs the built plugin (with the uploader inside) into a zip that
# can be installed on another Mac without this repository or any build
# tools. Build first: build-uploader.sh, then build.sh.
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/mac-common.sh"

dist="$plugin_dir/dist"
repo_root="$(cd "$plugin_dir/../.." && pwd)"
bundle="$dist/gamecap.plugin"
[ -d "$bundle" ] || { echo "$bundle not found; build it first" >&2; exit 1; }
[ -x "$bundle/Contents/MacOS/gamecap-uploader" ] || { echo "the bundle has no uploader; run build-uploader.sh and build.sh" >&2; exit 1; }
[ -f "$repo_root/README.md" ] && [ -f "$repo_root/README.zh-CN.md" ] || { echo "README.md / README.zh-CN.md not found in $repo_root" >&2; exit 1; }
[ -f "$plugin_dir/scripts/release/install.sh" ] || { echo "scripts/release/install.sh not found" >&2; exit 1; }

archs="$(lipo -archs "$bundle/Contents/MacOS/gamecap")"
case "$archs" in
*arm64*x86_64* | *x86_64*arm64*) suffix="universal" ;;
*) suffix="$archs" ;;
esac
zip="$dist/gamecap-$(gamecap_version)-macos-$suffix.zip"

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
cp -R "$bundle" "$stage/gamecap.plugin"
cp "$plugin_dir/scripts/INSTALL-macOS.txt" "$stage/INSTALL.txt"
cp "$repo_root/README.md" "$repo_root/README.zh-CN.md" "$stage/"
cp "$plugin_dir/scripts/release/install.sh" "$stage/install.sh"
chmod +x "$stage/install.sh"
rm -f "$zip"
# ditto keeps the executable bits; no resource forks or extended attributes.
ditto -c -k --norsrc --noextattr "$stage" "$zip"
echo "Packaged $zip"
