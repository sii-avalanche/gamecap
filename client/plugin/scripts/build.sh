#!/usr/bin/env bash
# macOS: builds gamecap.plugin (and optionally the test programs) with the
# system clang, against an installed OBS.app.
#
#   scripts/build.sh [--obs /path/to/OBS.app] [--obs-x86_64 /path/to/OBS.app]
#                    [--obs-arm64 /path/to/OBS.app] [--tests] [--debug]
#
# With no --obs-<arch> the plugin is built for this machine's architecture
# against --obs (or the OBS.app found in the usual places). Give both
# --obs-arm64 and --obs-x86_64 for a universal plugin: each architecture is
# linked against the OBS build of that architecture.
#
# The bundle is written to dist/gamecap.plugin; the uploader is included
# when ../uploader/dist/gamecap-uploader exists (scripts/build-uploader.sh).
set -euo pipefail
. "$(dirname "${BASH_SOURCE[0]}")/mac-common.sh"

obs="" obs_arm64="" obs_x86_64="" tests=0 debug=0
while [ $# -gt 0 ]; do
	case "$1" in
	--obs) obs="$2"; shift 2 ;;
	--obs-arm64) obs_arm64="$2"; shift 2 ;;
	--obs-x86_64) obs_x86_64="$2"; shift 2 ;;
	--tests) tests=1; shift ;;
	--debug) debug=1; shift ;;
	*) echo "unknown argument: $1" >&2; exit 2 ;;
	esac
done

host_arch="$(uname -m)"
if [ -z "$obs_arm64" ] && [ -z "$obs_x86_64" ]; then
	obs="$(resolve_obs_app "$obs")"
	if [ "$host_arch" = arm64 ]; then obs_arm64="$obs"; else obs_x86_64="$obs"; fi
fi
host_obs="$obs_arm64"
[ "$host_arch" = arm64 ] && [ -n "$obs_arm64" ] || host_obs="${obs_x86_64:-$obs_arm64}"

"$plugin_dir/scripts/setup-sdk.sh" --obs "$host_obs"
sdk="$plugin_dir/.deps/obs-sdk-mac"
src="$plugin_dir/src"
dist="$plugin_dir/dist"
obj="${TMPDIR:-/tmp}/gamecap-build"
rm -rf "$obj"
mkdir -p "$obj" "$dist"

# Run wherever the OBS being built against runs.
min_macos="$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "$host_obs/Contents/Info.plist")"
common=(-std=c++17 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fvisibility=hidden -fobjc-arc
	"-mmacosx-version-min=$min_macos" "-I$sdk/include" -g)
if [ "$debug" = 1 ]; then common+=(-O0); else common+=(-O2 -DNDEBUG); fi
sources=("$src"/core/*.cpp "$src"/obs/*.cpp "$src"/mac/*.mm)
# ScreenCaptureKit appeared in macOS 12.3, later than the oldest OBS needs.
frameworks=(-framework AppKit -framework ApplicationServices -framework CoreFoundation -framework IOKit
	-weak_framework ScreenCaptureKit)

# build_plugin <arch> <OBS.app> <output>
build_plugin() {
	local arch="$1" app="$2" out="$3" fw="$2/Contents/Frameworks"
	echo "Building the plugin for $arch against $app"
	clang++ -arch "$arch" "${common[@]}" -bundle "${sources[@]}" \
		-F"$fw" -framework libobs "$fw/obs-frontend-api.dylib" "${frameworks[@]}" -o "$out"
}

slices=()
if [ -n "$obs_arm64" ]; then
	build_plugin arm64 "$obs_arm64" "$obj/gamecap-arm64"
	slices+=("$obj/gamecap-arm64")
fi
if [ -n "$obs_x86_64" ]; then
	build_plugin x86_64 "$obs_x86_64" "$obj/gamecap-x86_64"
	slices+=("$obj/gamecap-x86_64")
fi

bundle="$dist/gamecap.plugin"
rm -rf "$bundle"
mkdir -p "$bundle/Contents/MacOS" "$bundle/Contents/Resources"
lipo -create "${slices[@]}" -output "$bundle/Contents/MacOS/gamecap"
cp -R "$plugin_dir/data/." "$bundle/Contents/Resources/"
version="$(gamecap_version)"
cat >"$bundle/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleName</key><string>gamecap</string>
	<key>CFBundleIdentifier</key><string>io.github.sii-avalanche.gamecap</string>
	<key>CFBundleExecutable</key><string>gamecap</string>
	<key>CFBundlePackageType</key><string>BNDL</string>
	<key>CFBundleVersion</key><string>$version</string>
	<key>CFBundleShortVersionString</key><string>$version</string>
	<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
	<key>LSMinimumSystemVersion</key><string>$min_macos</string>
</dict>
</plist>
PLIST

uploader="$plugin_dir/../uploader/dist/gamecap-uploader"
if [ -x "$uploader" ]; then
	cp "$uploader" "$bundle/Contents/MacOS/gamecap-uploader"
	codesign --force --sign - "$bundle/Contents/MacOS/gamecap-uploader"
else
	echo "note: $uploader not built; the plugin will only store sessions locally"
fi
# An ad-hoc signature: Apple silicon refuses to load unsigned code.
codesign --force --sign - "$bundle"
echo "Built $bundle ($(lipo -archs "$bundle/Contents/MacOS/gamecap"))"

if [ "$tests" = 1 ]; then
	tests_dir="$plugin_dir/tests"
	clang++ -std=c++17 -O1 -g -Wall -Wextra "$tests_dir/core_tests.cpp" "$src"/core/*.cpp -o "$dist/core_tests"
	fw="$host_obs/Contents/Frameworks"
	clang++ -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-parameter "-mmacosx-version-min=$min_macos" \
		"-I$sdk/include" "$tests_dir/obs_harness.cpp" -F"$fw" -framework libobs \
		-Wl,-rpath,@executable_path/../Frameworks -o "$dist/obs_harness"
	clang++ -std=c++17 -O1 -g -Wall -Wextra -fobjc-arc "-mmacosx-version-min=$min_macos" \
		"$tests_dir/input_probe_mac.mm" "$src"/mac/input_capture.mm "$src"/core/mac_keymap.cpp \
		-framework AppKit -framework ApplicationServices -framework CoreFoundation -framework IOKit \
		-o "$dist/input_probe"
	echo "Built tests"
fi
