#!/usr/bin/env bash
# Targeted follow-up diagnostic (see README's "A targeted follow-up
# diagnostic" section): the main 8-run sweep spreads 2,000 requests across
# all 16 channels even at queue depth 32, which the README's own
# investigation found gives each channel too little cross-LUN contention
# for SCA's DQ-bus-sharing mechanism to show a measurable effect. This
# script concentrates the same QD-32, 4-LUN/channel workload onto a single
# channel (Channel_IDs=0 only) instead, at two seeds, for both addressing
# modes -- 4 runs total (2 seeds x 2 modes), previously run ad hoc without
# a committed reproducer. Writes single_channel_diagnostic.csv; raw result
# documents go to a scratch directory.
set -euo pipefail

BIN="${1:?usage: run_single_channel_diagnostic.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex07-diag.XXXXXX")"
cleanup () {
	local rc=$?
	if [ "$rc" -ne 0 ]; then
		echo "FAILED (exit $rc) -- diagnostic logs preserved at: $ROOT" >&2
	else
		rm -rf "$ROOT"
	fi
}
trap cleanup EXIT

fail () { echo "FATAL: $1" >&2; exit 1; }

OUT="$ROOT/single_channel_diagnostic.csv.new"
# device_response_time_us is this field's own whole-microsecond precision
# (see README: declared uint32_t) -- too coarse, on its own, to reliably
# expose a contention effect this small. avg_write/read_transaction_waiting_
# time_ns are this result document's own nanosecond-precision, device-wide
# transaction-queue waiting-time averages -- the same statistic
# family the README's own prose investigation already used manually
# (per-queue Avg_Transaction_Waiting_Time) to find the mechanism, now
# captured in this script's own committed, reproducible output instead of
# only in prose.
echo "seed,mode,requests_generated,requests_serviced,device_response_time_us,avg_write_transaction_waiting_time_ns,avg_read_transaction_waiting_time_ns,channel0_weighted_avg_waiting_time_ns,channel0_transactions_counted" > "$OUT"

for seed in 1 42; do
	for mode in conventional sca; do
		d="$ROOT/${seed}_${mode}"
		mkdir -p "$d"
		cp "$HERE/ssdconfig_4lun_${mode}.xml" "$d/ssdconfig.xml"
		sed -E \
			-e 's#<Channel_IDs>[0-9,]+</Channel_IDs>#<Channel_IDs>0</Channel_IDs>#' \
			-e "s#<Seed>[0-9]+</Seed>#<Seed>${seed}</Seed>#" \
			"$HERE/workload_4lun_qd32.xml" > "$d/workload.xml"

		echo "running seed=$seed mode=$mode (single channel)..." >&2
		set +e
		( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
		rc=$?
		set -e
		[ "$rc" -eq 0 ] || fail "MQSim exited $rc for seed=$seed/$mode -- see $d/stdout.log / $d/stderr.log"
		[ -s "$d/stderr.log" ] && fail "unexpected stderr for seed=$seed/$mode -- see $d/stderr.log"

		gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
		serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
		[ -n "$gen" ] && [ "$gen" = "$serv" ] || fail "seed=$seed/$mode: generated ($gen) != serviced ($serv)"

		xml="$d/workload_scenario_1.xml"
		[ -f "$xml" ] || fail "no result document ($xml) for seed=$seed/$mode"
		drt=$(grep -oE '<Device_Response_Time>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
		[ -n "$drt" ] || fail "missing <Device_Response_Time> in result document for seed=$seed/$mode"
		wwait=$(grep -oE '<Average_Write_Transaction_Waiting_Time>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
		[ -n "$wwait" ] || fail "missing <Average_Write_Transaction_Waiting_Time> in result document for seed=$seed/$mode"
		rwait=$(grep -oE '<Average_Read_Transaction_Waiting_Time>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
		[ -n "$rwait" ] || fail "missing <Average_Read_Transaction_Waiting_Time> in result document for seed=$seed/$mode"
		ch0=$(python3 "$HERE/extract_channel0_wait.py" "$xml")
		ch0_wait="${ch0%,*}"
		ch0_count="${ch0#*,}"

		echo "$seed,$mode,$gen,$serv,$drt,$wwait,$rwait,$ch0_wait,$ch0_count" >> "$OUT"
	done
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/single_channel_diagnostic.csv"
echo "wrote $REGEN_DIR/single_channel_diagnostic.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
