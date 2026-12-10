#!/usr/bin/env bash
# pSLC-on vs. pSLC-off, each at a short burst (no fold-back) and a sustained
# workload (real fold-back) -- 4 runs -- plus a capacity-probe pair (0%
# occupancy, Enabled_Preconditioning=true) used only to read back
# Usable_Logical_Page_Capacity for the capacity-calibration disclosure. See
# examples/EXPERIMENT_METHODOLOGY.md and this directory's README for why the
# probe pair is kept separate from the real runs. Writes results.csv and
# capacity_calibration.txt; raw result documents go to a scratch directory.
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex04.XXXXXX")"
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

get_tag () { grep -oE "<$2>[^<]*</$2>" "$1" | head -1 | sed -E "s/<$2>(.*)<\/$2>/\1/"; }
get_attr () { grep -oE "$2=\"[^\"]*\"" "$1" | head -1 | sed -E "s/$2=\"(.*)\"/\1/"; }

run_one () {
	local cfg="$1" wl="$2" d="$3"
	mkdir -p "$d"
	cp "$HERE/$cfg" "$d/ssdconfig.xml"
	cp "$HERE/$wl" "$d/workload.xml"
	set +e
	( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
	local rc=$?
	set -e
	if [ "$rc" -ne 0 ]; then
		echo "FATAL: MQSim exited $rc for $d -- see $d/stdout.log / $d/stderr.log" >&2
		exit 1
	fi
}

echo "== capacity probes (0% occupancy, Enabled_Preconditioning=true; used only to read back capacity) ==" >&2
run_one "ssdconfig_pslc_on_probe.xml"  "workload_probe.xml" "$ROOT/probe_on"
run_one "ssdconfig_pslc_off_probe.xml" "workload_probe.xml" "$ROOT/probe_off"

prov="$ROOT/probe_on/workload_scenario_1.xml"
provoff="$ROOT/probe_off/workload_scenario_1.xml"
[ -f "$prov" ] || fail "no result document ($prov) for the pslc-on capacity probe"
[ -f "$provoff" ] || fail "no result document ($provoff) for the pslc-off capacity probe"
cap_on_blocks=$(get_attr "$prov" Resolved_Blocks_Per_Plane)
cap_on_hvp=$(get_attr "$prov" Host_Visible_Capacity_Pages)
cap_on_ulpc=$(get_attr "$prov" Usable_Logical_Page_Capacity)
cap_off_ulpc=$(get_attr "$provoff" Usable_Logical_Page_Capacity)
[ -n "$cap_on_blocks" ] || fail "missing Resolved_Blocks_Per_Plane in pslc-on capacity probe"
[ -n "$cap_on_hvp" ] || fail "missing Host_Visible_Capacity_Pages in pslc-on capacity probe"
[ -n "$cap_on_ulpc" ] || fail "missing Usable_Logical_Page_Capacity in pslc-on capacity probe"
[ -n "$cap_off_ulpc" ] || fail "missing Usable_Logical_Page_Capacity in pslc-off capacity probe"

CAL_OUT="$ROOT/capacity_calibration.txt.new"
{
	echo "# Capacity calibration (see README for interpretation)"
	echo "# pSLC-on config: Overprovisioning_Ratio=0.30 (required for pSLC feasibility on this geometry)"
	echo "pslc_on.Resolved_Blocks_Per_Plane=$cap_on_blocks"
	echo "pslc_on.Host_Visible_Capacity_Pages=$cap_on_hvp"
	echo "pslc_on.Usable_Logical_Page_Capacity=$cap_on_ulpc"
	echo "# pSLC-off config: Overprovisioning_Ratio=0.30 (matched to pSLC-on's own ratio)"
	echo "pslc_off.Usable_Logical_Page_Capacity=$cap_off_ulpc"
} > "$CAL_OUT"
cat "$CAL_OUT" >&2

OUT="$ROOT/results.csv.new"
echo "config,workload,requests_generated,requests_serviced,device_response_time_write_us,iops_write,lifetime_seconds,workload_window_seconds,device_response_time_us,iops_workload_window,implied_concurrency,total_gc_executions,pslc_host_writes,pslc_native_bypass_writes,pslc_max_occupancy_percent,foldback_victims,foldback_pages_read,foldback_pages_written,pslc_blocks_reclaimed,pslc_erase_count" > "$OUT"

for config in on off; do
	for workload in burst sustained; do
		d="$ROOT/${config}_${workload}"
		echo "running pslc_${config} / ${workload}..." >&2
		run_one "ssdconfig_pslc_${config}.xml" "workload_${workload}.xml" "$d"
		if [ -s "$d/stderr.log" ]; then
			echo "  warning: stderr was not empty for pslc_${config}/${workload} -- see $d/stderr.log" >&2
			cat "$d/stderr.log" >&2
		fi

		gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
		serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
		[ -n "$gen" ] && [ -n "$serv" ] || fail "missing request-count stats in stdout.log for pslc_${config}/${workload} -- see $d/stdout.log"
		[ "$gen" = "$serv" ] || fail "generated ($gen) != serviced ($serv) for pslc_${config}/${workload}"

		xml="$d/workload_scenario_1.xml"
		[ -f "$xml" ] || fail "no result document ($xml) for pslc_${config}/${workload}"
		drtw=$(get_tag "$xml" Device_Response_Time_Write)
		iopsw=$(get_tag "$xml" IOPS_Write)
		gc=$(get_attr "$xml" Total_GC_Executions)
		lifetime=$(get_tag "$xml" Lifetime_Seconds)
		wwsec=$(get_tag "$xml" Workload_Window_Seconds)
		drt=$(get_tag "$xml" Device_Response_Time)
		iopsww=$(get_tag "$xml" IOPS_Workload_Window)
		for name_val in "Device_Response_Time_Write:$drtw" "IOPS_Write:$iopsw" "Total_GC_Executions:$gc" \
		                "Lifetime_Seconds:$lifetime" "Workload_Window_Seconds:$wwsec" \
		                "Device_Response_Time:$drt" "IOPS_Workload_Window:$iopsww"; do
			[ -n "${name_val#*:}" ] || fail "missing ${name_val%%:*} in result document for pslc_${config}/${workload}"
		done
		# Little's Law sanity check (see README's "IOPS, queue depth, and
		# measurement interval"): implied concurrency from the WINDOW-scoped
		# throughput and the aggregate per-request latency, not from the
		# lifetime-averaged IOPS, which is diluted by this flow's own
		# fixed-cost idle tail (see README for why).
		concurrency=$(python3 -c "print(round(float('$iopsww') * float('$drt') / 1e6, 2))")

		if [ "$config" = "on" ]; then
			hw=$(get_attr "$xml" PSLC_Host_Writes)
			bypass=$(get_attr "$xml" PSLC_Native_Bypass_Writes)
			occ=$(get_attr "$xml" PSLC_Max_Occupancy_Percent)
			fv=$(get_attr "$xml" Foldback_Victims)
			fpr=$(get_attr "$xml" Foldback_Pages_Read)
			fpw=$(get_attr "$xml" Foldback_Pages_Written)
			recl=$(get_attr "$xml" PSLC_Blocks_Reclaimed)
			erase=$(get_attr "$xml" PSLC_Erase_Count)
		else
			hw=""; bypass=""; occ=""; fv=""; fpr=""; fpw=""; recl=""; erase=""
		fi

		echo "pslc_${config},${workload},${gen},${serv},${drtw},${iopsw},${lifetime},${wwsec},${drt},${iopsww},${concurrency},${gc},${hw},${bypass},${occ},${fv},${fpr},${fpw},${recl},${erase}" >> "$OUT"
	done
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
mv "$CAL_OUT" "$REGEN_DIR/capacity_calibration.txt"
echo "wrote $REGEN_DIR/results.csv and $REGEN_DIR/capacity_calibration.txt (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
