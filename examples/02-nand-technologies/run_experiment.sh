#!/usr/bin/env bash
# Read-only latency per NAND technology, plus write-only and optional
# cached mixed-workload runs (recorded for completeness, not plotted as a
# technology comparison -- see README's write-path investigation). Writes
# results.csv; raw result documents go to a scratch directory (see
# examples/EXPERIMENT_METHODOLOGY.md).
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex02.XXXXXX")"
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
# avg_write_transaction_execution_time_ns/workload_window_seconds/
# lifetime_seconds are populated for the writeonly study only -- the
# four-way host-ack/physical-execution/active-window/drain-interval
# breakdown README.md's own "Write-path mechanism" section discusses, now
# captured directly rather than only read by hand from a result document.
echo "technology,study,requests_generated,requests_serviced,device_response_time_us,usable_logical_page_capacity,avg_write_transaction_execution_time_ns,workload_window_seconds,lifetime_seconds" > "$OUT"

for tech in slc tlc qlc; do
	for study in readonly writeonly cached; do
		case "$study" in
			readonly)  wl="workload_readonly.xml" ;;
			writeonly) wl="workload_writeonly.xml" ;;
			cached)    wl="workload.xml" ;;
		esac
		d="$ROOT/${tech}_${study}"
		mkdir -p "$d"
		cp "$HERE/ssdconfig_${tech}.xml" "$d/ssdconfig.xml"
		cp "$HERE/$wl" "$d/workload.xml"

		echo "running $tech / $study..." >&2
		( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
		if [ -s "$d/stderr.log" ]; then
			echo "  warning: stderr was not empty for $tech/$study -- see $d/stderr.log" >&2
		fi

		gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
		serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
		[ -n "$gen" ] && [ -n "$serv" ] || fail "missing request-count stats in stdout.log for $tech/$study -- see $d/stdout.log"
		[ "$gen" = "$serv" ] || fail "generated ($gen) != serviced ($serv) for $tech/$study"

		xml="$d/workload_scenario_1.xml"
		[ -f "$xml" ] || fail "no result document ($xml) for $tech/$study"
		cap=$(grep -oE 'Usable_Logical_Page_Capacity="[0-9]+"' "$xml" | head -1 | grep -oE '[0-9]+' || echo "")
		[ -n "$cap" ] || fail "missing Usable_Logical_Page_Capacity in result document for $tech/$study"

		case "$study" in
			readonly)  field="Device_Response_Time_Read" ;;
			writeonly) field="Device_Response_Time_Write" ;;
			cached)    field="Device_Response_Time" ;;
		esac
		drt=$(grep -oE "<${field}>[0-9.]+" "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
		[ -n "$drt" ] || fail "missing <$field> in result document for $tech/$study"

		exec_ns="" ; wwsec="" ; lifetime=""
		if [ "$study" = "writeonly" ]; then
			exec_ns=$(grep -oE '<Average_Write_Transaction_Execution_Time>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
			[ -n "$exec_ns" ] || fail "missing <Average_Write_Transaction_Execution_Time> in result document for $tech/$study"
			wwsec=$(grep -oE '<Workload_Window_Seconds>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
			[ -n "$wwsec" ] || fail "missing <Workload_Window_Seconds> in result document for $tech/$study"
			lifetime=$(grep -oE '<Lifetime_Seconds>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
			[ -n "$lifetime" ] || fail "missing <Lifetime_Seconds> in result document for $tech/$study"
		fi

		echo "$tech,$study,$gen,$serv,$drt,$cap,$exec_ns,$wwsec,$lifetime" >> "$OUT"
	done
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
