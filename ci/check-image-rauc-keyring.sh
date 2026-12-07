#!/bin/sh
# 镜像内容自查的 keyring 半边:rootfs 里必须有 /etc/rauc/keyring.pem
# (普通文件、0644、与仓内证书字节相同),system.conf 必须单独有 [keyring] 和
# path=/etc/rauc/keyring.pem。
#
# 支持两种输入:
#   - *.ext4 (主路径):走 debugfs 直接读取,毫秒级,无需生成/解压 rootfs.tar.gz。
#   - *.tar.gz / *.tgz / *.tar (兼容路径):单次枚举 tar。
set -eu

if [ "$#" -ne 2 ] || [ -z "${1:-}" ] || [ -z "${2:-}" ]; then
	echo "usage: $0 <rootfs.ext4|rootfs.tar.gz> <expected-keyring.pem>" >&2
	exit 2
fi

image=$1
expected=$2
fail=0

[ -f "$image" ] || { echo "::error::找不到 rootfs 镜像 $image"; exit 1; }
[ -f "$expected" ] || { echo "::error::找不到预期证书 $expected"; exit 1; }

check_conf_content() {
	conf_file=$1
	if ! grep -qx '\[keyring\]' "$conf_file"; then
		echo "::error::system.conf 没有单独一行 [keyring] —— RAUC 1.15 会报 No keyring file or directory provided"
		fail=1
	fi
	if ! grep -qx 'path=/etc/rauc/keyring.pem' "$conf_file"; then
		echo "::error::system.conf 的 [keyring] 没有指向 /etc/rauc/keyring.pem"
		fail=1
	fi
}

check_ext4() {
	if ! command -v debugfs >/dev/null 2>&1; then
		echo "::error::缺少 debugfs(e2fsprogs),无法检查 $image"
		exit 1
	fi
	got=$(mktemp)
	conf=$(mktemp)
	trap 'rm -f "$got" "$conf"' EXIT

	st=$(debugfs -R "stat /etc/rauc/keyring.pem" "$image" 2>/dev/null || true)
	if ! printf '%s\n' "$st" | grep -q '^Inode:'; then
		echo "::error::rootfs 里没有 /etc/rauc/keyring.pem"
		fail=1
	else
		ftype=$(printf '%s\n' "$st" | awk '/Type:/ {for (i=1;i<=NF;i++) if ($i=="Type:") {print $(i+1); exit}}')
		mode=$(printf '%s\n' "$st" | awk '/Mode:/ {for (i=1;i<=NF;i++) if ($i=="Mode:") {print $(i+1); exit}}')
		if [ "${ftype:-}" != "regular" ]; then
			echo "::error::/etc/rauc/keyring.pem 不是普通文件(实为 ${ftype:-未知})"
			fail=1
		fi
		if [ "${mode:-}" != "0644" ]; then
			echo "::error::/etc/rauc/keyring.pem 权限不是 0644(实为 ${mode:-未知})"
			fail=1
		fi
		debugfs -R "cat /etc/rauc/keyring.pem" "$image" > "$got" 2>/dev/null
		if ! cmp -s "$got" "$expected"; then
			echo "::error::rootfs 的 /etc/rauc/keyring.pem 与仓内证书不一致"
			fail=1
		fi
	fi

	conf_st=$(debugfs -R "stat /etc/rauc/system.conf" "$image" 2>/dev/null || true)
	if ! printf '%s\n' "$conf_st" | grep -q '^Inode:'; then
		echo "::error::rootfs 里没有 rauc/system.conf,无法确认 keyring 配置"
		fail=1
	else
		debugfs -R "cat /etc/rauc/system.conf" "$image" > "$conf" 2>/dev/null
		check_conf_content "$conf"
	fi
}

check_tar() {
	list=$(mktemp)
	verbose=$(mktemp)
	got=$(mktemp)
	conf=$(mktemp)
	trap 'rm -f "$list" "$verbose" "$got" "$conf"' EXIT

	tar tzf "$image" > "$list"
	tar tzvf "$image" > "$verbose"

	member=$(grep 'rauc/keyring.pem$' "$list" | head -1 || true)
	if [ -z "$member" ]; then
		echo "::error::rootfs 里没有 /etc/rauc/keyring.pem"
		fail=1
	else
		mode=$(grep 'rauc/keyring.pem$' "$verbose" | awk '{print $1; exit}')
		case ${mode:-} in
			-rw-r--r--|-rw-r--r--.|-rw-r--r--+) ;;
			*)
				echo "::error::/etc/rauc/keyring.pem 权限不是 0644(实为 ${mode:-未知})"
				fail=1
				;;
		esac
		tar xzOf "$image" "$member" > "$got"
		if ! cmp -s "$got" "$expected"; then
			echo "::error::rootfs 的 /etc/rauc/keyring.pem 与仓内证书不一致"
			fail=1
		fi
	fi

	conf_member=$(grep 'rauc/system.conf$' "$list" | head -1 || true)
	if [ -z "$conf_member" ]; then
		echo "::error::rootfs 里没有 rauc/system.conf,无法确认 keyring 配置"
		fail=1
	else
		tar xzOf "$image" "$conf_member" > "$conf"
		check_conf_content "$conf"
	fi
}

case "$image" in
	*.tar.gz|*.tgz|*.tar) check_tar ;;
	*) check_ext4 ;;
esac

exit "$fail"
