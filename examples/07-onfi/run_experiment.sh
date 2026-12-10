#!/usr/bin/env bash
# 2 geometries (4 LUNs/channel vs 1 LUN/channel) x 2 addressing modes
# (Conventional vs SCA) x 2 workload intensities (queue depth 1 vs 32) = 8
# runs. Writes results.csv; raw result documents go to a scratch
# directory (see examples/EXPERIMENT_METHODOLOGY.md).
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex07.XXXXXX")"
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
echo "geometry,mode,queue_depth,requests_generated,requests_serviced,device_response_time_us" > "$OUT"

for geom in 4lun 1lun; do
	for mode in sca conventional; do
		for intensity in qd1 qd32; do
			qd=1; [ "$intensity" = "qd32" ] && qd=32
			d="$ROOT/${geom}_${mode}_${intensity}"
			mkdir -p "$d"
			cp "$HERE/ssdconfig_${geom}_${mode}.xml" "$d/ssdconfig.xml"
			cp "$HERE/workload_${geom}_${intensity}.xml" "$d/workload.xml"

			echo "running $geom / $mode / $intensity..." >&2
			( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
			if [ -s "$d/stderr.log" ]; then
				echo "  warning: stderr was not empty for $geom/$mode/$intensity -- see $d/stderr.log" >&2
			fi

			gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
			serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || echo "")
			[ -n "$gen" ] && [ -n "$serv" ] || fail "missing request-count stats in stdout.log for $geom/$mode/$intensity -- see $d/stdout.log"
			[ "$gen" = "$serv" ] || fail "generated ($gen) != serviced ($serv) for $geom/$mode/$intensity"

			xml="$d/workload_scenario_1.xml"
			[ -f "$xml" ] || fail "no result document ($xml) for $geom/$mode/$intensity"
			drt=$(grep -oE '<Device_Response_Time>[0-9.]+' "$xml" | head -1 | grep -oE '[0-9.]+$' || echo "")
			[ -n "$drt" ] || fail "missing <Device_Response_Time> in result document for $geom/$mode/$intensity"

			echo "$geom,$mode,$qd,$gen,$serv,$drt" >> "$OUT"
		done
	done
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
