#!/bin/sh
# Native APK updater for the ImmortalWrt MaoFan bundle.
set -u
umask 077

PROXY='https://gh-proxy.com/'
API='https://api.github.com/repos/Dickgay/luci-theme-maofan/releases?per_page=100'
PACKAGE='luci-maofan-bundle'
LOCK='/tmp/maofan-upgrade.lock'
STATE='/tmp/maofan-upgrade.json'
LOG='/tmp/maofan-upgrade.log'
WORK=''
TARGET="${2:-}"

json_error() {
	# Callers supply fixed strings without quotes or control characters.
	printf '{"ok":false,"error":"%s"}\n' "$1"
}

state() {
	printf '{"state":"%s","percent":%s,"version":"%s","message":"%s","pid":%s}\n' \
		"$1" "$2" "$TARGET" "$3" "$$" > "$WORK/state" && mv -f "$WORK/state" "$STATE"
}

fail() {
	state error 0 "$1"
	exit 1
}

installed_version() {
	awk -v package="$PACKAGE" '
		BEGIN { RS = ""; FS = "\n" }
		{
			name = ""; version = ""
			for (i = 1; i <= NF; i++) {
				if ($i ~ /^P:/) name = substr($i, 3)
				if ($i ~ /^V:/) version = substr($i, 3)
			}
			if (name == package) print version
		}
	' /lib/apk/db/installed
}

read_release() {
	sed -n "s/^$1='\([^']*\)'$/\1/p" /etc/openwrt_release
}

fetch() {
	curl -q --fail --silent --show-error --location --proto '=https' --proto-redir '=https' \
		--header 'Cache-Control: no-cache' --connect-timeout 4 --max-time "$1" \
		--max-filesize "$2" --output "$3" "$4"
}

check() {
	if [ "$(read_release DISTRIB_ID)" != 'ImmortalWrt' ] ||
	   [ "$(read_release DISTRIB_TARGET)" != 'x86/64' ] ||
	   [ "$(read_release DISTRIB_ARCH)" != 'x86_64' ]; then
		json_error '当前系统或架构不受此 APK 更新渠道支持'
		return
	fi
	firmware=$(read_release DISTRIB_RELEASE)
	current=$(installed_version)
	for prefix in "$PROXY" ''; do
		if fetch 7 4194304 "$WORK/releases.json" "$prefix$API" &&
		   ucode /usr/share/maofan/apk-release.uc "$WORK/releases.json" "$firmware" "$current" "$TARGET"; then
			return
		fi
	done
	json_error '无法获取有效的更新信息，请检查路由器的外网连接和当前系统版本'
}

field() { jsonfilter -i "$WORK/check.json" -e "@$1"; }
verify_sha() { printf '%s  %s\n' "$1" "$2" | sha256sum -c -; }
download() {
	for prefix in "$PROXY" ''; do
		if fetch "$1" "$2" "$3" "$prefix$4" && verify_sha "$5" "$3"; then
			return 0
		fi
	done
	return 1
}

case "${1:-}" in
	check)
		TARGET=''
		WORK=$(mktemp -d /tmp/maofan-check.XXXXXX) || { json_error '无法创建更新检查目录'; exit 0; }
		trap 'rm -rf "$WORK"' EXIT
		check
		exit 0
		;;
	install)
		printf '%s\n' "$TARGET" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+-r[0-9]+$' || exit 2
		;;
	*) exit 2 ;;
esac

if ! mkdir "$LOCK" 2>/dev/null; then
	old_pid=$(cat "$LOCK/pid" 2>/dev/null) || exit 0
	case "$old_pid" in ''|*[!0-9]*) exit 1 ;; esac
	kill -0 "$old_pid" 2>/dev/null && exit 0
	rm -f "$LOCK/pid" && rmdir "$LOCK" && mkdir "$LOCK" || exit 0
fi
printf '%s\n' "$$" > "$LOCK/pid"
trap 'if [ -n "$WORK" ]; then rm -rf "$WORK"; fi; rm -f "$LOCK/pid"; rmdir "$LOCK"' EXIT
trap 'exit 1' HUP INT TERM
WORK=$(mktemp -d /tmp/maofan-upgrade.XXXXXX) || exit 1
rm -f "$LOG"
exec > "$LOG" 2>&1

state running 10 '正在检查 GitHub Release 和设备版本…'
check > "$WORK/check.json"
[ "$(field .ok)" = true ] || fail "$(field .error)"
[ "$(field .available)" = true ] || fail '目标版本不适用，或设备已安装此版本或更高版本'

state running 30 '正在下载签名 APK 和校验文件…'
url=$(field .update.download_url)
apk_file=$(field .update.apk)
cd "$WORK" || fail '无法进入更新目录'
download 30 8388608 "$apk_file" "$url/$apk_file" "$(field .update.apk_digest)" &&
download 15 4096 SHA256SUMS "$url/SHA256SUMS" "$(field .update.sums_digest)" ||
	fail '下载失败或 SHA-256 校验失败，请查看下方日志'

state running 60 '正在验证 APK 签名…'
published_sha=$(awk -v name="$apk_file" '
	NF == 2 { file = $2; sub(/^\*/, "", file); sub(/^\.\//, "", file); if (file == name) print $1 }
' SHA256SUMS)
[ "$published_sha" = "$(field .update.apk_digest)" ] || fail '发布页的 APK 校验值不一致'
mkdir "$WORK/keys" && cp /usr/share/maofan/maofan-apk.pub.pem "$WORK/keys/" || fail '无法读取本项目的签名公钥'
apk --network=no --repositories-file /dev/null --keys-dir "$WORK/keys" verify "./$apk_file" || fail 'APK 与本项目的发布公钥不匹配'
apk --network=no --repositories-file /dev/null verify "./$apk_file" || fail '请在 LuCI 导入此项目的发布公钥后重试'

state running 80 '正在使用 APK 包管理器安装新版…'
apk --network=no --repositories-file /dev/null add "./$apk_file" || fail 'APK 安装失败，请查看下方日志'
[ "$(installed_version)" = "$TARGET" ] || fail '未能确认设备已安装目标版本'
state done 100 '升级完成，即将刷新页面'
