# Shared by the macOS scripts; source it.

plugin_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# Prints the OBS.app to build against: the argument if given, otherwise the
# usual install locations.
resolve_obs_app() {
	local given="${1:-}" candidate
	if [ -n "$given" ]; then
		[ -d "$given/Contents/Frameworks/libobs.framework" ] || {
			echo "not an OBS.app: $given" >&2
			return 1
		}
		# Absolute: the scripts link against it and point symlinks at it.
		(cd "$given" && pwd)
		return 0
	fi
	for candidate in \
		"/Applications/OBS.app" \
		"$HOME/Applications/OBS.app" \
		"$HOME/Library/Application Support/Steam/steamapps/common/OBS Studio/$(uname -m)/OBS.app"; do
		if [ -d "$candidate/Contents/Frameworks/libobs.framework" ]; then
			echo "$candidate"
			return 0
		fi
	done
	echo "OBS.app not found; pass its path with --obs" >&2
	return 1
}

obs_app_version() {
	/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$1/Contents/Info.plist"
}

gamecap_version() {
	sed -n 's/.*GAMECAP_VERSION "\(.*\)".*/\1/p' "$plugin_dir/src/obs/version.h"
}
