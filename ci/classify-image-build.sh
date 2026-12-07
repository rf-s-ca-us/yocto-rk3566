#!/bin/sh
# 决定这次 workflow 要不要编镜像，以及走 OTA 快轨(ota)还是全量烧录轨(full)。
# 写出以下键到 $GITHUB_OUTPUT(没有该文件时只打到 stdout):
#   build_image=true|false
#   build_mode=ota|full|none
#
# 规则:
#   - push 且变更全部是文档(含 docs submodule 指针) → build_image=false, build_mode=none
#   - workflow_dispatch → build_image=true; BUILD_FLASH_IMAGE=true 则 full,否则 ota
#   - push 无法列出文件 / compare API 失败 / 变更 >= 300 → 保守降级 build_image=true, build_mode=full
#   - push 含非文档变更:
#       若触及底层启动/内核/分区/配置/镜像配方/layer/workflow → build_mode=full
#       否则(仅业务/OTA 脚本/服务/工具配方/CI 自查脚本) → build_mode=ota
#
# 测试时可设 CHANGED_FILES(多行路径),跳过 compare API。
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT=${GITHUB_OUTPUT:-}

emit() {
	image_flag=$1
	mode_flag=$2
	printf 'build_image=%s\n' "$image_flag"
	printf 'build_mode=%s\n' "$mode_flag"
	if [ -n "$OUT" ]; then
		printf 'build_image=%s\n' "$image_flag" >> "$OUT"
		printf 'build_mode=%s\n' "$mode_flag" >> "$OUT"
	fi
}

needs_full_flash_image() {
	while IFS= read -r line || [ -n "$line" ]; do
		cr=$(printf '\r')
		line=${line%"$cr"}
		[ -n "$line" ] || continue
		case "$line" in
		meta-lubancat/recipes-bsp/* \
		| meta-lubancat/recipes-kernel/* \
		| meta-lubancat/wic/* \
		| meta-lubancat/conf/* \
		| meta-lubancat/recipes-core/images/* \
		| setup.sh \
		| .github/workflows/build.yml)
			return 0
			;;
		esac
	done
	return 1
}

event=${EVENT_NAME:-push}
if [ "$event" != "push" ]; then
	if [ "${BUILD_FLASH_IMAGE:-false}" = "true" ]; then
		echo "事件 $event(build_flash_image=true):手动触发全量烧录轨,产出 .wic / update.img 与 artifact"
		emit true full
	else
		echo "事件 $event:手动触发 OTA 快轨(只编 ext4,跳过 .wic / update.img)。渠道是否发布由 publish_ota 决定"
		emit true ota
	fi
	exit 0
fi

if [ "${CHANGED_FILES+x}" = x ]; then
	files=$CHANGED_FILES
else
	before=${BEFORE:-}
	after=${AFTER:-}
	repo=${REPO:-}
	if [ -z "$before" ] || [ "$before" = "0000000000000000000000000000000000000000" ] || [ -z "$after" ] || [ -z "$repo" ]; then
		echo "::warning::push 缺少 before/after,无法判断变更范围,保守走全量烧录轨"
		emit true full
		exit 0
	fi
	if ! json=$(gh api "repos/${repo}/compare/${before}...${after}"); then
		echo "::warning::compare API 失败,保守走全量烧录轨以免漏掉真实改动"
		emit true full
		exit 0
	fi
	if ! n=$(printf '%s' "$json" | jq '.files // [] | length'); then
		echo "::warning::compare 结果解析失败,保守走全量烧录轨以免漏掉真实改动"
		emit true full
		exit 0
	fi
	# compare 单次最多 300 个文件;到顶时可能还有没列出来的底层路径。
	if [ "$n" -ge 300 ]; then
		echo "::warning::变更文件达到 compare 上限,保守走全量烧录轨"
		emit true full
		exit 0
	fi
	if ! files=$(printf '%s' "$json" | jq -r '.files[]? | .filename, .previous_filename // empty'); then
		echo "::warning::compare 文件列表解析失败,保守走全量烧录轨以免漏掉真实改动"
		emit true full
		exit 0
	fi
fi

if printf '%s\n' "$files" | "$ROOT/docs-only-change.sh"; then
	echo "只改了文档(markdown / LICENSE / docs 指针),不编镜像、不发布 OTA bundle、不改 latest.json"
	if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
		echo "只改了文档,跳过镜像构建与 OTA 发布。" >> "$GITHUB_STEP_SUMMARY"
	fi
	emit false none
elif printf '%s\n' "$files" | needs_full_flash_image; then
	echo "变更触及底层启动/内核/分区/配置/镜像配方或 workflow,走全量烧录轨(产出 .wic / update.img + OTA bundle)"
	emit true full
else
	echo "变更仅影响用户态/OTA/CI 辅助路径,走 OTA 快轨(仅产 ext4 + 差分 OTA bundle,跳过 .wic / update.img)"
	emit true ota
fi
