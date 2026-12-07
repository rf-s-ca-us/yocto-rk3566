#!/bin/sh
# 基于 debugfs 直接检查 rootfs.ext4 的运行时与 OTA 关键文件断言。
# 取代原来在 build.yml 里对 rootfs.tar.gz 反复执行 20+ 次 gunzip 的逻辑(从 ~217s 降到 <2s)。
# keyring.pem 字节与权限由 ci/check-image-rauc-keyring.sh 独立校验。
#
# 用法:
#   OTA_VERSION=<ver> ci/check-image-rootfs.sh <rootfs.ext4>
set -eu

if [ "$#" -ne 1 ] || [ -z "${1:-}" ]; then
	echo "usage: $0 <rootfs.ext4>" >&2
	exit 2
fi

image=$1

[ -f "$image" ] || { echo "::error::找不到 rootfs.ext4: $image"; exit 1; }
command -v debugfs >/dev/null 2>&1 || { echo "::error::缺少 debugfs(e2fsprogs)"; exit 1; }

fail=0

ext4_stat() {
	debugfs -R "stat $1" "$image" 2>/dev/null || true
}

ext4_exists() {
	ext4_stat "$1" | grep -q '^Inode:'
}

ext4_cat() {
	debugfs -R "cat $1" "$image" 2>/dev/null
}

ext4_symlink_target() {
	st=$(ext4_stat "$1")
	printf '%s\n' "$st" | grep -q 'Type:[[:space:]]*symlink' || return 1
	# 短目标(≤60 字节)在 stat 里直接标 Fast link dest: "..."
	fast=$(printf '%s\n' "$st" | sed -n 's/^Fast link dest: "\(.*\)"$/\1/p' | head -1)
	if [ -n "$fast" ]; then
		printf '%s\n' "$fast"
		return 0
	fi
	# 长目标存在块里,用 cat 读取
	ext4_cat "$1"
}

# 1. system.conf 槽位、组名与 data-directory 断言
if ext4_exists /etc/rauc/system.conf; then
	conf_content=$(ext4_cat /etc/rauc/system.conf)
	for line_re in \
		'compatible=lubancat-rk3566-v2' \
		'bootloader=uboot' \
		'data-directory=/var/lib/containers/ota/rauc-data' \
		'device=/dev/mmcblk0p2' \
		'device=/dev/mmcblk0p3' \
		'device=/dev/mmcblk0p4' \
		'device=/dev/mmcblk0p5' \
		'parent=rootfs\.0' \
		'parent=rootfs\.1' \
		'bootname=A' \
		'bootname=B'
	do
		if ! printf '%s\n' "$conf_content" | grep -q "$line_re"; then
			echo "::error::system.conf 缺 $line_re —— 槽位映射或差分哈希缓存配置脱钩"
			fail=1
		fi
	done
	if ! printf '%s\n' "$conf_content" | grep -qx '\[system\]'; then
		echo "::error::system.conf 没有单独一行 [system] —— RAUC 1.15 不认别的组名"
		fail=1
	fi
	if printf '%s\n' "$conf_content" | grep -qx '\[update\]'; then
		echo "::error::system.conf 含 [update] 组 —— 那是 bundle manifest 的组名"
		fail=1
	fi
else
	echo "::error::rootfs 里没有 /etc/rauc/system.conf"
	fail=1
fi

# 2. /etc/ota-version 注入链闭环
if ext4_exists /etc/ota-version; then
	if [ -z "${OTA_VERSION:-}" ]; then
		echo "::error::OTA_VERSION 环境变量为空,注入链自查无从做起"
		fail=1
	else
		v=$(ext4_cat /etc/ota-version | tr -d '\r\n')
		if [ "$v" != "$OTA_VERSION" ]; then
			echo "::error::/etc/ota-version 内容「$v」≠ 注入的 OTA_VERSION「$OTA_VERSION」——版本注入链断裂"
			fail=1
		fi
	fi
else
	echo "::error::rootfs 里没有 /etc/ota-version —— 版本比对无从做起"
	fail=1
fi

# 4. rauc-mark-good.service 必须被 mask 到 /dev/null
mask_target=$(ext4_symlink_target /etc/systemd/system/rauc-mark-good.service || true)
if [ "$mask_target" != "/dev/null" ]; then
	echo "::error::/etc/systemd/system/rauc-mark-good.service 未 mask 到 /dev/null(实为: ${mask_target:-缺失})"
	fail=1
fi

# 5. 必选持久化、OTA 与跨槽自启文件/单元
check_any_path() {
	label=$1
	shift
	for p in "$@"; do
		if ext4_exists "$p"; then
			return 0
		fi
	done
	echo "::error::rootfs 缺 $label"
	fail=1
}

for p in \
	/etc/rauc/system.conf \
	/etc/rauc/keyring.pem \
	/etc/ota-version \
	/etc/systemd/system/rauc.service.d/10-lubancat-data.conf \
	/etc/systemd/system/default.target.wants/podman-restart.service \
	/etc/systemd/system/multi-user.target.wants/vps1-reverse-ssh.service \
	/etc/systemd/system/multi-user.target.wants/mihomo.service \
	/etc/systemd/system/multi-user.target.wants/hermes-gateway.service
do
	if ! ext4_exists "$p"; then
		echo "::error::rootfs 缺 $p"
		fail=1
	fi
done

# libexec 与 systemd unit 路径兼容 /usr/libexec 与 /lib/systemd/system 或 /usr/lib/systemd/system
check_any_path "lubancat-ota/ota-update" /usr/libexec/lubancat-ota/ota-update
check_any_path "lubancat-ota/ota-selfcheck" /usr/libexec/lubancat-ota/ota-selfcheck
check_any_path "lubancat-persistent/format-data-if-empty" /usr/libexec/lubancat-persistent/format-data-if-empty
check_any_path "lubancat-persistent/mount-persistent" /usr/libexec/lubancat-persistent/mount-persistent
check_any_path "lubancat-persistent/rauc-slot-hook" /usr/libexec/lubancat-persistent/rauc-slot-hook
check_any_path "lubancat-persistent/seal-data-store" /usr/libexec/lubancat-persistent/seal-data-store

for unit in \
	lubancat-ota.service \
	lubancat-ota.timer \
	lubancat-ota-selfcheck.service \
	lubancat-format-data.service \
	lubancat-data-seal.service \
	lubancat-persistent.service \
	vps1-reverse-ssh.service \
	podman-restart.service.d/10-lubancat.conf
do
	check_any_path "$unit" \
		"/lib/systemd/system/$unit" \
		"/usr/lib/systemd/system/$unit" \
		"/etc/systemd/system/$unit"
done

# 6. /etc/fstab 必须等待空白 data 分区格式化
if ext4_exists /etc/fstab; then
	fstab_content=$(ext4_cat /etc/fstab)
	if ! printf '%s\n' "$fstab_content" | grep -q 'x-systemd.wants=lubancat-format-data.service'; then
		echo "::error::fstab 的 data 行没有等格式化服务 —— 空白分区会在 mke2fs 之前被挂"
		fail=1
	fi
else
	echo "::error::rootfs 里没有 /etc/fstab"
	fail=1
fi

# 7. 输出精简摘要(供 CI Step Summary 与日志留证)
summary() {
	echo
	echo "### OTA 与运行时关键文件 (debugfs 直查)"
	echo '```'
	echo "ota-version: $(ext4_cat /etc/ota-version 2>/dev/null | tr -d '\r\n' || echo '<缺失>')"
	echo "rauc-mark-good.service -> ${mask_target:-<未 mask>}"
	for dir in /etc/rauc /etc/containers /etc/systemd/system/rauc.service.d /etc/systemd/system/multi-user.target.wants /etc/systemd/system/default.target.wants; do
		if ext4_exists "$dir"; then
			entries=$(debugfs -R "ls -p $dir" "$image" 2>/dev/null \
				| awk -F/ 'NF >= 6 && $6 != "." && $6 != ".." && $6 != "" {printf "%s ", $6}')
			echo "$dir: ${entries:-<空>}"
		fi
	done
	echo '```'
}

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
	summary | tee -a "$GITHUB_STEP_SUMMARY"
else
	summary
fi

exit "$fail"
