#!/usr/bin/env bash
set -euo pipefail

upstream_tag=$(gh api repos/huladabang/luci-theme-maofan/releases/latest --jq '.tag_name')
[[ "$upstream_tag" =~ ^v([0-9]+\.[0-9]+\.[0-9]+)$ ]]
package_version="${BASH_REMATCH[1]}-r2"
source_ref="refs/tags/$upstream_tag"
firmware_version=$(gh api --paginate 'repos/immortalwrt/immortalwrt/tags?per_page=100' --jq '.[].name' |
    sed -nE 's/^v([0-9]+\.[0-9]+\.[0-9]+)$/\1/p' | sort -V | tail -1)
[[ "$firmware_version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]
release="v$package_version-immortalwrt-$firmware_version-x86-64"
package="luci-maofan-bundle-$package_version.apk"
key="openwrt-apk-20261207.pub.pem"
if gh api "repos/$GITHUB_REPOSITORY/releases/tags/$release" > "$RUNNER_TEMP/existing-release.json" 2> "$RUNNER_TEMP/release-status"; then
    jq -e --arg apk "$package" --arg key "$key" '
        (.draft or ((.prerelease | not) and ([.assets[].name] | sort) == (["SHA256SUMS", $apk, $key] | sort)))
    ' "$RUNNER_TEMP/existing-release.json" >/dev/null
    if [[ ${VERIFY_BUILD:-false} != true ]] && jq -e '.draft == false' "$RUNNER_TEMP/existing-release.json" >/dev/null; then
        echo "Release $release already published"
        exit 0
    fi
elif ! grep -Fq '(HTTP 404)' "$RUNNER_TEMP/release-status"; then
    cat "$RUNNER_TEMP/release-status" >&2
    exit 1
fi
printf 'tag=%s\nversion=%s\nfirmware=%s\nrelease=%s\npackage=%s\nkey=%s\nsource_ref=%s\n' \
    "$upstream_tag" "$package_version" "$firmware_version" "$release" "$package" "$key" \
    "$source_ref" >> "$GITHUB_OUTPUT"
