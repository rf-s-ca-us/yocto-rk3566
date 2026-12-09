#!/bin/sh
# 不跑 Yocto。只验证:文档路径分类,以及内核配置自查在
# workdir / ipk / sstate 三种落点上的成败。
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
fail=0

expect() {
	name=$1
	want=$2
	shift 2
	set +e
	"$@" >/tmp/ci-guard.out 2>&1
	got=$?
	set -e
	if [ "$got" -eq "$want" ]; then
		printf '  ok   %s\n' "$name"
	else
		printf '  FAIL %s (exit %s, want %s)\n' "$name" "$got" "$want"
		sed 's/^/       | /' /tmp/ci-guard.out
		fail=1
	fi
}

echo "== docs-only-change"
expect "仅 docs 指针" 0 sh -c 'printf "%s\n" docs | ci/docs-only-change.sh'
expect "仅 markdown" 0 sh -c 'printf "%s\n" README.md meta-lubancat/README.md | ci/docs-only-change.sh'
expect "LICENSE 与 LICENSES" 0 sh -c 'printf "%s\n" LICENSE LICENSES/README | ci/docs-only-change.sh'
expect "docs 加配方" 1 sh -c 'printf "%s\n" docs meta-lubancat/recipes-kernel/linux/files/ota.cfg | ci/docs-only-change.sh'
expect "workflow" 1 sh -c 'printf "%s\n" .github/workflows/build.yml | ci/docs-only-change.sh'
expect "u-boot bbappend" 1 sh -c 'printf "%s\n" meta-lubancat/recipes-bsp/u-boot/u-boot-rockchip.bbappend | ci/docs-only-change.sh'
expect "OTA 脚本" 1 sh -c 'printf "%s\n" meta-lubancat/recipes-core/ota/files/ota-update | ci/docs-only-change.sh'
expect "空列表" 1 sh -c 'printf "" | ci/docs-only-change.sh'
expect "子目录 LICENSE 不算根 LICENSE*" 1 sh -c 'printf "%s\n" foo/LICENSE | ci/docs-only-change.sh'

echo "== classify-image-build (双轨分流)"
out=$(mktemp)
expect "push 纯文档" 0 env EVENT_NAME=push CHANGED_FILES="docs
README.md" GITHUB_OUTPUT="$out" ci/classify-image-build.sh
grep -q '^build_image=false$' "$out" && grep -q '^build_mode=none$' "$out" \
	|| { echo "  FAIL classify 纯文档输出不对: $(cat "$out")"; fail=1; }

: > "$out"
expect "手动触发默认走 OTA 快轨" 0 env EVENT_NAME=workflow_dispatch CHANGED_FILES=docs GITHUB_OUTPUT="$out" ci/classify-image-build.sh
grep -q '^build_image=true$' "$out" && grep -q '^build_mode=ota$' "$out" \
	|| { echo "  FAIL dispatch 默认没走 ota: $(cat "$out")"; fail=1; }

: > "$out"
expect "手动触发勾选 build_flash_image 走全量轨" 0 env EVENT_NAME=workflow_dispatch BUILD_FLASH_IMAGE=true GITHUB_OUTPUT="$out" ci/classify-image-build.sh
grep -q '^build_image=true$' "$out" && grep -q '^build_mode=full$' "$out" \
	|| { echo "  FAIL dispatch build_flash_image=true 没走 full: $(cat "$out")"; fail=1; }

: > "$out"
expect "push 仅改 OTA 脚本走 OTA 快轨" 0 env EVENT_NAME=push CHANGED_FILES="meta-lubancat/recipes-core/ota/files/ota-update" GITHUB_OUTPUT="$out" ci/classify-image-build.sh
grep -q '^build_image=true$' "$out" && grep -q '^build_mode=ota$' "$out" \
	|| { echo "  FAIL OTA 脚本改动没走 ota: $(cat "$out")"; fail=1; }

: > "$out"
expect "push 含 setup.sh 升全量轨" 0 env EVENT_NAME=push CHANGED_FILES="docs
setup.sh" GITHUB_OUTPUT="$out" ci/classify-image-build.sh
grep -q '^build_image=true$' "$out" && grep -q '^build_mode=full$' "$out" \
	|| { echo "  FAIL setup.sh 没走 full: $(cat "$out")"; fail=1; }

: > "$out"
expect "push 改内核配置升全量轨" 0 env EVENT_NAME=push CHANGED_FILES="meta-lubancat/recipes-kernel/linux/files/ota.cfg" GITHUB_OUTPUT="$out" ci/classify-image-build.sh
grep -q '^build_image=true$' "$out" && grep -q '^build_mode=full$' "$out" \
	|| { echo "  FAIL kernel 改动没走 full: $(cat "$out")"; fail=1; }

: > "$out"
expect "push 改 wks 分区表升全量轨" 0 env EVENT_NAME=push CHANGED_FILES="meta-lubancat/wic/lubancat-ab.wks.in" GITHUB_OUTPUT="$out" ci/classify-image-build.sh
grep -q '^build_image=true$' "$out" && grep -q '^build_mode=full$' "$out" \
	|| { echo "  FAIL wks 改动没走 full: $(cat "$out")"; fail=1; }

: > "$out"
expect "push 缺 before/after 保守升全量轨" 0 env EVENT_NAME=push BEFORE="" AFTER="" REPO="" GITHUB_OUTPUT="$out" ci/classify-image-build.sh
grep -q '^build_image=true$' "$out" && grep -q '^build_mode=full$' "$out" \
	|| { echo "  FAIL 缺 before/after 没保守走 full: $(cat "$out")"; fail=1; }
rm -f "$out"

echo "== check-image-rootfs (debugfs 正反用例)"
rf=$(mktemp -d)
build_rootfs_fixture() {
	dir=$1
	rm -rf "$dir"
	mkdir -p \
		"$dir/etc/rauc" \
		"$dir/etc/systemd/system/rauc.service.d" \
		"$dir/etc/systemd/system/default.target.wants" \
		"$dir/etc/systemd/system/multi-user.target.wants" \
		"$dir/lib/systemd/system/podman-restart.service.d" \
		"$dir/usr/libexec/lubancat-ota" \
		"$dir/usr/libexec/lubancat-persistent"
	cp meta-lubancat/recipes-core/ota/files/system.conf "$dir/etc/rauc/system.conf"
	cp meta-lubancat/recipes-core/ota/files/keyring.pem "$dir/etc/rauc/keyring.pem"
	cp meta-lubancat/recipes-core/ota/files/10-lubancat-data.conf "$dir/etc/systemd/system/rauc.service.d/10-lubancat-data.conf"
	printf '123-deadbeef\n' > "$dir/etc/ota-version"
	ln -s /dev/null "$dir/etc/systemd/system/rauc-mark-good.service"
	printf 'LABEL=data /var/lib/containers ext4 defaults,nofail,x-systemd.wants=lubancat-format-data.service 0 2\n' > "$dir/etc/fstab"
	for f in \
		usr/libexec/lubancat-ota/ota-update \
		usr/libexec/lubancat-ota/ota-selfcheck \
		usr/libexec/lubancat-persistent/format-data-if-empty \
		usr/libexec/lubancat-persistent/mount-persistent \
		usr/libexec/lubancat-persistent/rauc-slot-hook \
		usr/libexec/lubancat-persistent/seal-data-store \
		lib/systemd/system/lubancat-ota.service \
		lib/systemd/system/lubancat-ota.timer \
		lib/systemd/system/lubancat-ota-selfcheck.service \
		lib/systemd/system/lubancat-format-data.service \
		lib/systemd/system/lubancat-data-seal.service \
		lib/systemd/system/lubancat-persistent.service \
		lib/systemd/system/vps1-reverse-ssh.service \
		lib/systemd/system/podman-restart.service.d/10-lubancat.conf \
		etc/systemd/system/default.target.wants/podman-restart.service \
		etc/systemd/system/multi-user.target.wants/vps1-reverse-ssh.service \
		etc/systemd/system/multi-user.target.wants/mihomo.service \
		etc/systemd/system/multi-user.target.wants/hermes-gateway.service
	do
		: > "$dir/$f"
	done
}
pack_rf() {
	mke2fs -q -t ext4 -d "$1" -b 4096 "$2" 4M >/dev/null 2>&1
}
build_rootfs_fixture "$rf/ok"
pack_rf "$rf/ok" "$rf/ok.ext4"
expect "合规 rootfs.ext4 通过" 0 env OTA_VERSION=123-deadbeef ci/check-image-rootfs.sh "$rf/ok.ext4"
expect "ota-version 不一致失败" 1 env OTA_VERSION=999-bad00000 ci/check-image-rootfs.sh "$rf/ok.ext4"

build_rootfs_fixture "$rf/nodata"
grep -v '^data-directory=' "$rf/nodata/etc/rauc/system.conf" > "$rf/nodata/etc/rauc/system.conf.tmp"
mv "$rf/nodata/etc/rauc/system.conf.tmp" "$rf/nodata/etc/rauc/system.conf"
pack_rf "$rf/nodata" "$rf/nodata.ext4"
expect "system.conf 缺 data-directory 失败" 1 env OTA_VERSION=123-deadbeef ci/check-image-rootfs.sh "$rf/nodata.ext4"

build_rootfs_fixture "$rf/nomask"
rm -f "$rf/nomask/etc/systemd/system/rauc-mark-good.service"
pack_rf "$rf/nomask" "$rf/nomask.ext4"
expect "rauc-mark-good 未 mask 失败" 1 env OTA_VERSION=123-deadbeef ci/check-image-rootfs.sh "$rf/nomask.ext4"

build_rootfs_fixture "$rf/nodropin"
rm -f "$rf/nodropin/etc/systemd/system/rauc.service.d/10-lubancat-data.conf"
pack_rf "$rf/nodropin" "$rf/nodropin.ext4"
expect "缺 rauc.service drop-in 失败" 1 env OTA_VERSION=123-deadbeef ci/check-image-rootfs.sh "$rf/nodropin.ext4"
rm -rf "$rf"

echo "== kernel config"
frag_c=$ROOT/meta-lubancat/recipes-kernel/linux/files/container.cfg
frag_o=$ROOT/meta-lubancat/recipes-kernel/linux/files/ota.cfg
frag_d=$ROOT/meta-lubancat/recipes-kernel/linux/files/display.cfg
if grep -qx 'CONFIG_BLK_DEV_NBD=y' "$frag_o" && ! grep -q '^CONFIG_BLK_DEV_NBD=m' "$frag_o"; then
	echo "  ok   ota.cfg 要求 CONFIG_BLK_DEV_NBD=y(流式安装不能等模块)"
else
	echo "  FAIL ota.cfg 没有把 CONFIG_BLK_DEV_NBD 编进内核"
	fail=1
fi
good=$(mktemp)
{
	sed -n 's/^\(CONFIG_[A-Z0-9_]*\)=y.*/\1=y/p' "$frag_c" "$frag_o" "$frag_d"
	sed -n 's/^\(CONFIG_[A-Z0-9_]*\)=\([0-9][0-9]*\).*/\1=\2/p' "$frag_c" "$frag_o" "$frag_d"
} > "$good"
bad=$(mktemp)
grep -v '^CONFIG_DM_VERITY=' "$good" > "$bad"
bad_nogoodix=$(mktemp)
grep -v '^CONFIG_TOUCHSCREEN_GOODIX=' "$good" > "$bad_nogoodix"
bad_fbcon=$(mktemp)
{
	cat "$good"
	echo "CONFIG_FRAMEBUFFER_CONSOLE=y"
} > "$bad_fbcon"

fix=$(mktemp -d)
mkdir -p "$fix/build/tmp/work/linux-rockchip/6.1/linux-rockchip-6.1/linux-rk3566-standard-build"
cp "$good" "$fix/build/tmp/work/linux-rockchip/6.1/linux-rockchip-6.1/linux-rk3566-standard-build/.config"
expect "workdir 命中且项齐" 0 env WORK_ROOT="$fix" BITBAKE_CODE=0 ci/check-kernel-config.sh

cp "$bad_nogoodix" "$fix/build/tmp/work/linux-rockchip/6.1/linux-rockchip-6.1/linux-rk3566-standard-build/.config"
expect "缺 CONFIG_TOUCHSCREEN_GOODIX 失败" 1 env WORK_ROOT="$fix" BITBAKE_CODE=0 ci/check-kernel-config.sh

cp "$bad_fbcon" "$fix/build/tmp/work/linux-rockchip/6.1/linux-rockchip-6.1/linux-rk3566-standard-build/.config"
expect "含 CONFIG_FRAMEBUFFER_CONSOLE=y 失败" 1 env WORK_ROOT="$fix" BITBAKE_CODE=0 ci/check-kernel-config.sh

cp "$good" "$fix/build/tmp/work/linux-rockchip/6.1/linux-rockchip-6.1/linux-rk3566-standard-build/.config"

mkdir -p "$fix/build/sstate-cache/aa"
sstate_root=$(mktemp -d)
mkdir -p "$sstate_root/packages-split/kernel-dev/boot"
# 坏配置放进 sstate;workdir 里仍是好配置,必须优先用 workdir。
cp "$bad" "$sstate_root/packages-split/kernel-dev/boot/config-6.1.0"
tar -czf "$fix/build/sstate-cache/aa/sstate:linux-rockchip:aarch64:6.1:r0:rk3566_lubancat:abc_package.tar.gz" -C "$sstate_root" packages-split
expect "workdir 优先于坏的 sstate" 0 env WORK_ROOT="$fix" BITBAKE_CODE=0 ci/check-kernel-config.sh
rm -rf "$fix" "$sstate_root"

ipkroot=$(mktemp -d)
mkdir -p "$ipkroot/tree/boot" "$ipkroot/build/tmp/deploy/ipk/rk3566_lubancat" "$ipkroot/empty"
cp "$good" "$ipkroot/tree/boot/config-6.1.84-rockchip"
tar -C "$ipkroot/tree" -cf "$ipkroot/data.tar" .
printf '2.0\n' > "$ipkroot/debian-binary"
tar -C "$ipkroot/empty" -cf "$ipkroot/control.tar" --files-from /dev/null
ar r "$ipkroot/build/tmp/deploy/ipk/rk3566_lubancat/kernel-dev_6.1-r0_rk3566_lubancat.ipk" \
	"$ipkroot/debian-binary" "$ipkroot/control.tar" "$ipkroot/data.tar" >/dev/null
expect "仅 ipk(模拟 sstate 命中)项齐" 0 env WORK_ROOT="$ipkroot" BITBAKE_CODE=0 ci/check-kernel-config.sh
rm -rf "$ipkroot"

ss=$(mktemp -d)
mkdir -p "$ss/payload/packages-split/kernel-dev/boot" "$ss/build/sstate-cache/bb"
cp "$bad" "$ss/payload/packages-split/kernel-dev/boot/config-6.1.0"
tar -czf "$ss/build/sstate-cache/bb/sstate:linux-rockchip::6.1:r0::rk3566_lubancat:def_package.tar.gz" \
	-C "$ss/payload" packages-split
expect "仅 sstate 且缺 DM_VERITY" 1 env WORK_ROOT="$ss" BITBAKE_CODE=0 ci/check-kernel-config.sh
rm -rf "$ss"

empty=$(mktemp -d)
expect "构建成功但没有任何 .config" 1 env WORK_ROOT="$empty" BITBAKE_CODE=0 ci/check-kernel-config.sh
expect "墙钟到点且没有 .config" 0 env WORK_ROOT="$empty" BITBAKE_CODE=124 ci/check-kernel-config.sh
rm -rf "$empty"
rm -f "$good" "$bad" "$bad_nogoodix" "$bad_fbcon"

echo "== workflow 接线"
grep -q 'ci/check-kernel-config.sh' .github/workflows/build.yml
grep -q 'ci/check-image-rootfs.sh' .github/workflows/build.yml
grep -q 'ci/test-ota-update.sh' .github/workflows/build.yml
grep -q 'needs: gate' .github/workflows/build.yml
grep -q "build_image == 'true'" .github/workflows/build.yml
grep -q 'actions/cache@v4' .github/workflows/build.yml
grep -q 'adaptive=block-hash-index' .github/workflows/build.yml
grep -q -- '--mksquashfs-args="-b 64k"' .github/workflows/build.yml
grep -q 'Adaptive:\[\[:space:\]\]+block-hash-index' .github/workflows/build.yml
grep -q "paths-ignore: \['\*\*.md', 'LICENSE\*', 'LICENSES/\*\*', 'docs', 'docs/\*\*'\]" .github/workflows/build.yml
# 旧的「缓存命中就跳过」不能再出现。
if grep -q '跳过内核配置自查(输入与上轮相同)' .github/workflows/build.yml; then
	echo "  FAIL workflow 仍含跳过自查的旧分支"
	fail=1
else
	echo "  ok   已去掉缓存命中跳过"
fi

if [ "$fail" -ne 0 ]; then
	echo "FAILED"
	exit 1
fi
echo "ok"
