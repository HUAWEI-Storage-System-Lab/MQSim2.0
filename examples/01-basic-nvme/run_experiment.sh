#!/usr/bin/env bash
# Queue-depth sweep: how do IOPS and device response time change as the
# number of outstanding requests rises? Writes results.csv; raw result
# documents go to a scratch directory outside the repository (see
# examples/EXPERIMENT_METHODOLOGY.md).
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex01.XXXXXX")"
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

QUEUE_DEPTHS=(1 2 4 8 16 32 64 128 256 512 1024)

OUT="$ROOT/results.csv.new"
echo "queue_depth,requests_generated,requests_serviced,iops,device_response_time_us,end_to_end_delay_us" > "$OUT"

for qd in "${QUEUE_DEPTHS[@]}"; do
	reqs=$(( 300 * qd ))
	if [ "$reqs" -lt 2000 ]; then reqs=2000; fi
	if [ "$reqs" -gt 150000 ]; then reqs=150000; fi

	d="$ROOT/qd$qd"
	mkdir -p "$d"
	cp "$HERE/ssdconfig.xml" "$d/ssdconfig.xml"
	sed -e "s/__QD__/$qd/" -e "s/__REQS__/$reqs/" "$HERE/workload_template.xml" > "$d/workload.xml"

	echo "running queue depth $qd ($reqs requests)..." >&2
	( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )

	if [ -s "$d/stderr.log" ]; then
		echo "  warning: stderr was not empty for QD=$qd -- see $d/stderr.log" >&2
	fi

	gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
	serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
	[ -n "$gen" ] && [ -n "$serv" ] || fail "missing request-count stats in stdout.log for QD=$qd -- see $d/stdout.log"
	[ "$gen" = "$serv" ] || fail "generated ($gen) != serviced ($serv) for QD=$qd"

	xml="$d/workload_scenario_1.xml"
	[ -f "$xml" ] || fail "no result document ($xml) for QD=$qd"
	iops=$(grep -oE '<IOPS>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
	drt=$(grep -oE '<Device_Response_Time>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
	e2e=$(grep -oE '<End_to_End_Request_Delay>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
	[ -n "$iops" ] || fail "missing <IOPS> in result document for QD=$qd"
	[ -n "$drt" ] || fail "missing <Device_Response_Time> in result document for QD=$qd"
	[ -n "$e2e" ] || fail "missing <End_to_End_Request_Delay> in result document for QD=$qd"

	echo "$qd,$gen,$serv,$iops,$drt,$e2e" >> "$OUT"
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
