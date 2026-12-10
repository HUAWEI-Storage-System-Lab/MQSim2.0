#!/usr/bin/env bash
# Conventional (random-overwrite, FDP-enabled and bare non-FDP) vs. ZNS
# (sequential, zone-managed, genuinely physical writes) -- 3 runs. See
# examples/EXPERIMENT_METHODOLOGY.md and this directory's README for the
# geometry and the WAF formula used below. Writes results.csv only after
# every acceptance condition below has been verified against the actual
# simulator output; raw result documents go to an isolated scratch
# directory that is never the committed example directory.
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex06.XXXXXX")"
FAIL_PRESERVE_DIR=""
cleanup () {
	if [ -n "$FAIL_PRESERVE_DIR" ]; then
		echo "FAILED -- diagnostic logs preserved at: $FAIL_PRESERVE_DIR" >&2
		return
	fi
	rm -rf "$ROOT"
}
trap cleanup EXIT

fail () {
	echo "FATAL: $1" >&2
	FAIL_PRESERVE_DIR="$ROOT"
	exit 1
}

validate_xml () {
	python3 -c "import xml.etree.ElementTree as ET, sys; ET.parse(sys.argv[1])" "$1" \
		|| fail "$1 is not well-formed XML -- the simulator's own result document is malformed or truncated."
}

get_attr () {
	# $1 = xml file, $2 = attribute name. Fails loudly if the attribute is
	# absent (a missing mandatory statistic is a failed check, not a silent 0).
	local v
	v=$(python3 -c "
import xml.etree.ElementTree as ET, sys
root = ET.parse(sys.argv[1]).getroot()
name = sys.argv[2]
for el in root.iter():
    if name in el.attrib:
        print(el.attrib[name]); sys.exit(0)
sys.exit(1)
" "$1" "$2") || fail "$1: mandatory statistic '$2' is missing from the simulator's output -- cannot score this run."
	echo "$v"
}

get_tag () {
	local v
	v=$(python3 -c "
import xml.etree.ElementTree as ET, sys
root = ET.parse(sys.argv[1]).getroot()
name = sys.argv[2]
el = root.find('.//' + name)
if el is None or el.text is None:
    sys.exit(1)
print(el.text)
" "$1" "$2") || fail "$1: mandatory element <$2> is missing from the simulator's output -- cannot score this run."
	echo "$v"
}

get_completion_counts () {
	# $1 = stdout.log path. Prints "GENERATED SERVICED" (two integers,
	# space-separated), parsed EXACTLY via regex from the simulator's own
	# completion summary line -- fails loudly if that line is missing or
	# does not match the expected format. This is a precise parse, never
	# the loose "does this substring/pattern appear somewhere" match an
	# earlier version of this script used, which could not actually tell
	# whether the specific intended request count was reached -- only
	# that generated/serviced were followed by SOME digits.
	python3 -c "
import re, sys
text = open(sys.argv[1]).read()
m = re.search(r'total requests generated: (\d+) total requests serviced:(\d+)', text)
if not m:
    sys.exit(1)
print(m.group(1), m.group(2))
" "$1" || fail "$1: the simulator's own completion summary line ('total requests generated: N total requests serviced:M') is missing or does not match the expected format."
}

require_completion_counts () {
	# $1=label $2=stdout.log $3=expected_generated $4=expected_serviced.
	# Fails unless BOTH counts match exactly -- not merely that completion
	# happened, but that the precise intended workload volume was reached,
	# neither more nor less. Captured via command substitution (not
	# `read ... < <(...)` process substitution) specifically so a failure
	# inside get_completion_counts properly aborts this script via the
	# explicit `|| exit 1` below -- a process-substitution subshell's own
	# `exit` would not otherwise propagate to the parent shell.
	local label="$1" log="$2" exp_gen="$3" exp_serv="$4" counts gen serv
	counts=$(get_completion_counts "$log") || exit 1
	read -r gen serv <<< "$counts"
	if [ "$gen" != "$exp_gen" ] || [ "$serv" != "$exp_serv" ]; then
		fail "$label: completion counts generated=$gen serviced=$serv do not exactly match the intended generated=$exp_gen serviced=$exp_serv -- not merely confirming that some numbers were printed, but that the precise intended workload was completed exactly."
	fi
}

run_one () {
	local label="$1" cfg="$2" wl="$3" d="$4"
	mkdir -p "$d"
	cp "$HERE/$cfg" "$d/ssdconfig.xml"
	cp "$HERE/$wl" "$d/workload.xml"
	echo "running $label..." >&2
	set +e
	( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
	local ec=$?
	set -e
	if [ "$ec" -ne 0 ]; then
		FAIL_PRESERVE_DIR="$ROOT"
		fail "$label run exited with status $ec (not suppressed) -- see $d/stdout.log and $d/stderr.log"
	fi
	if [ -s "$d/stderr.log" ]; then
		FAIL_PRESERVE_DIR="$ROOT"
		fail "$label run printed to stderr despite exiting 0 -- treating as a failed run, not a warning. See $d/stderr.log"
	fi
	# Confirms the completion line is present and parseable at all; the
	# PRECISE expected-value check (require_completion_counts) happens at
	# each call site below, once this arm's own intended count is known.
	get_completion_counts "$d/stdout.log" >/dev/null
	validate_xml "$d/workload_scenario_1.xml"
}

compute_waf_or_fail () {
	# $1=label $2=user $3=gc $4=map
	local label="$1" u="$2" g="$3" m="$4"
	if [ "$u" -le 0 ]; then
		fail "$label: Issued_UserIO_Flash_Program_Transaction is $u (zero or negative) -- a zero denominator cannot produce a WAF measurement. This indicates the workload performed no real user writes, which is an empty/failed experiment, not a WAF of 1.000."
	fi
	python3 -c "
u, g, m = $u, $g, $m
print((u + g + m) * 1000 // u)
"
}

# Both conventional arms share workload_conventional.xml, whose own
# <Total_Requests_To_Generate> is the single source of truth for the
# intended request count -- read directly, never hardcoded as a bare
# "30000" that could silently drift out of sync with the actual workload
# file.
conv_expected_requests=$(python3 -c "
import xml.etree.ElementTree as ET
root = ET.parse('$HERE/workload_conventional.xml').getroot()
print(root.find('.//Total_Requests_To_Generate').text)
")

# ============================================================================
# Run 1: conventional, FDP-enabled block management (gc_pressure fixture,
# unmodified) -- exercises real GC pressure on this geometry (see README).
# ============================================================================
run_one "conventional (FDP-enabled)" "ssdconfig_conventional.xml" "workload_conventional.xml" "$ROOT/conv_fdp"
require_completion_counts "conventional (FDP-enabled)" "$ROOT/conv_fdp/stdout.log" "$conv_expected_requests" "$conv_expected_requests"
conv_fdp_xml="$ROOT/conv_fdp/workload_scenario_1.xml"
conv_fdp_user=$(get_attr "$conv_fdp_xml" Issued_UserIO_Flash_Program_Transaction)
conv_fdp_gc=$(get_attr "$conv_fdp_xml" Issued_GC_Flash_Program_Transaction)
conv_fdp_map=$(get_attr "$conv_fdp_xml" Issued_Mapping_Flash_Program_Transaction)
conv_fdp_gc_execs=$(get_attr "$conv_fdp_xml" Total_GC_Executions)
conv_fdp_avg_move=$(get_attr "$conv_fdp_xml" Average_Page_Movement_For_GC)
conv_fdp_gc_movement=$(python3 -c "print(round(float('$conv_fdp_gc_execs') * float('$conv_fdp_avg_move')))")
conv_fdp_waf_x1000=$(compute_waf_or_fail "conventional (FDP-enabled)" "$conv_fdp_user" "$conv_fdp_gc" "$conv_fdp_map")
conv_fdp_drtw=$(get_tag "$conv_fdp_xml" Device_Response_Time_Write)
conv_fdp_write_count=$(get_tag "$conv_fdp_xml" Write_Request_Count)
conv_fdp_request_count=$(get_tag "$conv_fdp_xml" Request_Count)
[ "$conv_fdp_request_count" -gt 0 ] || fail "conventional (FDP-enabled): Request_Count is 0 -- empty experiment."
conv_fdp_sectors=$((conv_fdp_write_count * 8))
conv_fdp_erase_single=$(get_attr "$conv_fdp_xml" Issued_Flash_Erase_CMD)
conv_fdp_erase_multi=$(get_attr "$conv_fdp_xml" Issued_Flash_Multiplane_Erase_CMD)
conv_fdp_erase=$((conv_fdp_erase_single + conv_fdp_erase_multi))
# Write_Amplification_Valid is reported ONLY by ZoneManager::ReportResultsInXML
# (src/ssd/ZoneManager.cpp) -- a ZNS-specific attribute, never emitted for
# this conventional, non-ZNS block-management path (confirmed directly: a
# fresh run's own result document has no such attribute here). This arm's
# equivalent validity condition is the exact nonzero-denominator check
# compute_waf_or_fail already enforced above (it would have aborted this
# whole script via `fail` if $conv_fdp_user were <= 0) -- recorded here as
# "true" because that check already passed, not read from a simulator
# attribute that does not exist for this device configuration.
conv_fdp_waf_valid="true"

# ============================================================================
# Run 2: conventional, bare (non-FDP) MultiStream block management -- same
# geometry/workload/seed, only NVMeFDPEnabled toggled, isolating FDP's own
# contribution to GC pressure (see README's "What the conventional baseline
# actually is").
# ============================================================================
run_one "conventional (non-FDP)" "ssdconfig_conventional_nonfdp.xml" "workload_conventional.xml" "$ROOT/conv_nonfdp"
require_completion_counts "conventional (non-FDP)" "$ROOT/conv_nonfdp/stdout.log" "$conv_expected_requests" "$conv_expected_requests"
conv_nf_xml="$ROOT/conv_nonfdp/workload_scenario_1.xml"
conv_nf_user=$(get_attr "$conv_nf_xml" Issued_UserIO_Flash_Program_Transaction)
conv_nf_gc=$(get_attr "$conv_nf_xml" Issued_GC_Flash_Program_Transaction)
conv_nf_map=$(get_attr "$conv_nf_xml" Issued_Mapping_Flash_Program_Transaction)
conv_nf_gc_execs=$(get_attr "$conv_nf_xml" Total_GC_Executions)
conv_nf_avg_move=$(get_attr "$conv_nf_xml" Average_Page_Movement_For_GC)
conv_nf_gc_movement=$(python3 -c "print(round(float('$conv_nf_gc_execs') * float('$conv_nf_avg_move')))")
conv_nf_waf_x1000=$(compute_waf_or_fail "conventional (non-FDP)" "$conv_nf_user" "$conv_nf_gc" "$conv_nf_map")
conv_nf_drtw=$(get_tag "$conv_nf_xml" Device_Response_Time_Write)
conv_nf_write_count=$(get_tag "$conv_nf_xml" Write_Request_Count)
conv_nf_request_count=$(get_tag "$conv_nf_xml" Request_Count)
[ "$conv_nf_request_count" -gt 0 ] || fail "conventional (non-FDP): Request_Count is 0 -- empty experiment."
conv_nf_sectors=$((conv_nf_write_count * 8))
conv_nf_erase_single=$(get_attr "$conv_nf_xml" Issued_Flash_Erase_CMD)
conv_nf_erase_multi=$(get_attr "$conv_nf_xml" Issued_Flash_Multiplane_Erase_CMD)
conv_nf_erase=$((conv_nf_erase_single + conv_nf_erase_multi))
# See the identical comment on conv_fdp_waf_valid above:
# Write_Amplification_Valid does not exist for this non-ZNS path; "true"
# here reflects compute_waf_or_fail's own already-passed nonzero-denominator
# check, not a simulator-reported attribute.
conv_nf_waf_valid="true"

# Controlled comparison: all three arms run the SAME logical write volume
# (same workload.xml request sizes/counts across conv_fdp vs conv_nonfdp;
# zns's own, separately-derived write-op volume -- see below -- is
# required to match too). A silent divergence here would mean the three
# arms are no longer measuring the same experiment, which would make any
# WAF/latency comparison between them meaningless.
[ "$conv_fdp_sectors" -eq "$conv_nf_sectors" ] || \
	fail "logical_sectors_written diverges between conventional(FDP)=$conv_fdp_sectors and conventional(non-FDP)=$conv_nf_sectors -- same workload.xml was expected to produce the same logical write volume in both arms."

# ============================================================================
# Run 3: ZNS, genuinely physical scripted writes (Zone_Mgmt_Script_Physical_
# Writes=true) -- see README for why this flag is required for every WRITE
# run in the script (not only a leading one -- generalized in IOFlowZNS.cpp)
# to reach real NAND instead of ZoneManager bookkeeping alone.
# ============================================================================
run_one "zns" "ssdconfig_zns.xml" "workload_zns.xml" "$ROOT/zns"
zns_xml="$ROOT/zns/workload_scenario_1.xml"
zns_user=$(get_attr "$zns_xml" Issued_UserIO_Flash_Program_Transaction)
zns_gc=$(get_attr "$zns_xml" Issued_GC_Flash_Program_Transaction)
zns_map=$(get_attr "$zns_xml" Issued_Mapping_Flash_Program_Transaction)
zns_waf_x1000=$(compute_waf_or_fail "zns" "$zns_user" "$zns_gc" "$zns_map")
# Cross-check against the simulator's own Write_Amplification_Valid attribute
# (new this round, src/ssd/ZoneManager.cpp): must agree with this script's own
# independent zero-denominator check above, since both ultimately test the
# same condition (Issued_UserIO_Flash_Program_Transaction > 0).
zns_waf_valid=$(get_attr "$zns_xml" Write_Amplification_Valid)
[ "$zns_waf_valid" = "true" ] || fail "zns: simulator itself reports Write_Amplification_Valid=$zns_waf_valid -- disagrees with this script's own nonzero-denominator check, which should be impossible; treating as a verification failure rather than trusting either value alone."
# derived_waf_x1000 == 1000 is an INTEGER-TRUNCATED figure
# ((u+g+m)*1000 // u): a nonzero g+m smaller than u/1000 would ALSO
# truncate to 1000 and look identical to exact unity. The only
# mathematically exact proof that WAF is exactly 1.000 (not merely
# "rounds to 1.000") is that GC and mapping issued ZERO physical program
# transactions of their own -- checked directly here, never inferred from
# the rounded derived_waf_x1000 figure alone.
[ "$zns_gc" -eq 0 ] || fail "zns: Issued_GC_Flash_Program_Transaction=$zns_gc (expected exactly 0 for host-managed sequential writes) -- WAF cannot be claimed as exactly 1.000 with nonzero GC writes, regardless of what the truncated derived_waf_x1000 figure shows."
[ "$zns_map" -eq 0 ] || fail "zns: Issued_Mapping_Flash_Program_Transaction=$zns_map (expected exactly 0 -- ZNS's host-managed sequential writes should need no separate mapping-table flash writes) -- WAF cannot be claimed as exactly 1.000 with nonzero mapping writes, regardless of what the truncated derived_waf_x1000 figure shows."
zns_resets=$(get_attr "$zns_xml" Total_Zone_Resets)
zns_gc_execs=$(get_attr "$zns_xml" Total_GC_Executions)
zns_total_zones=$(get_attr "$zns_xml" Total_Zones)
zns_seq_violations=$(get_attr "$zns_xml" Sequential_Write_Violations)
zns_boundary_violations=$(get_attr "$zns_xml" Zone_Boundary_Violations)
zns_full=$(get_attr "$zns_xml" FULL)
zns_empty=$(get_attr "$zns_xml" EMPTY)
zns_imp_open=$(get_attr "$zns_xml" IMP_OPEN)
zns_erase_single=$(get_attr "$zns_xml" Issued_Flash_Erase_CMD)
zns_erase_multi=$(get_attr "$zns_xml" Issued_Flash_Multiplane_Erase_CMD)
zns_erase=$((zns_erase_single + zns_erase_multi))

[ "$zns_seq_violations" -eq 0 ] || fail "zns: Sequential_Write_Violations=$zns_seq_violations -- the scripted write sequence is not a valid ZNS workload."
[ "$zns_boundary_violations" -eq 0 ] || fail "zns: Zone_Boundary_Violations=$zns_boundary_violations -- the scripted write sequence is not a valid ZNS workload."
# This example's own workload specifically cycles the same zone through
# fill/reset/refill EXACTLY three times (see README's "Experimental
# setup") -- required to be exactly 3, not merely ">= 3": a workload or
# scheduling regression that caused an extra, unintended reset should be
# caught here, not accepted as "still at least as many resets as before."
[ "$zns_resets" -eq 3 ] || fail "zns: Total_Zone_Resets=$zns_resets (expected exactly 3 -- this example's own workload design cycles one zone through fill/reset/refill exactly three times, not more, not fewer)."
# ZNS zone reset triggers a real, deferred physical erase
# (FlashBlockManagerZNS::ResetZone) instead of the old idealized instant
# return-to-pool -- a logical reset with zero physical erase commands would
# mean the deferred-erase model regressed back to that idealized behavior,
# not a genuinely-reclaiming zone reset.
[ "$zns_erase" -gt 0 ] || fail "zns: issued 3 logical zone resets (Total_Zone_Resets=3) but zero physical erase commands (Issued_Flash_Erase_CMD+Issued_Flash_Multiplane_Erase_CMD=$zns_erase) -- a zone reset must trigger a real physical erase, not merely update logical zone-manager bookkeeping."

# Logical sectors written is derived from this run's OWN workload.xml script
# (the number of WRITE ops and their sizes), never assumed as a constant --
# and is reported only once the run is confirmed to have serviced exactly
# that many script requests with zero violations.
zns_expected_write_ops=$(python3 -c "
import xml.etree.ElementTree as ET
root = ET.parse('$ROOT/zns/workload.xml').getroot()
print(sum(1 for op in root.iter('Op') if op.find('Op_Kind').text == 'WRITE'))
")
zns_sectors=$(python3 -c "
import xml.etree.ElementTree as ET
root = ET.parse('$ROOT/zns/workload.xml').getroot()
total = 0
for op in root.iter('Op'):
    if op.find('Op_Kind').text == 'WRITE':
        total += int(op.find('Sectors').text)
print(total)
")
require_completion_counts "zns" "$ROOT/zns/stdout.log" "0" "$zns_expected_write_ops"

# Controlled comparison, completed: zns's own independently-derived logical
# write volume must match both conventional arms' (already cross-checked
# against each other above) -- all three arms measure the identical
# logical write volume, only the placement/management policy differs.
[ "$zns_sectors" -eq "$conv_fdp_sectors" ] || \
	fail "logical_sectors_written diverges between zns=$zns_sectors and conventional=$conv_fdp_sectors -- the three arms were expected to write the identical logical volume."

# Preserve the actual raw evidence (config, workload, the simulator's own
# generated result document, stdout, stderr) for these three canonical
# runs -- not just the derived numbers above -- so it can be inspected
# directly, independent of anything this script computed from it. Written
# to _regenerated/ like everything else this script produces (gitignored,
# disposable, never the committed example directory); this happens AFTER
# every check above has already passed, so this evidence corresponds to
# three fully-validated runs, not a failed or partial attempt (a failed
# run's own raw logs are separately preserved at $ROOT -- see cleanup()).
EVIDENCE_DIR="$HERE/_regenerated/canonical_run_evidence"
rm -rf "$EVIDENCE_DIR"
for run in conv_fdp conv_nonfdp zns; do
	mkdir -p "$EVIDENCE_DIR/$run"
	cp "$ROOT/$run/ssdconfig.xml" "$ROOT/$run/workload.xml" "$ROOT/$run/workload_scenario_1.xml" \
	   "$ROOT/$run/stdout.log" "$ROOT/$run/stderr.log" "$EVIDENCE_DIR/$run/"
done
echo "preserved raw evidence (ssdconfig.xml, workload.xml, workload_scenario_1.xml, stdout.log, stderr.log) for all three canonical runs under $EVIDENCE_DIR"

echo "config,logical_sectors_written,total_gc_executions,total_gc_page_movement,derived_waf_x1000,device_response_time_write_us,total_zone_resets,total_zones,zones_full,zones_empty,zones_imp_open,issued_userio_program_tr,issued_gc_program_tr,issued_mapping_program_tr,issued_flash_erase_cmd,issued_flash_erase_cmd_single_plane,issued_flash_erase_cmd_multiplane,write_amplification_valid" > "$ROOT/results.csv.new"
echo "conventional_fdp,$conv_fdp_sectors,$conv_fdp_gc_execs,$conv_fdp_gc_movement,$conv_fdp_waf_x1000,$conv_fdp_drtw,,,,,,$conv_fdp_user,$conv_fdp_gc,$conv_fdp_map,$conv_fdp_erase,$conv_fdp_erase_single,$conv_fdp_erase_multi,$conv_fdp_waf_valid" >> "$ROOT/results.csv.new"
echo "conventional_nonfdp,$conv_nf_sectors,$conv_nf_gc_execs,$conv_nf_gc_movement,$conv_nf_waf_x1000,$conv_nf_drtw,,,,,,$conv_nf_user,$conv_nf_gc,$conv_nf_map,$conv_nf_erase,$conv_nf_erase_single,$conv_nf_erase_multi,$conv_nf_waf_valid" >> "$ROOT/results.csv.new"
echo "zns,$zns_sectors,$zns_gc_execs,0,$zns_waf_x1000,,$zns_resets,$zns_total_zones,$zns_full,$zns_empty,$zns_imp_open,$zns_user,$zns_gc,$zns_map,$zns_erase,$zns_erase_single,$zns_erase_multi,$zns_waf_valid" >> "$ROOT/results.csv.new"

# All acceptance conditions passed. Written to a dedicated, untracked
# _regenerated/ directory -- NEVER to the committed results.csv directly;
# only tests/build/update_example_reference.py --confirm may replace the
# committed reference, and only after its own semantic check passes.
REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$ROOT/results.csv.new" "$REGEN_DIR/results.csv"
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
