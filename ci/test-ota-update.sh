#!/bin/sh
# 不跑 Yocto。通过 mock curl/rauc/fw_setenv/systemctl 验证板端 ota-update 的
# 双路径行为:NBD 流式差分优先、老内核无 NBD 走本地整包、流式失败自动降级、
# 失败绝不碰 U-Boot env,以及幂等与败记跳过。
set -eu

ROOT=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
SCRIPT=$ROOT/meta-lubancat/recipes-core/ota/files/ota-update

fail=0

ok() { printf '  ok   %s\n' "$1"; }
bad() {
	fail=1
	printf '  FAIL %s\n' "$1"
	shift
	if [ "$#" -gt 0 ]; then
		printf '       | %s\n' "$@"
	fi
}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# 构造假 bundle 数据与真实 sha256
printf 'fake-rauc-bundle-payload-v102\n' > "$tmp/payload.raucb"
good_sha=$(sha256sum "$tmp/payload.raucb" | awk '{print $1}')

# 构造 mock bin 目录
mockbin=$tmp/bin
mkdir -p "$mockbin"

cat > "$mockbin/curl" <<'EOF'
#!/bin/sh
echo "curl $*" >> "$MOCK_CALLS"
out=""
url=""
while [ "$#" -gt 0 ]; do
	case "$1" in
		-o) out=$2; shift 2 ;;
		--max-time) shift 2 ;;
		-*) shift ;;
		*) url=$1; shift ;;
	esac
done
case "$url" in
	*/latest.json)
		printf '%s\n' "$MOCK_LATEST_JSON" > "$out"
		exit 0
		;;
	*.raucb)
		if [ "${MOCK_CURL_BUNDLE_FAIL:-0}" = "1" ]; then
			exit 22
		fi
		cp "$MOCK_PAYLOAD" "$out"
		exit 0
		;;
	*)
		exit 1
		;;
esac
EOF

cat > "$mockbin/rauc" <<'EOF'
#!/bin/sh
echo "rauc $*" >> "$MOCK_CALLS"
if [ "${1:-}" = "install" ]; then
	target=${2:-}
	case "$target" in
		https://*|http://*)
			[ "${MOCK_RAUC_STREAM_FAIL:-0}" = "1" ] && exit 1
			exit 0
			;;
		*)
			[ "${MOCK_RAUC_LOCAL_FAIL:-0}" = "1" ] && exit 1
			[ -f "$target" ] || exit 1
			exit 0
			;;
	esac
fi
exit 1
EOF

cat > "$mockbin/fw_setenv" <<'EOF'
#!/bin/sh
echo "fw_setenv $*" >> "$MOCK_CALLS"
exit 0
EOF

cat > "$mockbin/systemctl" <<'EOF'
#!/bin/sh
echo "systemctl $*" >> "$MOCK_CALLS"
exit 0
EOF

chmod +x "$mockbin/curl" "$mockbin/rauc" "$mockbin/fw_setenv" "$mockbin/systemctl"

run_case() {
	case_dir=$1
	mkdir -p "$case_dir/log"
	: > "$case_dir/calls.log"
	printf '%s\n' "${CASE_LOCAL_VER:-101-aaaaaaaa}" > "$case_dir/ota-version"
	set +e
	PATH="$mockbin:$PATH" \
	MOCK_CALLS="$case_dir/calls.log" \
	MOCK_PAYLOAD="$tmp/payload.raucb" \
	MOCK_LATEST_JSON="${CASE_JSON:-{\"version\":\"102-bbbbbbbb\",\"url\":\"https://example.test/ota/stable/102-bbbbbbbb/update.raucb\",\"sha256\":\"$good_sha\"}}" \
	MOCK_RAUC_STREAM_FAIL="${CASE_STREAM_FAIL:-0}" \
	MOCK_RAUC_LOCAL_FAIL="${CASE_LOCAL_FAIL:-0}" \
	MOCK_CURL_BUNDLE_FAIL="${CASE_CURL_FAIL:-0}" \
	OTA_BASE_URL="https://example.test" \
	OTA_CHANNEL="stable" \
	OTA_LOG_DIR="$case_dir/log" \
	OTA_VERSION_FILE="$case_dir/ota-version" \
	OTA_LATEST_JSON="$case_dir/latest.json" \
	OTA_NBD_PROBE_PATH="${CASE_NBD_DIR:-$case_dir/no-nbd}" \
	OTA_NBD_DEV_PATH="$case_dir/no-nbd-dev" \
		sh "$SCRIPT" >"$case_dir/stdout.log" 2>&1
	CASE_RC=$?
	set -e
}

echo "== 1. 有 NBD: 优先流式差分安装,不下载整包"
c1=$tmp/c1
mkdir -p "$c1/nbd-present"
CASE_NBD_DIR="$c1/nbd-present" CASE_STREAM_FAIL=0 CASE_LOCAL_FAIL=0 CASE_CURL_FAIL=0 run_case "$c1"
if [ "$CASE_RC" -eq 0 ] \
	&& grep -q '^rauc install https://example.test/ota/stable/102-bbbbbbbb/update.raucb$' "$c1/calls.log" \
	&& ! grep -q 'curl .*update\.raucb' "$c1/calls.log" \
	&& grep -q '^fw_setenv bootcount 0$' "$c1/calls.log" \
	&& grep -q '^fw_setenv upgrade_available 1$' "$c1/calls.log" \
	&& grep -q '^systemctl reboot$' "$c1/calls.log" \
	&& [ -d "$c1/log/rauc-data" ]; then
	ok "NBD 可用时直接流式安装并置位重启,零整包下载,且建好 rauc-data 目录"
else
	bad "NBD 流式路径行为不符 (rc=$CASE_RC)" "$(cat "$c1/calls.log")" "$(cat "$c1/stdout.log")"
fi

echo "== 2. 无 NBD (老内核): 跳过流式,走本地下载 + sha256 + 本地 rauc install"
c2=$tmp/c2
CASE_NBD_DIR="$c2/missing-nbd" CASE_STREAM_FAIL=0 CASE_LOCAL_FAIL=0 CASE_CURL_FAIL=0 run_case "$c2"
if [ "$CASE_RC" -eq 0 ] \
	&& ! grep -q '^rauc install https://' "$c2/calls.log" \
	&& grep -q 'curl .*update\.raucb' "$c2/calls.log" \
	&& grep -q "^rauc install $c2/log/bundle-102-bbbbbbbb.raucb$" "$c2/calls.log" \
	&& [ ! -e "$c2/log/bundle-102-bbbbbbbb.raucb" ] \
	&& grep -q '^fw_setenv bootcount 0$' "$c2/calls.log" \
	&& grep -q '^systemctl reboot$' "$c2/calls.log"; then
	ok "老内核自动走本地下载、装完删包并置位重启"
else
	bad "老内核本地路径行为不符 (rc=$CASE_RC)" "$(cat "$c2/calls.log")" "$(cat "$c2/stdout.log")"
fi

echo "== 3. 有 NBD 但流式失败: 自动降级到本地下载安装"
c3=$tmp/c3
mkdir -p "$c3/nbd-present"
CASE_NBD_DIR="$c3/nbd-present" CASE_STREAM_FAIL=1 CASE_LOCAL_FAIL=0 CASE_CURL_FAIL=0 run_case "$c3"
if [ "$CASE_RC" -eq 0 ] \
	&& grep -q '^rauc install https://example.test/ota/stable/102-bbbbbbbb/update.raucb$' "$c3/calls.log" \
	&& grep -q 'curl .*update\.raucb' "$c3/calls.log" \
	&& grep -q "^rauc install $c3/log/bundle-102-bbbbbbbb.raucb$" "$c3/calls.log" \
	&& grep -q '^fw_setenv bootcount 0$' "$c3/calls.log" \
	&& grep -q '^systemctl reboot$' "$c3/calls.log"; then
	ok "流式失败自动降级到本地整包并成功置位重启"
else
	bad "流式降级路径行为不符 (rc=$CASE_RC)" "$(cat "$c3/calls.log")" "$(cat "$c3/stdout.log")"
fi

echo "== 4. 流式与本地均失败: 返回非 0,绝不碰 fw_setenv/reboot"
c4=$tmp/c4
mkdir -p "$c4/nbd-present"
CASE_NBD_DIR="$c4/nbd-present" CASE_STREAM_FAIL=1 CASE_LOCAL_FAIL=1 CASE_CURL_FAIL=0 run_case "$c4"
if [ "$CASE_RC" -ne 0 ] \
	&& ! grep -q '^fw_setenv' "$c4/calls.log" \
	&& ! grep -q '^systemctl reboot' "$c4/calls.log" \
	&& [ -f "$c4/log/bundle-102-bbbbbbbb.raucb" ]; then
	ok "双路径失败不碰 env、不重启,且保留校验过的缓存包供下轮复用"
else
	bad "失败保护路径不符 (rc=$CASE_RC)" "$(cat "$c4/calls.log")" "$(cat "$c4/stdout.log")"
fi

echo "== 5. 同版本幂等跳过"
c5=$tmp/c5
mkdir -p "$c5/nbd-present"
CASE_NBD_DIR="$c5/nbd-present" CASE_LOCAL_VER="102-bbbbbbbb" CASE_STREAM_FAIL=0 CASE_LOCAL_FAIL=0 CASE_CURL_FAIL=0 run_case "$c5"
if [ "$CASE_RC" -eq 0 ] \
	&& ! grep -q '^rauc ' "$c5/calls.log" \
	&& ! grep -q '^fw_setenv' "$c5/calls.log"; then
	ok "同版本幂等跳过"
else
	bad "同版本未跳过 (rc=$CASE_RC)" "$(cat "$c5/calls.log")"
fi

echo "== 6. 败记档版本跳过"
c6=$tmp/c6
mkdir -p "$c6/nbd-present" "$c6/log"
printf '102-bbbbbbbb\n' > "$c6/log/failed-versions"
CASE_NBD_DIR="$c6/nbd-present" CASE_LOCAL_VER="101-aaaaaaaa" CASE_STREAM_FAIL=0 CASE_LOCAL_FAIL=0 CASE_CURL_FAIL=0 run_case "$c6"
if [ "$CASE_RC" -eq 0 ] \
	&& ! grep -q '^rauc ' "$c6/calls.log" \
	&& ! grep -q '^fw_setenv' "$c6/calls.log"; then
	ok "败记档版本跳过"
else
	bad "败记档版本未跳过 (rc=$CASE_RC)" "$(cat "$c6/calls.log")"
fi

if [ "$fail" -ne 0 ]; then
	echo "FAILED"
	exit 1
fi
echo "ok"
