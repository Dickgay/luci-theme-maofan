#!/usr/bin/env bash
set -euo pipefail

project=$(cd -- "$(dirname -- "$0")/../.." && pwd)
sdk=${1:?Usage: stage-bundle.sh SDK_DIRECTORY UPSTREAM_SOURCE VERSION}
source_tree=${2:?Usage: stage-bundle.sh SDK_DIRECTORY UPSTREAM_SOURCE VERSION}
version=${3:?Missing MaoFan version}
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+-r[0-9]+$ ]]
destination="$sdk/package/luci-maofan-bundle"
packages="$source_tree/packages"

mkdir "$destination"
mkdir -p "$destination/files/www" "$destination/files/usr/share/ucode/luci/template" "$destination/src"
cp "$project/packaging/immortalwrt/luci-maofan-bundle/Makefile" "$source_tree/LICENSE" "$destination/"
python3 - "$destination/Makefile" "${version%-r*}" "${version##*-r}" <<'PYMAKE'
from pathlib import Path
import re
import sys
p = Path(sys.argv[1])
text = p.read_text()
for field, value in zip(('VERSION', 'RELEASE'), sys.argv[2:]):
    text, count = re.subn(r'^PKG_' + field + r':=.*$', f'PKG_{field}:={value}', text, flags=re.M)
    if count != 1:
        raise SystemExit(f'Unexpected package {field} definition')
p.write_text(text)
PYMAKE
cp -a "$packages/maofan-data/root/." "$packages/luci-app-maofan/root/." \
    "$packages/luci-theme-maofan/root/." "$destination/files/"
cp -a "$packages/luci-app-maofan/htdocs/." "$packages/luci-theme-maofan/htdocs/." "$destination/files/www/"
cp -a "$packages/luci-theme-maofan/ucode/template/." "$destination/files/usr/share/ucode/luci/template/"
cp "$packages/maofan-stun/src/maofan-stun.c" "$destination/src/"
chmod 0755 "$destination/files/etc/init.d/maofan-collector"
cp -a "$project/packaging/immortalwrt/overlay/." "$destination/files/"
python3 "$project/packaging/immortalwrt/patch-updater.py" "$destination/files" "$version"
install -m644 "$project/packaging/immortalwrt/maofan-apk.pub.pem" "$destination/files/usr/share/maofan/maofan-apk.pub.pem"
