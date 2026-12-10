#!/usr/bin/env bash
# GPU expert-cache capacity sweep against a real, frozen expert-routing
# capture. Writes results.csv; raw result documents (and the per-step
# steps.csv side file) go to a scratch directory (see
# examples/EXPERIMENT_METHODOLOGY.md).
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TRACE_ABS="$HERE/../../tests/kvgen/measured/routing/gate-capture.routing.jsonl"
if [ ! -f "$TRACE_ABS" ]; then
	echo "error: trace not found at $TRACE_ABS" >&2
	exit 2
fi
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex10.XXXXXX")"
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

CAPACITIES=(64 156 389 832 1664)

OUT="$ROOT/results.csv.new"
echo "gpu_cache_experts,steps_executed,expert_demands,gpu_hits,host_hits,ssd_loads,hit_ratio,mean_fetch_ns,max_fetch_ns,mean_step_ns" > "$OUT"

for cap in "${CAPACITIES[@]}"; do
	d="$ROOT/cap$cap"
	mkdir -p "$d"
	cp "$HERE/ssdconfig.xml" "$d/ssdconfig.xml"
	sed -e "s/__CAP__/$cap/" -e "s#\\.\\./\\.\\./tests/kvgen/measured/routing/gate-capture\\.routing\\.jsonl#$TRACE_ABS#" \
		"$HERE/workload_template.xml" > "$d/workload.xml"

	echo "running Gpu_Cache_Experts=$cap..." >&2
	( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
	if [ -s "$d/stderr.log" ]; then
		echo "  warning: stderr was not empty for cap=$cap -- see $d/stderr.log" >&2
		cat "$d/stderr.log" >&2
	fi

	xml="$d/workload_scenario_1.xml"
	[ -f "$xml" ] || fail "no result document ($xml) for cap=$cap"
	# MoE fields are written as child elements (<Tag>value</Tag>), not XML
	# attributes -- WriteAttributeString's name is misleading; see
	# examples/EXPERIMENT_METHODOLOGY.md §3.
	steps=$(grep -oE '<Steps_Executed>[0-9]+' "$xml" | grep -oE '[0-9]+$' || echo "")
	demands=$(grep -oE '<Expert_Demands>[0-9]+' "$xml" | grep -oE '[0-9]+$' || echo "")
	gpu_hits=$(grep -oE '<GPU_Hits>[0-9]+' "$xml" | grep -oE '[0-9]+$' || echo "")
	host_hits=$(grep -oE '<Host_Hits>[0-9]+' "$xml" | grep -oE '[0-9]+$' || echo "")
	ssd_loads=$(grep -oE '<SSD_Loads>[0-9]+' "$xml" | grep -oE '[0-9]+$' || echo "")
	mean_fetch=$(grep -oE '<Mean_Fetch_ns>[0-9.]+' "$xml" | grep -oE '[0-9.]+$' || echo "")
	max_fetch=$(grep -oE '<Max_Fetch_ns>[0-9.]+' "$xml" | grep -oE '[0-9.]+$' || echo "")
	# host_hits, gpu_hits, and ssd_loads may each legitimately be 0 (e.g. an
	# all-miss or all-hit cache point) -- only emptiness (the field never
	# being reported at all) is treated as a failure below.
	for name_val in "Steps_Executed:$steps" "Expert_Demands:$demands" "GPU_Hits:$gpu_hits" \
	                "Host_Hits:$host_hits" "SSD_Loads:$ssd_loads" \
	                "Mean_Fetch_ns:$mean_fetch" "Max_Fetch_ns:$max_fetch"; do
		[ -n "${name_val#*:}" ] || fail "missing ${name_val%%:*} in result document for cap=$cap"
	done
	[ "$((gpu_hits + ssd_loads))" -gt 0 ] || fail "GPU_Hits + SSD_Loads = 0 for cap=$cap -- zero demands were ever served, hit_ratio is undefined"
	hit_ratio=$(python3 -c "print($gpu_hits/($gpu_hits+$ssd_loads))")

	[ -f "$d/steps.csv" ] || fail "no steps.csv produced for cap=$cap"
	mean_step=$(python3 -c "
import csv
rows = list(csv.DictReader(open('$d/steps.csv')))
vals = [float(r['step_ns']) for r in rows if r.get('step_ns')]
print(sum(vals)/len(vals) if vals else '')
")
	[ -n "$mean_step" ] || fail "steps.csv for cap=$cap produced no usable step_ns values"

	echo "$cap,$steps,$demands,$gpu_hits,$host_hits,$ssd_loads,$hit_ratio,$mean_fetch,$max_fetch,$mean_step" >> "$OUT"
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
