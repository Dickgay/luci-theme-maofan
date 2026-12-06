#!/usr/bin/env bash
set -euo pipefail

project=$(cd -- "$(dirname -- "$0")/../.." && pwd)
sdk=${1:?Usage: stage-bundle.sh SDK_DIRECTORY}
destination="$sdk/package/luci-maofan-bundle"
packages="$project/packages"

mkdir "$destination"
mkdir -p "$destination/files/www" "$destination/files/usr/share/ucode/luci/template" "$destination/src"
cp "$project/packaging/immortalwrt/luci-maofan-bundle/Makefile" "$project/LICENSE" "$destination/"
cp -a "$packages/maofan-data/root/." "$packages/luci-app-maofan/root/." \
    "$packages/luci-theme-maofan/root/." "$destination/files/"
cp -a "$packages/luci-app-maofan/htdocs/." "$packages/luci-theme-maofan/htdocs/." "$destination/files/www/"
cp -a "$packages/luci-theme-maofan/ucode/template/." "$destination/files/usr/share/ucode/luci/template/"
cp "$packages/maofan-stun/src/maofan-stun.c" "$destination/src/"
chmod 0755 "$destination/files/etc/init.d/maofan-collector"
