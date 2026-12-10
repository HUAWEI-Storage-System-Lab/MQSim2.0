#!/usr/bin/env bash
# One-shot programming, ON vs. OFF. Write-only latency is the primary
# result. Command counts are reported ONLY after confirming
# Total_GC_Executions=0 for this configuration -- a known accounting
# caveat affects these specific counters once GC is active (see README);
# this script checks that precondition every time it runs, rather than
# assuming it holds.
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex03.XXXXXX")"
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
echo "mode,requests_generated,requests_serviced,device_response_time_write_us,total_gc_executions,one_shot_single_cmd,one_shot_multi_cmd,ordinary_single_cmd,ordinary_multiplane_cmd" > "$OUT"

for mode in on off; do
	d="$ROOT/$mode"
	mkdir -p "$d"
	cp "$HERE/ssdconfig_oneshot_${mode}.xml" "$d/ssdconfig.xml"
	cp "$HERE/workload.xml" "$d/workload.xml"

	echo "running one-shot $mode..." >&2
	( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
	if [ -s "$d/stderr.log" ]; then
		echo "  warning: stderr was not empty for $mode -- see $d/stderr.log" >&2
	fi

	gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
	serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
	[ -n "$gen" ] && [ -n "$serv" ] || fail "missing request-count stats in stdout.log for mode=$mode -- see $d/stdout.log"
	[ "$gen" = "$serv" ] || fail "generated ($gen) != serviced ($serv) for mode=$mode"

	xml="$d/workload_scenario_1.xml"
	[ -f "$xml" ] || fail "no result document ($xml) for mode=$mode"
	drt=$(grep -oE '<Device_Response_Time_Write>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
	gc=$(grep -oE 'Total_GC_Executions="[0-9]+"' "$xml" | head -1 | grep -oE '[0-9]+' || echo "")
	[ -n "$drt" ] || fail "missing <Device_Response_Time_Write> in result document for mode=$mode"
	[ -n "$gc" ] || fail "missing Total_GC_Executions in result document for mode=$mode"
	# The four command-count fields below may legitimately be absent (0) --
	# one-shot mode uses only the one_shot_* commands, ordinary mode uses
	# only the ordinary_* commands -- so "0" is a real, expected value here,
	# not a sign of a missing statistic.
	os_single=$(grep -oE 'Issued_Single_Plane_One_Shot_Program_CMD="[0-9]+"' "$xml" | grep -oE '[0-9]+' || echo "0")
	os_multi=$(grep -oE 'Issued_Multiplane_One_Shot_Program_CMD="[0-9]+"' "$xml" | grep -oE '[0-9]+' || echo "0")
	ord_single=$(grep -oE 'Issued_Single_Flash_Program_CMD="[0-9]+"' "$xml" | grep -oE '[0-9]+' || echo "0")
	ord_multi=$(grep -oE 'Issued_Flash_Multiplane_Program_CMD="[0-9]+"' "$xml" | grep -oE '[0-9]+' || echo "0")

	echo "$mode,$gen,$serv,$drt,$gc,$os_single,$os_multi,$ord_single,$ord_multi" >> "$OUT"
done

gc_on=$(awk -F, '$1=="on"{print $5}' "$OUT")
gc_off=$(awk -F, '$1=="off"{print $5}' "$OUT")
echo "" >&2
if [ "$gc_on" = "0" ] && [ "$gc_off" = "0" ]; then
	echo "precondition confirmed: Total_GC_Executions=0 in both runs -- command counts in results.csv are reliable for this configuration (see README)." >&2
else
	echo "PRECONDITION FAILED: Total_GC_Executions is nonzero (on=$gc_on off=$gc_off)." >&2
	echo "The command-count fields in results.csv should NOT be trusted or plotted -- see README's counter-reliability section." >&2
fi

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
