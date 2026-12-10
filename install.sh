#!/bin/sh
set -eu

repo="sii-avalanche/gamecap"
default_base_url="http://117.135.59.65:10325"
plugin_root="$HOME/Library/Application Support/obs-studio/plugins"
config_file="$HOME/Library/Application Support/obs-studio/plugin_config/gamecap/config.json"
version="latest"
base_url=""
token=""
contributor=""
has_base_url=0
has_token=0
has_contributor=0
uninstall=0

usage() {
	cat <<'EOF'
Usage: install.sh [options]

Options:
  --base-url URL        Configure server_url in Gamecap config.json (default: http://117.135.59.65:10325 if unset; alias: --server-url)
  --token TOKEN         Configure contributor token in Gamecap config.json
  --contributor NAME    Configure contributor nickname in Gamecap config.json (alias: --nickname)
  --version TAG         Install a specific release tag (default: latest)
  --plugin-root DIR     Override OBS plugins directory (default: ~/Library/Application Support/obs-studio/plugins)
  --uninstall           Remove the installed gamecap.plugin (keeps settings and recorded sessions)
  -h, --help            Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
	case "$1" in
	--base-url|--server-url)
		[ "$#" -ge 2 ] || { echo "error: $1 requires a value" >&2; exit 2; }
		base_url="$2"
		has_base_url=1
		shift 2
		;;
	--base-url=*|--server-url=*)
		base_url="${1#*=}"
		has_base_url=1
		shift
		;;
	--token)
		[ "$#" -ge 2 ] || { echo "error: --token requires a value" >&2; exit 2; }
		token="$2"
		has_token=1
		shift 2
		;;
	--token=*)
		token="${1#*=}"
		has_token=1
		shift
		;;
	--contributor|--nickname)
		[ "$#" -ge 2 ] || { echo "error: $1 requires a value" >&2; exit 2; }
		contributor="$2"
		has_contributor=1
		shift 2
		;;
	--contributor=*|--nickname=*)
		contributor="${1#*=}"
		has_contributor=1
		shift
		;;
	--version)
		[ "$#" -ge 2 ] || { echo "error: --version requires a value" >&2; exit 2; }
		version="$2"
		shift 2
		;;
	--version=*)
		version="${1#*=}"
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
	--uninstall)
		uninstall=1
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

if [ "$(uname -s)" != "Darwin" ]; then
	echo "error: install.sh is for macOS only; on Windows, use install.ps1." >&2
	exit 1
fi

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

if [ "$has_base_url" -eq 1 ]; then
	base_url="$(/usr/bin/perl -e '
		use strict;
		use warnings;
		my $raw = $ARGV[0];
		my $u = $raw;
		$u =~ s/^\s+|\s+$//g;
		if ($u ne "") {
			if ($u !~ m{^[a-zA-Z][a-zA-Z0-9+.-]*://}) {
				warn "warning: --base-url '\''$u'\'' had no scheme; prepending http://\n";
				$u = "http://$u";
			}
			if ($u =~ /\s/ || $u !~ m{^https?://(?:\[[0-9a-fA-F:]+\]|[^/\s:]+)(?::\d+)?(?:/.*)?$}i) {
				die "error: invalid --base-url '\''$raw'\''. Expected format: http://host:port\n";
			}
			$u =~ s{/+$}{};
		}
		print $u;
	' "$base_url")"
fi

if [ "$version" = "latest" ] || [ -z "$version" ]; then
	latest_url="$(curl -fsSI -L -o /dev/null -w '%{url_effective}' "https://github.com/$repo/releases/latest")"
	case "$latest_url" in
	*/releases/tag/*)
		tag="${latest_url##*/releases/tag/}"
		tag="${tag%%\?*}"
		tag="${tag%%#*}"
		tag="${tag%/}"
		;;
	*)
		echo "error: failed to resolve latest release tag from $latest_url" >&2
		exit 1
		;;
	esac
else
	case "$version" in
	v*) tag="$version" ;;
	*) tag="v$version" ;;
	esac
fi

ver="${tag#v}"

installed_ver=""
if [ -f "$dest/Contents/Info.plist" ] && [ -x /usr/libexec/PlistBuddy ]; then
	installed_ver="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$dest/Contents/Info.plist" 2>/dev/null || true)"
fi

if [ -n "$installed_ver" ]; then
	if [ "$installed_ver" = "$ver" ]; then
		echo "Reinstalling Gamecap $tag..."
	else
		echo "Updating Gamecap v$installed_ver -> $tag..."
	fi
elif [ -e "$dest" ]; then
	echo "Updating Gamecap to $tag..."
else
	echo "Installing Gamecap $tag..."
fi

asset="gamecap-${ver}-macos-universal.zip"
download_url="https://github.com/$repo/releases/download/$tag/$asset"

work_dir="$(mktemp -d)"
tmp_dest=""
cleanup() {
	rm -rf "$work_dir"
	if [ -n "$tmp_dest" ]; then
		rm -rf "$tmp_dest"
	fi
}
trap cleanup EXIT

zip_path="$work_dir/$asset"
extract_dir="$work_dir/extract"
mkdir -p "$extract_dir"

echo "Downloading $download_url..."
curl -fSL "$download_url" -o "$zip_path"
ditto -x -k "$zip_path" "$extract_dir"

src_bundle="$extract_dir/gamecap.plugin"
if [ ! -d "$src_bundle" ] || [ ! -f "$src_bundle/Contents/MacOS/gamecap" ]; then
	echo "error: downloaded archive does not contain gamecap.plugin" >&2
	exit 1
fi

mkdir -p "$plugin_root"
tmp_dest="$dest.tmp.$$"
rm -rf "$tmp_dest"
cp -R "$src_bundle" "$tmp_dest"
chmod +x "$tmp_dest/Contents/MacOS/gamecap"
if [ -f "$tmp_dest/Contents/MacOS/gamecap-uploader" ]; then
	chmod +x "$tmp_dest/Contents/MacOS/gamecap-uploader"
fi
xattr -dr com.apple.quarantine "$tmp_dest" 2>/dev/null || true

rm -rf "$dest"
mv "$tmp_dest" "$dest"
tmp_dest=""

echo "Installed Gamecap $tag to $dest"

mkdir -p "$(dirname "$config_file")"
/usr/bin/perl -MEncode=decode -MJSON::PP -e '
	use strict;
	use warnings;
	binmode STDOUT, ":encoding(UTF-8)";
	my ($cfg_path, $default_url, $has_url, $url, $has_tok, $tok, $has_nick, $nick) = @ARGV;
	my $json = JSON::PP->new->utf8->pretty->canonical;
	my $data = {};
	if (-f $cfg_path) {
		open my $fh, "<:raw", $cfg_path or die "failed to read $cfg_path: $!\n";
		local $/;
		my $raw = <$fh>;
		close $fh;
		if (defined $raw) {
			$raw =~ s/^\xEF\xBB\xBF//;
			if ($raw =~ /\S/) {
				my $parsed = $json->decode($raw);
				die "error: $cfg_path does not contain a JSON object\n" unless ref($parsed) eq "HASH";
				$data = $parsed;
			}
		}
	}
	my $changed = 0;
	if ($has_url) {
		my $u = decode("UTF-8", $url);
		$data->{server_url} = $u;
		$changed = 1;
		print "Configured server_url = $u in $cfg_path\n";
	} elsif (!defined($data->{server_url}) || $data->{server_url} !~ /\S/) {
		my $u = decode("UTF-8", $default_url);
		$data->{server_url} = $u;
		$changed = 1;
		print "Configured server_url = $u in $cfg_path\n";
	}
	if ($has_tok) {
		my $t = decode("UTF-8", $tok);
		$t =~ s/^\s+|\s+$//g;
		$data->{token} = $t;
		$changed = 1;
		print "Configured token in $cfg_path\n";
	}
	if ($has_nick) {
		my $n = decode("UTF-8", $nick);
		$n =~ s/^\s+|\s+$//g;
		$data->{nickname} = $n;
		$changed = 1;
		print "Configured nickname = $n in $cfg_path\n";
	}
	if ($changed) {
		my $tmp = "$cfg_path.tmp.$$";
		open my $out, ">:raw", $tmp or die "failed to write $tmp: $!\n";
		print {$out} $json->encode($data);
		close $out or die "failed to close $tmp: $!\n";
		rename $tmp, $cfg_path or die "failed to replace $cfg_path: $!\n";
	}
' "$config_file" "$default_base_url" "$has_base_url" "$base_url" "$has_token" "$token" "$has_contributor" "$contributor"

echo ""
echo "Installation complete."
echo "Next steps:"
echo "  1. Start OBS Studio and confirm Tools -> Gamecap Settings... appears."
echo "  2. Enable OBS under System Settings -> Privacy & Security -> Input Monitoring, then restart OBS."
echo "  3. Launch your game, open Tools -> Gamecap Settings..., select the game, and verify your upload settings."
