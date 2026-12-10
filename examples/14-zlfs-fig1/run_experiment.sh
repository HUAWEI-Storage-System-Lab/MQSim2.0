#!/usr/bin/env bash
# Z-LFS Figure 1-inspired throughput sweep.
#
#   ./run_experiment.sh /path/to/MQSim smoke   -- a few seconds, correctness only
#   ./run_experiment.sh /path/to/MQSim full    -- the full 45-point matrix (slow, see README)
#
# Writes results to _regenerated/results_smoke.csv (6 rows: 2 workloads x
# 3 zone counts) or _regenerated/results_full.csv (45 rows: 5 workloads x
# 9 zone counts), named by mode so a caller (or a semantic checker) can
# never mistake one matrix for the other -- never overwrites the committed
# reference results.csv, and never writes into the committed example
# directory at all; see docs/EXAMPLE_VERIFICATION.md. Each invocation uses
# a fresh, isolated scratch directory that is removed on exit -- this is
# NOT resumable across invocations (an earlier draft of this comment
# incorrectly claimed it was; no completed-run cache persists between
# runs, by design, so a single "full" run genuinely completes all 45
# configurations in one invocation).
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim [smoke|full]}"
MODE="${2:-smoke}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SCRATCH="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex14.XXXXXX")"
cleanup () {
	local rc=$?
	if [ "$rc" -ne 0 ]; then
		echo "FAILED (exit $rc) -- diagnostic logs preserved at: $SCRATCH" >&2
	else
		rm -rf "$SCRATCH"
	fi
}
trap cleanup EXIT

if [ ! -x "$BIN" ]; then
	echo "error: '$BIN' is not an executable MQSim binary" >&2
	exit 2
fi

if [ "$MODE" = "smoke" ]; then
	WORKLOADS=(write_4k read_4k)
	ZONE_COUNTS=(1 4 16)
elif [ "$MODE" = "full" ]; then
	WORKLOADS=(write_4k write_128k write_2m read_4k read_128k)
	ZONE_COUNTS=(1 2 4 8 16 32 64 128 256)
else
	echo "error: mode must be 'smoke' or 'full', got '$MODE'" >&2
	exit 2
fi

BIN_SHA256="$(shasum -a 256 "$BIN" | cut -d' ' -f1)"
echo "MQSim binary: $BIN"
echo "  sha256: $BIN_SHA256"
echo "mode: $MODE (${#WORKLOADS[@]} workloads x ${#ZONE_COUNTS[@]} zone counts)"
echo

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
OUT_CSV="$REGEN_DIR/results_${MODE}.csv"
{
	echo "# binary_sha256=$BIN_SHA256"
	echo "run_id,workload,mode,n_zones,n_zones_observed,total_generated,total_serviced,issued_userio_program_tr,issued_userio_read_tr,lifetime_seconds,bytes_transferred,bandwidth_bps,channels_engaged_count,elapsed_wallclock_s"
} > "$OUT_CSV"

field() { grep -o "$1=\"[^\"]*\"" "$2" | head -1 | sed -E "s#$1=\"([^\"]*)\"#\\1#"; }
elem()  { grep -o "<$1>[^<]*</$1>" "$2" | head -1 | sed -E "s#<$1>([^<]*)</$1>#\\1#"; }

for wname in "${WORKLOADS[@]}"; do
	case "$wname" in
		read_*) mode=read; ssdconfig="$HERE/ssdconfig_read.xml" ;;
		*)      mode=write; ssdconfig="$HERE/ssdconfig.xml" ;;
	esac
	for n in "${ZONE_COUNTS[@]}"; do
		run_id="${wname}_n${n}"
		d="$SCRATCH/$run_id"
		mkdir -p "$d"
		cp "$ssdconfig" "$d/ssdconfig.xml"
		python3 "$HERE/gen_workload.py" --workload "$wname" --n-zones "$n" --out "$d/workload.xml"

		echo "running $run_id ..." >&2
		set +e
		t0=$(date +%s)
		( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
		rc=$?
		t1=$(date +%s)
		set -e
		if [ "$rc" -ne 0 ]; then
			echo "FATAL: MQSim exited $rc for $run_id -- see $d/stdout.log / $d/stderr.log" >&2
			exit 1
		fi
		if [ -s "$d/stderr.log" ]; then
			echo "FATAL: unexpected stderr for $run_id:" >&2
			cat "$d/stderr.log" >&2
			exit 1
		fi

		gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$')
		serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$')
		if [ "$gen" != "$serv" ]; then
			echo "FATAL: generated ($gen) != serviced ($serv) for $run_id" >&2
			exit 1
		fi

		xml="$d/workload_scenario_1.xml"
		if [ ! -f "$xml" ]; then
			echo "FATAL: no result document produced for $run_id" >&2
			exit 1
		fi
		if ! python3 -c "import xml.etree.ElementTree as ET, sys; ET.parse(sys.argv[1])" "$xml"; then
			echo "FATAL: $xml is not well-formed XML for $run_id" >&2
			exit 1
		fi

		seq_viol=$(field Sequential_Write_Violations "$xml"); seq_viol=${seq_viol:-0}
		bnd_viol=$(field Zone_Boundary_Violations "$xml"); bnd_viol=${bnd_viol:-0}
		if [ "$seq_viol" != "0" ] || [ "$bnd_viol" != "0" ]; then
			echo "FATAL: ZNS violation(s) for $run_id -- Sequential_Write_Violations=$seq_viol Zone_Boundary_Violations=$bnd_viol" >&2
			exit 1
		fi

		n_obs=$(field Max_Concurrent_Active_Zones_Observed "$xml"); n_obs=${n_obs:-0}
		prog_tr=$(field Issued_UserIO_Flash_Program_Transaction "$xml"); prog_tr=${prog_tr:-0}
		read_tr=$(field Issued_UserIO_Flash_Read_Transaction "$xml"); read_tr=${read_tr:-0}
		lifetime=$(elem Lifetime_Seconds "$xml")
		bytes_xfer=$(elem Bytes_Transferred "$xml")
		bw=$(elem Bandwidth "$xml")

		if [ "$mode" = "write" ] && [ "$prog_tr" = "0" ]; then
			echo "FATAL: zero physical program transactions for a WRITE run ($run_id)" >&2
			exit 1
		fi
		if [ "$mode" = "read" ] && [ "$read_tr" = "0" ]; then
			echo "FATAL: zero physical read transactions for a READ run ($run_id)" >&2
			exit 1
		fi

		channels=$(grep -oE 'User_(Write|Read)_TR_Queue@[0-9]+@[0-9]+@HIGH" No_Of_Transactions_Enqueued="[1-9][0-9]*"' "$xml" \
			| grep -oE '@[0-9]+@' | sort -u | wc -l | tr -d ' ')

		echo "$run_id,$wname,$mode,$n,$n_obs,$gen,$serv,$prog_tr,$read_tr,$lifetime,$bytes_xfer,$bw,$channels,$((t1 - t0))" >> "$OUT_CSV"
	done
done

echo
echo "wrote $OUT_CSV (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
if [ "$MODE" = "full" ]; then
	echo "compare against the committed reference: results.csv"
fi
