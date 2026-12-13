#!/usr/bin/env bash
set -euo pipefail

deb="${1:?Expected the path to an OBS plugin .deb}"
plugin="$(dpkg-deb -f "$deb" Package)"
architecture="$(dpkg-deb -f "$deb" Architecture)"
multiarch="$(dpkg-architecture -a "$architecture" -qDEB_HOST_MULTIARCH)"

work_dir="$(mktemp -d)"
trap 'rm -rf -- "$work_dir"' EXIT

dpkg-deb -x "$deb" "$work_dir/deb"

# OBS 32 and 33 both discover this layout under the user's OBS config directory.
plugin_dir="$work_dir/plugins/$plugin"
install -Dm755 "$work_dir/deb/usr/lib/$multiarch/obs-plugins/$plugin.so" \
  "$plugin_dir/bin/64bit/$plugin.so"
cp -a "$work_dir/deb/usr/share/obs/obs-plugins/$plugin" "$plugin_dir/data"

tar -cJf "${deb%.deb}-user.tar.xz" -C "$work_dir/plugins" "$plugin"
