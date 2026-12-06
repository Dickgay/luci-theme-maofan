#!/usr/bin/env bash
set -euo pipefail

version=${1:?Expected an ImmortalWrt release version}
shift
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]
url="https://downloads.immortalwrt.org/releases/$version/targets/x86/64"
fetch() { curl -fsSL --retry 3 --retry-all-errors --connect-timeout 15 --max-time 300 "$@"; }
if [[ ! -f sha256sums ]]; then
    fetch "$url/sha256sums" -o sha256sums
fi
for kind in "$@"; do
    case "$kind" in
        sdk) pattern="^immortalwrt-sdk-${version//./\\.}-x86-64_gcc-[a-zA-Z0-9._-]+_musl\\.Linux-x86_64\\.tar\\.zst$" ;;
        imagebuilder) pattern="^immortalwrt-imagebuilder-${version//./\\.}-x86-64\\.Linux-x86_64\\.tar\\.zst$" ;;
        *) exit 1 ;;
    esac
    mapfile -t entries < <(awk -v pattern="$pattern" '$2 ~ /^\*/ {sub(/^\*/, "", $2); if ($2 ~ pattern && length($1) == 64 && $1 ~ /^[[:xdigit:]]+$/) print $1, $2}' sha256sums)
    test "${#entries[@]}" -eq 1
    read -r hash archive <<< "${entries[0]}"
    fetch "$url/$archive" -o "$archive"
    printf '%s  %s\n' "$hash" "$archive" | sha256sum -c - >&2
    tar --zstd -xf "$archive"
    printf '%s=%s\n' "$kind" "${archive%.tar.zst}"
done
