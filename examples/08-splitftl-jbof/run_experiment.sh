#!/usr/bin/env bash
# Matched 1-backend / 4-backend comparison, with and without a DPU
# processing-capacity constraint. Writes results.csv; raw result
# documents go to a scratch directory (see
# examples/EXPERIMENT_METHODOLOGY.md).
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex08.XXXXXX")"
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

OUT="$ROOT/results.csv.new"
echo "backends,dpu,requests_generated,requests_serviced,iops,device_response_time_us,fragments_queued_for_core" > "$OUT"

for devices in 1 4; do
	for tag in uncapped capped; do
		d="$ROOT/${devices}dev_${tag}"
		mkdir -p "$d"
		cp "$HERE/ssdconfig_${devices}dev_${tag}.xml" "$d/ssdconfig.xml"
		cp "$HERE/workload_${devices}dev_${tag}.xml" "$d/workload.xml"

		echo "running $devices backend(s), $tag..." >&2
		( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
		if [ -s "$d/stderr.log" ]; then
			echo "  warning: stderr was not empty for ${devices}dev/$tag -- see $d/stderr.log" >&2
		fi

		gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
		serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
		[ -n "$gen" ] && [ -n "$serv" ] || fail "missing request-count stats in stdout.log for ${devices}dev/$tag -- see $d/stdout.log"
		[ "$gen" = "$serv" ] || fail "generated ($gen) != serviced ($serv) for ${devices}dev/$tag"

		xml="$d/workload_scenario_1.xml"
		[ -f "$xml" ] || fail "no result document ($xml) for ${devices}dev/$tag"
		iops=$(grep -oE '<IOPS>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
		drt=$(grep -oE '<Device_Response_Time>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
		[ -n "$iops" ] || fail "missing <IOPS> in result document for ${devices}dev/$tag"
		[ -n "$drt" ] || fail "missing <Device_Response_Time> in result document for ${devices}dev/$tag"
		# Fragments_Queued_For_Core is legitimately 0 in every uncapped run (no
		# DPU constraint to queue against) -- the "0" default here means "the
		# device never reported this counter," which is its correct value in
		# that case, not a masked missing statistic.
		fq=$(grep -oE 'Fragments_Queued_For_Core="[0-9]+"' "$xml" | head -1 | grep -oE '[0-9]+' || echo "0")

		echo "$devices,$tag,$gen,$serv,$iops,$drt,$fq" >> "$OUT"
	done
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
