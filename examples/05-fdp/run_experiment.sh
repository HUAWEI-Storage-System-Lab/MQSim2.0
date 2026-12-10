#!/usr/bin/env bash
# Shared-placement vs. distinct-RUH FDP comparison, same two-stream
# hot/cold workload both times -- 2 runs. See examples/EXPERIMENT_METHODOLOGY.md
# and this directory's README for geometry, the preconditioning defect this
# example works around, and the WAF formula used below. Writes results.csv;
# raw result documents go to a scratch directory.
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex05.XXXXXX")"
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

get_attr () { grep -oE "$2=\"[^\"]*\"" "$1" | head -1 | sed -E "s/$2=\"(.*)\"/\1/" || echo "0"; }
get_flow_tag () {
	# $1=xml $2=flow name substring (Synth.No_0 / Synth.No_1) $3=tag
	python3 -c "
import re, sys
txt = open('$1').read()
for m in re.finditer(r'<Host\.IO_Flow>.*?</Host\.IO_Flow>', txt, re.S):
    block = m.group(0)
    if '$2' in block:
        t = re.search(r'<$3>([^<]*)</$3>', block)
        print(t.group(1) if t else '')
        break
"
}

for placement in shared distinct; do
	d="$ROOT/$placement"
	mkdir -p "$d"
	cp "$HERE/ssdconfig.xml" "$d/ssdconfig.xml"
	cp "$HERE/workload_${placement}.xml" "$d/workload.xml"

	echo "running $placement..." >&2
	set +e
	( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
	rc=$?
	set -e
	[ "$rc" -eq 0 ] || fail "MQSim exited $rc for $placement -- see $d/stdout.log / $d/stderr.log"
	if [ -s "$d/stderr.log" ]; then
		fail "unexpected stderr for $placement -- see $d/stderr.log"
	fi

	xml="$d/workload_scenario_1.xml"
	serv_hot=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | sed -n '1p' | grep -oE '[0-9]+$' || echo "")
	serv_cold=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | sed -n '2p' | grep -oE '[0-9]+$' || echo "")
	[ -n "$serv_hot" ] && [ "$serv_hot" -gt 0 ] || fail "$placement: hot stream serviced 0 (or unparseable) requests -- empty experiment."
	[ -n "$serv_cold" ] && [ "$serv_cold" -gt 0 ] || fail "$placement: cold stream serviced 0 (or unparseable) requests -- empty experiment."
	drtw_hot=$(get_flow_tag "$xml" "Synth.No_0" "Device_Response_Time_Write")
	drtw_cold=$(get_flow_tag "$xml" "Synth.No_1" "Device_Response_Time_Write")

	gc_execs=$(get_attr "$xml" Total_GC_Executions)
	gc_copies_h1=$(get_attr "$xml" GC_Copies_RUH_1)
	gc_copies_h2=$(get_attr "$xml" GC_Copies_RUH_2)
	gc_copies_h10=$(get_attr "$xml" GC_Copies_RUH_10)
	gc_copies_no_ruh=$(get_attr "$xml" GC_Copies_No_RUH)
	avg_move=$(get_attr "$xml" Average_Page_Movement_For_GC)
	user_prog=$(get_attr "$xml" Issued_UserIO_Flash_Program_Transaction)
	gc_prog=$(get_attr "$xml" Issued_GC_Flash_Program_Transaction)
	map_prog=$(get_attr "$xml" Issued_Mapping_Flash_Program_Transaction)

	total_gc_page_movement=$(python3 -c "print(round(float('$gc_execs') * float('$avg_move')))" 2>/dev/null || echo "")
	# Official WAF formula (src/ssd/SSDDevice.cpp): (user + gc + mapping program
	# transactions) * 1000 / user program transactions, floored. Includes the
	# mapping term, which the ZoneManager.h comment and the source both carry
	# and an incomplete formula would omit.
	#
	# This device is conventional (non-ZNS), so the Write_Amplification_Valid
	# attribute (added to SSDDevice::ReportResultsInXML for ZNS devices --
	# see Example 06 and docs/OUTPUT_REFERENCE.md) is not emitted here at
	# all; it is a ZoneManager-only field. The equivalent protection for a
	# conventional device is this explicit, direct check against the same
	# underlying measured counter (Issued_UserIO_Flash_Program_Transaction)
	# the WAF formula itself divides by: a zero denominator is an empty or
	# failed experiment, not a WAF of 1.000.
	[ "$user_prog" -gt 0 ] || fail "$placement: Issued_UserIO_Flash_Program_Transaction is $user_prog (zero or negative) -- a zero denominator cannot produce a WAF measurement. This indicates the workload performed no real user writes, which is an empty/failed experiment, not a WAF of 1.000."
	derived_waf_x1000=$(python3 -c "
u, g, m = $user_prog, $gc_prog, $map_prog
print((u + g + m) * 1000 // u)
")

	echo "$placement,$serv_hot,$serv_cold,$drtw_hot,$drtw_cold,$gc_execs,$total_gc_page_movement,$derived_waf_x1000,$user_prog,$gc_prog,$map_prog,$gc_copies_h1,$gc_copies_h2,$gc_copies_h10,$gc_copies_no_ruh" >> "$ROOT/rows.csv"
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
echo "placement,requests_serviced_hot,requests_serviced_cold,device_response_time_write_hot_us,device_response_time_write_cold_us,total_gc_executions,total_gc_page_movement,derived_waf_x1000,issued_userio_flash_program_transaction,issued_gc_flash_program_transaction,issued_mapping_flash_program_transaction,gc_copies_ruh_1,gc_copies_ruh_2,gc_copies_ruh_10,gc_copies_no_ruh" > "$REGEN_DIR/results.csv"
cat "$ROOT/rows.csv" >> "$REGEN_DIR/results.csv"

echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
