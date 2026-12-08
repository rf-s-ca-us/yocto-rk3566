#!/bin/sh
# ci/check-boot-slot.sh、6 分区 system.conf、U-Boot 双 boot 槽补丁与
# build.yml 双镜像 RAUC bundle 接线的本地自测。
set -eu

# shellcheck disable=SC1007
REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
CHECK=$REPO/ci/check-boot-slot.sh
CONF=$REPO/meta-lubancat/recipes-core/ota/files/system.conf
OTA_BB=$REPO/meta-lubancat/recipes-core/ota/lubancat-ota_1.0.bb
WORKFLOW=$REPO/.github/workflows/build.yml
PATCH=$REPO/meta-lubancat/recipes-bsp/u-boot/files/0003-rk3568-ab-boot-partition.patch

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fail=0
expect() {
	desc=$1
	want=$2
	shift 2
	set +e
	"$@" >/dev/null 2>&1
	got=$?
	set -e
	if [ "$got" -eq "$want" ]; then
		printf '  ok   %s\n' "$desc"
	else
		printf '  FAIL %s (got %d, want %d)\n' "$desc" "$got" "$want" >&2
		fail=1
	fi
}

echo "== wks 真源"
SLOT_BYTES=67108864
got=$(sh "$CHECK" --print-limit)
if [ "$got" = "$SLOT_BYTES" ]; then
	printf '  ok   boot 槽位 %s 字节 (64 MiB)\n' "$got"
else
	printf '  FAIL boot 槽位实得 %s, 期望 %s\n' "$got" "$SLOT_BYTES" >&2
	fail=1
fi

echo "== 镜像尺寸边界"
truncate -s "$SLOT_BYTES" "$tmp/exact.img"
truncate -s $((SLOT_BYTES + 1)) "$tmp/over.img"
expect "正好等于 boot 槽位" 0 sh "$CHECK" --image "$tmp/exact.img"
expect "比 boot 槽位大 1 字节" 1 sh "$CHECK" --image "$tmp/over.img"

echo "== deploy 软链布局"
deploy_ok=$tmp/deploy-ok
mkdir -p "$deploy_ok"
truncate -s 18354176 "$deploy_ok/boot.img--6.1-r0-rk3566-lubancat-20261207.bin"
ln -s boot.img--6.1-r0-rk3566-lubancat-20261207.bin "$deploy_ok/boot.img"
expect "boot.img 软链指向合理尺寸实体" 0 sh "$CHECK" --deploy "$deploy_ok"

deploy_over=$tmp/deploy-over
mkdir -p "$deploy_over"
truncate -s $((SLOT_BYTES + 1)) "$deploy_over/boot.img--6.1-r0.bin"
ln -s boot.img--6.1-r0.bin "$deploy_over/boot.img"
expect "boot.img 软链指向超大实体" 1 sh "$CHECK" --deploy "$deploy_over"

deploy_empty=$tmp/deploy-empty
mkdir -p "$deploy_empty"
expect "空 deploy 返回 3" 3 sh "$CHECK" --deploy "$deploy_empty"

echo "== sfdisk 分区核对"
dump=$tmp/sfdisk.txt
cat > "$dump" << EOF
label: gpt
unit: sectors
/dev/mmcblk0p1 : start=4096, size=8192, type=L, name="uboot"
/dev/mmcblk0p2 : start=16384, size=$((SLOT_BYTES / 512)), type=L, name="boot_a"
/dev/mmcblk0p3 : start=147456, size=$((SLOT_BYTES / 512)), type=L, name="boot_b"
/dev/mmcblk0p4 : start=278528, size=13459188, type=L, name="rootfs_a"
/dev/mmcblk0p5 : start=13737728, size=13459188, type=L, name="rootfs_b"
/dev/mmcblk0p6 : start=27196928, size=4096, type=L, name="data"
EOF
expect "GPT boot_a/boot_b 扇区数等于真源" 0 sh "$CHECK" --sfdisk-dump "$dump"
sed 's/size=131072/size=131071/' "$dump" > "$tmp/short.txt"
expect "GPT boot_a/boot_b 少 1 扇区" 1 sh "$CHECK" --sfdisk-dump "$tmp/short.txt"

echo "== system.conf / ota recipe / U-Boot 补丁 / workflow 接线"
for pat in \
	'^compatible=lubancat-rk3566-v2$' \
	'^data-directory=/var/lib/containers/ota/rauc-data$' \
	'^device=/dev/mmcblk0p2$' \
	'^device=/dev/mmcblk0p3$' \
	'^device=/dev/mmcblk0p4$' \
	'^device=/dev/mmcblk0p5$' \
	'^parent=rootfs\.0$' \
	'^parent=rootfs\.1$'
do
	expect "system.conf 含 $pat" 0 grep -qE "$pat" "$CONF"
done

expect "lubancat-ota 渠道为 stable-v2" 0 grep -q '^OTA_CHANNEL ??= "stable-v2"$' "$OTA_BB"
expect "0003 补丁含 resource_loaded_slot 重扫" 0 grep -q 'resource_loaded_slot' "$PATCH"
expect "0003 补丁含 boot_%c 路由" 0 grep -q 'boot_%c' "$PATCH"
expect "0003 补丁在空 env 时默认查 boot_a (board_init 早于 env_switch)" 0 grep -q "(order && \*order == 'B') ? 'b' : 'a'" "$PATCH"
expect "0003 补丁在 IMG_RK_DTB 切槽时释放 MEM_FDT 并重载目标槽 DTB" 0 grep -q 'rockchip_resource_slot_changed' "$PATCH"
expect "workflow 跑 check-boot-slot.sh" 0 grep -q 'ci/check-boot-slot\.sh' "$WORKFLOW"
expect "workflow 打 [image.boot]" 0 grep -q '\[image\.boot\]' "$WORKFLOW"
expect "workflow 用 compatible=lubancat-rk3566-v2" 0 grep -q 'compatible=lubancat-rk3566-v2' "$WORKFLOW"
expect "workflow 推 ota/stable-v2/" 0 grep -q 'ota/stable-v2/' "$WORKFLOW"
expect "image recipe 设 IMAGE_ROOTFS_ALIGNMENT=4 (4 KiB 块级差分对齐)" 0 grep -q '^IMAGE_ROOTFS_ALIGNMENT = "4"$' "$REPO/meta-lubancat/recipes-core/images/lubancat-image-minimal.bb"

[ "$fail" -eq 0 ] && echo "ok"
exit "$fail"
