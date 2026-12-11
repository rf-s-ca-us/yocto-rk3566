#!/bin/sh
# Host unit tests for meetup-ota-worker progress mapping, RAUC parsing, and error extraction.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WORKER="$ROOT/meta-lubancat/recipes-demo/meetup-demo/files/meetup-ota-worker"

MEETUP_OTA_LIB_ONLY=1
# shellcheck source=../meta-lubancat/recipes-demo/meetup-demo/files/meetup-ota-worker
. "$WORKER"

fail=0

assert_eq() {
	name=$1
	got=$2
	want=$3
	if [ "$got" = "$want" ]; then
		printf '  ok   %s\n' "$name"
	else
		printf '  FAIL %s: got [%s], want [%s]\n' "$name" "$got" "$want"
		fail=1
	fi
}

echo "== parse_rootfs_bytes_from_rauc_info"
sz=$(printf "RAUC_IMAGE_CLASS_0='boot'\nRAUC_IMAGE_SIZE_0='67108864'\nRAUC_IMAGE_CLASS_1='rootfs'\nRAUC_IMAGE_SIZE_1='2147483648'\n" | parse_rootfs_bytes_from_rauc_info)
assert_eq "extract rootfs size" "$sz" "2147483648"

echo "== parse_busctl_progress & parse_log_progress"
bp=$(printf '(isi) 43 "Copying image to rootfs.1" 3\n' | parse_busctl_progress)
assert_eq "busctl progress tuple" "$bp" "43|Copying image to rootfs.1"
lp=$(printf ' 10%% Verifying signature\n 43%% Copying image to rootfs.1\n' | parse_log_progress)
assert_eq "log progress tuple" "$lp" "43|Copying image to rootfs.1"

echo "== compute_progress_from_rauc (monotonic real RAUC trace + block stats)"
prev_pct=0
prev_step=1
last_pct=0
# Step 1: verification 0..39
for tc in \
	"10|Verifying signature|0|10|1" \
	"20|Checking manifest contents|0|20|1" \
	"30|Determining target install group|0|30|1"
do
	rp=$(printf '%s' "$tc" | cut -d'|' -f1)
	rm=$(printf '%s' "$tc" | cut -d'|' -f2)
	wb=$(printf '%s' "$tc" | cut -d'|' -f3)
	wp=$(printf '%s' "$tc" | cut -d'|' -f4)
	ws=$(printf '%s' "$tc" | cut -d'|' -f5)
	res=$(compute_progress_from_rauc "$rp" "$rm" "$wb" 2000000000 "$prev_pct" "$prev_step")
	gp=${res%%|*}
	rest=${res#*|}
	gs=${rest%%|*}
	assert_eq "$rm -> pct|step" "${gp}|${gs}" "${wp}|${ws}"
	prev_pct=$gp
	prev_step=$gs
done

# Step 2: Copying image to rootfs.1 stays at 43% while block write advances
res=$(compute_progress_from_rauc 43 "Copying image to rootfs.1" 0 2000000000 "$prev_pct" "$prev_step")
assert_eq "copy start" "${res%|*}" "43|2"
prev_pct=${res%%|*}; prev_step=2

res=$(compute_progress_from_rauc 43 "Copying image to rootfs.1" 1000000000 2000000000 "$prev_pct" "$prev_step")
assert_eq "copy 50% bytes -> 67%" "${res%|*}" "67|2"
prev_pct=${res%%|*}

res=$(compute_progress_from_rauc 43 "Copying image to rootfs.1" 2500000000 2000000000 "$prev_pct" "$prev_step")
assert_eq "copy capped at 91%" "${res%|*}" "91|2"
prev_pct=${res%%|*}

# Never drops backwards if block counter lags
res=$(compute_progress_from_rauc 43 "Copying image to rootfs.1" 100000000 2000000000 "$prev_pct" "$prev_step")
assert_eq "monotonic clamp" "${res%|*}" "91|2"

# boot.1 and slot marking
res=$(compute_progress_from_rauc 85 "Copying image to boot.1" 2000000000 2000000000 "$prev_pct" "$prev_step")
assert_eq "boot copy -> 92%|2" "${res%|*}" "92|2"
prev_pct=${res%%|*}

res=$(compute_progress_from_rauc 97 "Marking target slot active" 2000000000 2000000000 "$prev_pct" "$prev_step")
assert_eq "slot mark -> 97%|3" "${res%|*}" "97|3"
prev_pct=${res%%|*}; prev_step=3

res=$(compute_progress_from_rauc 100 "Installing done." 2000000000 2000000000 "$prev_pct" "$prev_step")
assert_eq "installing done -> 99%|4" "${res%|*}" "99|4"

echo "== extract_last_two_errors + write_state_json"
tmp_dir=$(mktemp -d)
trap 'rm -rf "$tmp_dir"' EXIT
cat > "$tmp_dir/err.log" <<'EOF'
 10% Verifying signature
rauc-ERROR: Signature verification failed: Invalid signature
Installing /var/lib/containers/ota/bad.raucb failed: exit 1
EOF
errs=$(extract_last_two_errors "$tmp_dir/err.log")
e1=$(printf '%s\n' "$errs" | sed -n '1p')
e2=$(printf '%s\n' "$errs" | sed -n '2p')
assert_eq "err1" "$e1" "rauc-ERROR: Signature verification failed: Invalid signature"
assert_eq "err2" "$e2" "Installing /var/lib/containers/ota/bad.raucb failed: exit 1"

MEETUP_STATE_FILE="$tmp_dir/state.json"
write_state_json "failed" 0 1 "B" "OTA FAILED" 'bad "quote" \ path' "$e2"
grep -q '"state":"failed"' "$MEETUP_STATE_FILE" && grep -q 'bad \\"quote\\" \\\\ path' "$MEETUP_STATE_FILE" \
	|| { echo "  FAIL json escaping in $MEETUP_STATE_FILE"; cat "$MEETUP_STATE_FILE"; fail=1; }
echo "  ok   atomic json escaping"

exit "$fail"
