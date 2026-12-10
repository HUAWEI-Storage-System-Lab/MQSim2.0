#!/usr/bin/env bash
# Conventional hybrid pSLC-cache/native/fold-back write-volume sweep (the
# accepted experiment behind IPS Figure 5(a)'s conventional baseline --
# see README.md's scoping constraint: MQSim implements only this
# conventional design, never IPS's own in-place reprogramming).
#
# Re-runs, self-contained, the exact accepted configuration and volume/seed
# points from this example's own original study (see reference_campaign/):
# same pSLC parameters, same
# tests/storage/fixtures/gc_pressure-derived geometry, same five write
# volumes, same two seeds, ten runs total. Writes results.csv. Raw result
# documents go to a scratch directory outside the repository (see
# examples/EXPERIMENT_METHODOLOGY.md), same convention as every other
# baseline example.
#
# ssdconfig.xml and workload.xml (the single committed quick-demo pair,
# v=6000/seed=6533) are NEVER modified by this script -- this script instead
# drives workload_template.xml to produce the sweep, exactly as Example 01's
# run_experiment.sh drives its own workload_template.xml.
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex12.XXXXXX")"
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

if [ ! -x "$BIN" ]; then
	echo "error: '$BIN' is not an executable MQSim binary" >&2
	exit 2
fi

BIN_SHA256="$(shasum -a 256 "$BIN" | cut -d' ' -f1)"
CONFIG_SHA256="$(shasum -a 256 "$HERE/ssdconfig.xml" | cut -d' ' -f1)"

echo "MQSim binary:  $BIN"
echo "  sha256: $BIN_SHA256"
echo "ssdconfig.xml sha256: $CONFIG_SHA256"
echo

# The exact accepted sweep points (see reference_campaign/): write volume
# (Total_Requests_To_Generate) at a fixed pSLC config/geometry, 2 seeds per
# point -- 6533 is the shared gc_pressure fixture's own default seed, 9001
# was added by that study to report seed-to-seed variance.
VOLUMES=(1200 6000 12000 20000 30000)
SEEDS=(6533 9001)

OUT="$ROOT/results.csv.new"
{
	echo "# binary_sha256=$BIN_SHA256"
	echo "# ssdconfig_sha256=$CONFIG_SHA256"
	echo "write_volume_requests,seed,requests_generated,requests_serviced,total_gc_executions,total_wl_executions,pslc_host_writes,pslc_native_bypass_writes,pslc_max_occupancy_percent,foldback_victims,foldback_pages_read,foldback_pages_written,pslc_blocks_reclaimed,pslc_erase_count,issued_userio_flash_program_transaction,issued_gc_flash_program_transaction,issued_mapping_flash_program_transaction"
} > "$OUT"

for v in "${VOLUMES[@]}"; do
	for s in "${SEEDS[@]}"; do
		d="$ROOT/v${v}_s${s}"
		mkdir -p "$d"
		cp "$HERE/ssdconfig.xml" "$d/ssdconfig.xml"
		sed -e "s/__SEED__/$s/" -e "s/__REQUESTS__/$v/" "$HERE/workload_template.xml" > "$d/workload.xml"

		echo "running write_volume=$v seed=$s ..." >&2
		set +e
		( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
		rc=$?
		set -e
		if [ "$rc" -ne 0 ]; then
			echo "FATAL: MQSim exited $rc for v=$v s=$s -- see $d/stdout.log / $d/stderr.log" >&2
			exit 1
		fi
		if [ -s "$d/stderr.log" ]; then
			echo "FATAL: unexpected stderr for v=$v s=$s:" >&2
			cat "$d/stderr.log" >&2
			exit 1
		fi

		gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || true)
		serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || true)
		if [ -z "$gen" ] || [ -z "$serv" ]; then
			echo "FATAL: could not parse generated/serviced counts from stdout for v=$v s=$s" >&2
			exit 1
		fi
		if [ "$gen" != "$serv" ] || [ "$gen" != "$v" ]; then
			echo "FATAL: accounting mismatch for v=$v s=$s: generated=$gen serviced=$serv (expected both = $v)" >&2
			exit 1
		fi

		xml="$d/workload_scenario_1.xml"
		if [ ! -f "$xml" ]; then
			echo "FATAL: no result document produced for v=$v s=$s" >&2
			exit 1
		fi

		field() { grep -o "$1=\"[^\"]*\"" "$xml" | head -1 | sed -E "s/$1=\"([^\"]*)\"/\\1/"; }

		gc=$(field Total_GC_Executions)
		wl=$(field Total_WL_Executions)
		[ -n "$gc" ] || fail "missing Total_GC_Executions in result document for v=$v s=$s"
		[ -n "$wl" ] || fail "missing Total_WL_Executions in result document for v=$v s=$s"
		hw=$(field PSLC_Host_Writes); hw=${hw:-0}
		bypass=$(field PSLC_Native_Bypass_Writes); bypass=${bypass:-0}
		occ=$(field PSLC_Max_Occupancy_Percent); occ=${occ:-0}
		fv=$(field Foldback_Victims); fv=${fv:-0}
		fpr=$(field Foldback_Pages_Read)
		fpw=$(field Foldback_Pages_Written)
		[ -n "$fpr" ] || fail "missing Foldback_Pages_Read in result document for v=$v s=$s"
		[ -n "$fpw" ] || fail "missing Foldback_Pages_Written in result document for v=$v s=$s"
		recl=$(field PSLC_Blocks_Reclaimed); recl=${recl:-0}
		erase=$(field PSLC_Erase_Count); erase=${erase:-0}
		userio_tr=$(field Issued_UserIO_Flash_Program_Transaction); userio_tr=${userio_tr:-0}
		gc_tr=$(field Issued_GC_Flash_Program_Transaction)
		[ -n "$gc_tr" ] || fail "missing Issued_GC_Flash_Program_Transaction in result document for v=$v s=$s"
		map_tr=$(field Issued_Mapping_Flash_Program_Transaction); map_tr=${map_tr:-0}

		# Fold-back is completion-based accounting (see README.md): a fold-back
		# page copy is only counted "written" once its program transaction
		# completes, not when it is issued. Foldback_Pages_Read counts the
		# same copy at issuance instead, so the two are equal only when no
		# fold-back copy is still in flight at the end of the run -- i.e.
		# zero pending fold-back work. This is checked here, not merely
		# asserted in prose.
		if [ "$fpr" != "$fpw" ]; then
			echo "FATAL: Foldback_Pages_Read ($fpr) != Foldback_Pages_Written ($fpw) for v=$v s=$s -- fold-back work pending at run end, not zero as expected" >&2
			exit 1
		fi
		# Every GC_WL-tagged program transaction in this regime is a fold-back
		# page copy, never ordinary block GC or wear-leveling -- both of those
		# share the same transaction tag as fold-back, so both must be checked
		# directly, not assumed, since the overhead ratio below depends on it.
		if [ "$gc" != "0" ]; then
			echo "FATAL: Total_GC_Executions=$gc (expected 0) for v=$v s=$s -- conventional block GC fired, which this sweep's fold-back-only overhead reading does not account for" >&2
			exit 1
		fi
		if [ "$wl" != "0" ]; then
			echo "FATAL: Total_WL_Executions=$wl (expected 0) for v=$v s=$s -- conventional wear-leveling fired, which this sweep's fold-back-only overhead reading does not account for" >&2
			exit 1
		fi
		if [ "$gc_tr" != "$fpw" ]; then
			echo "FATAL: Issued_GC_Flash_Program_Transaction ($gc_tr) != Foldback_Pages_Written ($fpw) for v=$v s=$s -- GC-sourced programs no longer attributable to fold-back alone" >&2
			exit 1
		fi

		echo "$v,$s,$gen,$serv,$gc,$wl,$hw,$bypass,$occ,$fv,$fpr,$fpw,$recl,$erase,$userio_tr,$gc_tr,$map_tr" >> "$OUT"
	done
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
echo
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
