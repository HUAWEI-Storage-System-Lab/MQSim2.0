#!/usr/bin/env bash
# Trace-replay-depth sweep: how does the KV radix-cache's own block-lifecycle
# accounting (references, hits, writes, evictions) change as more of the same
# MOONCAKE conversation trace is replayed? Writes results.csv; raw result
# documents go to a scratch directory outside the repository (see
# examples/EXPERIMENT_METHODOLOGY.md), same convention as every other
# baseline example.
#
# The committed ssdconfig.xml/workload.xml (Limit=5) are NEVER modified by
# this script -- they remain the single-command example the README's own
# quick-start documents. This script instead drives workload_template.xml
# (identical content, Block_Tokens/Trace/Limit parameterized) to produce the
# sweep, exactly as Example 01's run_experiment.sh drives its own
# workload_template.xml for the queue-depth sweep.
set -euo pipefail

BIN="${1:?usage: run_experiment.sh /path/to/MQSim}"
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TRACE="$(cd "$HERE/../../tests/kvgen/traces" && pwd)/conversation_trace.jsonl"
ROOT="$(mktemp -d "${TMPDIR:-/tmp}/mqsim-ex09.XXXXXX")"
cleanup () {
	local rc=$?
	if [ "$rc" -ne 0 ]; then
		echo "FAILED (exit $rc) -- diagnostic logs preserved at: $ROOT" >&2
	else
		rm -rf "$ROOT"
	fi
}
trap cleanup EXIT

if [ ! -x "$BIN" ]; then
	echo "error: '$BIN' is not an executable MQSim binary" >&2
	exit 2
fi
if [ ! -f "$TRACE" ]; then
	echo "error: trace not found at $TRACE" >&2
	exit 2
fi

BIN_SHA256="$(shasum -a 256 "$BIN" | cut -d' ' -f1)"
TRACE_SHA256="$(shasum -a 256 "$TRACE" | cut -d' ' -f1)"
CONFIG_SHA256="$(shasum -a 256 "$HERE/ssdconfig.xml" | cut -d' ' -f1)"

echo "MQSim binary:  $BIN"
echo "  sha256: $BIN_SHA256"
echo "Trace:         $TRACE"
echo "  sha256: $TRACE_SHA256"
echo "ssdconfig.xml sha256: $CONFIG_SHA256"
echo

# Limit=5 matches the committed single-command example exactly (the first
# sweep point should reproduce it). Limit=40 (the full trace) was tried
# during this example's own development and dropped from the committed
# sweep: runtime scaled distinctly worse than linearly with trace-replay
# depth (Limit=20 alone took ~10 CPU-minutes on the reference machine) and,
# since Block_Hits was already a clean, confirmed zero at every one of
# Limit=5/10/20, a longer run was not expected to change the qualitative
# finding -- see README's own "What the numbers show". Run
# tests/kv/run_tests.py directly if you want the full Limit=40 trace
# exercised (that is what it already uses for its own qualification).
LIMITS=(5 10 20)
BLOCK_TOKENS=512

OUT="$ROOT/results.csv.new"
{
	echo "# binary_sha256=$BIN_SHA256"
	echo "# trace_sha256=$TRACE_SHA256"
	echo "# ssdconfig_sha256=$CONFIG_SHA256"
	echo "limit,requests_replayed,generated,serviced,ops_generated,ops_submitted,ops_completed,ops_pending_at_end,trim_requested,block_refs,block_hits,blocks_written,blocks_evicted,write_request_count,read_request_count,bytes_transferred,complete_write_applied,complete_write_stale,miss_absent,miss_never_completed,miss_unreadable"
} > "$OUT"

for limit in "${LIMITS[@]}"; do
	d="$ROOT/limit$limit"
	mkdir -p "$d"
	cp "$HERE/ssdconfig.xml" "$d/ssdconfig.xml"
	sed -e "s#__TRACE_PATH__#$TRACE#" \
	    -e "s/__BLOCK_TOKENS__/$BLOCK_TOKENS/" \
	    -e "s/__LIMIT__/$limit/" \
	    "$HERE/workload_template.xml" > "$d/workload.xml"

	echo "running Limit=$limit ..." >&2
	set +e
	( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
	rc=$?
	set -e
	if [ "$rc" -ne 0 ]; then
		echo "FATAL: MQSim exited $rc for Limit=$limit -- see $d/stdout.log / $d/stderr.log" >&2
		exit 1
	fi
	if [ -s "$d/stderr.log" ]; then
		echo "FATAL: unexpected stderr for Limit=$limit:" >&2
		cat "$d/stderr.log" >&2
		exit 1
	fi

	gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || true)
	serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || true)
	if [ -z "$gen" ] || [ -z "$serv" ]; then
		echo "FATAL: could not parse generated/serviced counts from stdout for Limit=$limit" >&2
		exit 1
	fi
	if [ "$gen" != "$serv" ]; then
		echo "FATAL: generated ($gen) != serviced ($serv) for Limit=$limit -- host-level completion did not reach quiescence" >&2
		exit 1
	fi

	xml="$d/workload_scenario_1.xml"
	if [ ! -f "$xml" ]; then
		echo "FATAL: no result document produced for Limit=$limit" >&2
		exit 1
	fi

	field() { grep -o "<$1>[^<]*</$1>" "$xml" | head -1 | sed -E "s#<$1>([^<]*)</$1>#\\1#"; }

	requests_replayed=$(field Requests_Replayed)
	ops_generated=$(field Ops_Generated)
	ops_submitted=$(field Ops_Submitted)
	ops_completed=$(field Ops_Completed)
	ops_pending=$(field Ops_Pending_At_End)
	trim_requested=$(field Trim_Requested)
	block_refs=$(field Block_Refs)
	block_hits=$(field Block_Hits)
	blocks_written=$(field Blocks_Written)
	blocks_evicted=$(field Blocks_Evicted)
	write_count=$(field Write_Request_Count)
	read_count=$(field Read_Request_Count)
	bytes_xfer=$(field Bytes_Transferred)
	cw_applied=$(field CompleteWrite_Applied)
	cw_stale=$(field CompleteWrite_Stale)
	miss_absent=$(field Miss_Absent)
	miss_never=$(field Miss_Never_Completed)
	miss_unreadable=$(field Miss_Unreadable)

	# Physical-side drain invariant, distinct from the host-level
	# generated==serviced check above: Ops_Pending_At_End must be exactly
	# zero, and the engine's own accounting identity
	# (Ops_Generated == Ops_Submitted + Trim_Requested + Ops_Pending_At_End)
	# must hold -- both asserted directly from src/host/IOFlows/IOFlowKvGen.cpp's
	# own documented invariant, not invented here.
	if [ "$ops_pending" != "0" ]; then
		echo "FATAL: Ops_Pending_At_End=$ops_pending (expected 0) for Limit=$limit -- work was dropped, not just slow" >&2
		exit 1
	fi
	if [ "$((ops_submitted + trim_requested + ops_pending))" != "$ops_generated" ]; then
		echo "FATAL: accounting identity failed for Limit=$limit: Ops_Generated=$ops_generated != Ops_Submitted($ops_submitted)+Trim_Requested($trim_requested)+Ops_Pending_At_End($ops_pending)" >&2
		exit 1
	fi

	echo "$limit,$requests_replayed,$gen,$serv,$ops_generated,$ops_submitted,$ops_completed,$ops_pending,$trim_requested,$block_refs,$block_hits,$blocks_written,$blocks_evicted,$write_count,$read_count,$bytes_xfer,$cw_applied,$cw_stale,$miss_absent,$miss_never,$miss_unreadable" >> "$OUT"
done

REGEN_DIR="$HERE/_regenerated"
mkdir -p "$REGEN_DIR"
mv "$OUT" "$REGEN_DIR/results.csv"
echo
echo "wrote $REGEN_DIR/results.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"

# ============================================================================
# A small, deterministic POSITIVE-reuse case, retained alongside
# the zero-hit sweep above (which stays exactly as it was -- a genuine
# negative result, not replaced). workload_reuse_template.xml reuses this
# SAME trace and ssdconfig.xml unchanged, with three already-existing,
# already-supported KvGen parameters set differently from the sweep above:
#   Limit=11            -- covers the trace's own first repeat reference to
#                           hash_id 0 (the shared prompt-prefix block every
#                           request in this trace references; request 10 is
#                           its first repeat, confirmed directly from the
#                           trace's own hash_ids), not merely a bigger number
#                           picked to force a hit.
#   Retain_GB=64.0       -- large enough that nothing this tiny an 11-request
#                           slice ever writes is evicted before it could be
#                           reused (confirmed below: Blocks_Evicted=0).
#   Immediate_Visibility=true -- an existing WriteVisibility mode this
#                           generator already supports (src/kvgen/workload.h's
#                           own WriteVisibility::IMMEDIATE), distinct from the
#                           sweep's own default ON_COMPLETION mode. Investigated
#                           directly: under ON_COMPLETION, this same Limit=11/
#                           Retain_GB=64.0 configuration still shows zero hits
#                           -- Miss_Never_Completed=10 (not Miss_Absent),
#                           meaning the repeat reference's own earlier write
#                           never reached a completion this generator's own
#                           write-visibility tracking recognized, a separate,
#                           pre-existing gap this task does not chase further
#                           (see README's own Limitations). Immediate_
#                           Visibility=true is an existing, already-supported
#                           configuration choice that sidesteps that specific
#                           gap, not a framework change.
# No new framework code; this is three existing config values, applied to
# the existing trace.
# ============================================================================
echo
echo "running the positive-reuse case (Limit=11, Retain_GB=64.0, Immediate_Visibility=true)..." >&2
d="$ROOT/reuse"
mkdir -p "$d"
cp "$HERE/ssdconfig.xml" "$d/ssdconfig.xml"
sed "s#__TRACE_PATH__#$TRACE#" "$HERE/workload_reuse_template.xml" > "$d/workload.xml"

set +e
( cd "$d" && "$BIN" -i ssdconfig.xml -w workload.xml < /dev/null > stdout.log 2> stderr.log )
rc=$?
set -e
[ "$rc" -eq 0 ] || { echo "FATAL: MQSim exited $rc for the reuse case -- see $d/stdout.log / $d/stderr.log" >&2; exit 1; }
[ -s "$d/stderr.log" ] && { echo "FATAL: unexpected stderr for the reuse case:" >&2; cat "$d/stderr.log" >&2; exit 1; }

gen=$(grep -oE 'total requests generated: *[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || true)
serv=$(grep -oE 'total requests serviced:[0-9]+' "$d/stdout.log" | head -1 | grep -oE '[0-9]+$' || true)
[ -n "$gen" ] && [ -n "$serv" ] || { echo "FATAL: could not parse generated/serviced counts for the reuse case" >&2; exit 1; }
[ "$gen" = "$serv" ] || { echo "FATAL: generated ($gen) != serviced ($serv) for the reuse case" >&2; exit 1; }

xml="$d/workload_scenario_1.xml"
[ -f "$xml" ] || { echo "FATAL: no result document produced for the reuse case" >&2; exit 1; }
field() { grep -o "<$1>[^<]*</$1>" "$xml" | head -1 | sed -E "s#<$1>([^<]*)</$1>#\\1#"; }

r_ops_generated=$(field Ops_Generated)
r_ops_submitted=$(field Ops_Submitted)
r_ops_pending=$(field Ops_Pending_At_End)
r_trim_requested=$(field Trim_Requested)
r_block_refs=$(field Block_Refs)
r_block_hits=$(field Block_Hits)
r_blocks_written=$(field Blocks_Written)
r_blocks_evicted=$(field Blocks_Evicted)
r_read_count=$(field Read_Request_Count)
r_miss_absent=$(field Miss_Absent)
r_miss_never=$(field Miss_Never_Completed)
r_miss_unreadable=$(field Miss_Unreadable)
r_cw_applied=$(field CompleteWrite_Applied)
r_cw_stale=$(field CompleteWrite_Stale)

# The four properties this case exists to verify, each checked directly
# against the simulator's own output, not merely configured and assumed:
[ "$r_ops_pending" = "0" ] || { echo "FATAL: reuse case: Ops_Pending_At_End=$r_ops_pending (expected 0)" >&2; exit 1; }
[ "$((r_ops_submitted + r_trim_requested + r_ops_pending))" = "$r_ops_generated" ] || \
	{ echo "FATAL: reuse case: accounting identity failed (Ops_Generated=$r_ops_generated vs. Ops_Submitted+Trim_Requested+Ops_Pending=$((r_ops_submitted + r_trim_requested + r_ops_pending)))" >&2; exit 1; }
# 1. Nonzero cache hits.
[ "$r_block_hits" -gt 0 ] || { echo "FATAL: reuse case: Block_Hits=$r_block_hits (expected > 0) -- this is supposed to be the POSITIVE case" >&2; exit 1; }
# 2. Actual storage reads associated with reuse (a hit that never touches
#    flash would just be host-memory bookkeeping, not a demonstrated
#    storage-level reuse).
[ "$r_read_count" -gt 0 ] || { echo "FATAL: reuse case: Read_Request_Count=$r_read_count (expected > 0) -- hits produced no actual storage reads" >&2; exit 1; }
# 3. Correct object identity and completion accounting: every hit is a
#    genuinely-completed, non-stale reuse, not an artifact of the
#    write-visibility gap this case deliberately sidesteps.
[ "$r_miss_never" = "0" ] && [ "$r_miss_unreadable" = "0" ] || \
	{ echo "FATAL: reuse case: Miss_Never_Completed=$r_miss_never / Miss_Unreadable=$r_miss_unreadable (expected both 0) -- a hit/miss here should be decided by identity and residency only, not by the write-visibility gap this case exists to sidestep" >&2; exit 1; }
# 4. Consistency of cache residency and eviction counters: nothing evicted
#    in this deliberately generously-sized cache, so every write this case
#    makes is still resident when referenced again, and every completed
#    write was applied (not stale -- stale would mean a block was evicted
#    or replaced before its own write physically landed, which Blocks_
#    Evicted=0 already rules out, checked again here from the write-
#    completion side specifically).
[ "$r_blocks_evicted" = "0" ] || { echo "FATAL: reuse case: Blocks_Evicted=$r_blocks_evicted (expected 0 -- Retain_GB=64.0 is sized so nothing this case writes is ever evicted)" >&2; exit 1; }
[ "$r_cw_stale" = "0" ] || { echo "FATAL: reuse case: CompleteWrite_Stale=$r_cw_stale (expected 0)" >&2; exit 1; }

{
	echo "# binary_sha256=$BIN_SHA256"
	echo "# trace_sha256=$TRACE_SHA256"
	echo "# ssdconfig_sha256=$CONFIG_SHA256"
	echo "limit,retain_gb,immediate_visibility,generated,serviced,block_refs,block_hits,blocks_written,blocks_evicted,read_request_count,miss_absent,miss_never_completed,miss_unreadable,complete_write_applied,complete_write_stale"
	echo "11,64.0,true,$gen,$serv,$r_block_refs,$r_block_hits,$r_blocks_written,$r_blocks_evicted,$r_read_count,$r_miss_absent,$r_miss_never,$r_miss_unreadable,$r_cw_applied,$r_cw_stale"
} > "$REGEN_DIR/reuse_case.csv"
echo "wrote $REGEN_DIR/reuse_case.csv (NOT the committed reference -- see docs/EXAMPLE_VERIFICATION.md)"
echo "  Block_Hits=$r_block_hits / Block_Refs=$r_block_refs, Read_Request_Count=$r_read_count, Blocks_Evicted=$r_blocks_evicted"
