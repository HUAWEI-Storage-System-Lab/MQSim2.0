#!/usr/bin/env python3
"""T9c-2: seeded prefix placement and multi-slot semantics of IOFlowKVSession.

T9c-1 pinned one session's layer state machine.  This pins what only appears
when several sessions run at once: who they are, where they are placed, how much
each may have in flight, and that two of them never land on the same blocks.

WHAT A SLOT IS, AND WHAT IT IS NOT.  A SLOT is a configured flow -- one
IO_Flow_Parameter_Set_KV_Session element, one Session_Slot_Index.  A WAVE is a
scheduled arrival; the slot runs one SESSION per wave, and a wave that starts
while its own slot is still busy is a PRINT_ERROR, not a queue.  So sessions
within a slot are strictly sequential and concurrency exists only ACROSS slots.
That is why the depth limit below is checked per slot and the aggregate is
checked separately: Max_Outstanding_Requests is a per-session limit, never a
global budget.

THE PLACEMENT ORACLE.  prefix_base_lba is not taken on trust.  The production
mapping (IOFlowKVSession.cpp) is

    capacity   = (range_end - range_start + 1) / prefix_sectors
    a          = seed 0 or capacity <= 2 ? 1
                 : first value coprime with capacity at or above
                   splitmix64_finalize(2*seed) % capacity
    b          = seed 0 ? 0 : splitmix64_finalize(2*seed + 1) % capacity
    index(sid) = (a * sid + b) % capacity
    base(sid)  = range_start + index(sid) * prefix_sectors

and is reimplemented here from the configuration alone.  The expected address is
computed before the run is read, then compared against BOTH the recorded
prefix_base_lba and the request LBAs the flow actually issued -- the second being
the one that proves the placement reached storage rather than only the record.

NO PREFIX IS EVER REUSED.  The mapping is an affine permutation, so distinct
logical sessions occupy distinct prefixes, and PrefixBaseLba THROWS when a
logical session id reaches the pool size rather than wrapping onto an occupied
prefix.  Sequential reuse is therefore not a legitimate case on this branch at
all -- the experimental checker had a "reuse is by design" branch that the
integrated contract has replaced with a hard failure.  A boundary control for
legitimate reuse is for that reason impossible here, and is reported as such
rather than faked.

The fixture uses Address_Layout_Seed 1, whose multiplier is 31 and offset 13 at
this pool size: a genuinely scrambled layout rather than the identity mapping
seed 0 produces.  Seed 2 is the documented contrast -- it relocates all twelve
sessions -- and seed 0 is kept as the identity control.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
BASE_CFG = (REPO / "tests" / "nvme" / "common" / "base_ssdconfig.xml").read_text()
DIGEST = re.compile(r'<Physical_Configuration_Provenance\s+Digest="([0-9a-f]{16})"')

# The fixture, frozen here.  Twelve logical sessions over four slots is the
# smallest shape that makes every multi-slot invariant non-trivial: more than one
# slot, more than one wave per slot, and a pool far larger than the sessions so
# that exhaustion is not what is being tested.
SLOTS, WAVES = 4, 3
LAYERS, REQS_PER_LAYER, REQUEST_SECTORS = 4, 8, 64
DEPTH = 4
COMPUTE_NS, FIRST_WAVE_NS, WAVE_INTERVAL_NS = 100_000, 1_000, 20_000_000
LAYOUT_SEED, CONTRAST_SEED, IDENTITY_SEED = 1, 2, 0

PREFIX_SECTORS = LAYERS * REQS_PER_LAYER * REQUEST_SECTORS          # 2048
POOL_PREFIXES = 40
ADDRESS_START, ADDRESS_SECTORS = 0, PREFIX_SECTORS * POOL_PREFIXES  # 81920
SESSIONS = SLOTS * WAVES                                            # 12
REQUESTS = SESSIONS * LAYERS * REQS_PER_LAYER                       # 384


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


# --------------------------------------------------------------- the oracle

_MASK64 = (1 << 64) - 1


def scramble(x: int) -> int:
    """splitmix64's finalizer, matching the anonymous ScrambleSeed in the flow."""
    x = (x + 0x9E3779B97F4A7C15) & _MASK64
    x = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & _MASK64
    x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & _MASK64
    return x ^ (x >> 31)


def layout_multiplier(seed: int, capacity: int) -> int:
    """Seed 0 is the identity layout, kept so an unseeded run is unchanged."""
    if seed == 0 or capacity <= 2:
        return 1
    candidate = scramble(2 * seed) % capacity
    for step in range(capacity):
        a = (candidate + step) % capacity
        if a != 0 and math.gcd(a, capacity) == 1:
            return a
    return 1


def layout_offset(seed: int, capacity: int) -> int:
    return 0 if seed == 0 or capacity == 0 else scramble(2 * seed + 1) % capacity


def prefix_index(session_id: int, capacity: int, seed: int) -> int:
    return (layout_multiplier(seed, capacity) * session_id
            + layout_offset(seed, capacity)) % capacity


def expected_base(session_id: int, seed: int) -> int:
    return ADDRESS_START + prefix_index(session_id, POOL_PREFIXES, seed) * PREFIX_SECTORS


def expected_lba(session_id: int, layer_id: int, request_id: int, seed: int) -> int:
    return (expected_base(session_id, seed)
            + layer_id * REQS_PER_LAYER * REQUEST_SECTORS
            + request_id * REQUEST_SECTORS)


# ------------------------------------------------------------- the fixture

STREAM_DETAILS = """		<Priority_Class>HIGH</Priority_Class>
		<Stream_Details>
			<Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>
			<Channel_IDs>0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15</Channel_IDs>
			<Chip_IDs>0,1</Chip_IDs>
			<Die_IDs>0,1</Die_IDs>
			<Plane_IDs>0,1,2,3</Plane_IDs>
			<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
			<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
			<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
			<Host_Request_Submission_Delay>1000</Host_Request_Submission_Delay>
		</Stream_Details>
		<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
		<FDPPlacementHandle>0</FDPPlacementHandle>"""


def workload(seed: int) -> str:
    """Four slots, each arriving on the same schedule so their sessions overlap.

    Address_Space_Sector_Count is stated explicitly.  Left to its default the
    flow would take the whole device partition, the pool would be enormous, and
    the placement checks would still pass while testing a capacity nobody chose.
    """
    flows = ""
    for slot in range(SLOTS):
        flows += f"""		<IO_Flow_Parameter_Set_KV_Session>
{STREAM_DETAILS}
			<Session_Slot_Index>{slot}</Session_Slot_Index>
			<Active_Session_Slots>{SLOTS}</Active_Session_Slots>
			<Layers_Per_Session>{LAYERS}</Layers_Per_Session>
			<Requests_Per_Layer>{REQS_PER_LAYER}</Requests_Per_Layer>
			<Request_Size_Sectors>{REQUEST_SECTORS}</Request_Size_Sectors>
			<Max_Outstanding_Requests>{DEPTH}</Max_Outstanding_Requests>
			<Compute_Interval_Nano_Sec>{COMPUTE_NS}</Compute_Interval_Nano_Sec>
			<First_Wave_Start_Nano_Sec>{FIRST_WAVE_NS}</First_Wave_Start_Nano_Sec>
			<Wave_Interval_Nano_Sec>{WAVE_INTERVAL_NS}</Wave_Interval_Nano_Sec>
			<Wave_Count>{WAVES}</Wave_Count>
			<Address_Layout_Seed>{seed}</Address_Layout_Seed>
			<Address_Space_Start_Sector>{ADDRESS_START}</Address_Space_Start_Sector>
			<Address_Space_Sector_Count>{ADDRESS_SECTORS}</Address_Space_Sector_Count>
			<Record_Path_Prefix>slot{slot}</Record_Path_Prefix>
		</IO_Flow_Parameter_Set_KV_Session>
"""
    return ('<?xml version="1.0" encoding="us-ascii"?>\n<MQSim_IO_Scenarios>\n'
            '\t<IO_Scenario>\n' + flows + "\t</IO_Scenario>\n</MQSim_IO_Scenarios>\n")


def run(binary: Path, workdir: Path, cfg: str, wl: str) -> subprocess.CompletedProcess:
    workdir.mkdir(parents=True, exist_ok=True)
    (workdir / "ssdconfig.xml").write_text(cfg)
    (workdir / "workload.xml").write_text(wl)
    # stdin closed: PRINT_ERROR waits on cin.get() before exiting, so a failing
    # run would hang here instead of returning.
    return run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=workdir, timeout=1800, label=f"{_MqsimPath(__file__).stem}:run")


def with_per_request_log(cfg: str) -> str:
    out = cfg.replace("<Enable_ResponseTime_Logging>",
                      "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>\n"
                      "\t\t\t<Enable_ResponseTime_Logging>", 1)
    assert out != cfg, "per-request logging anchor not found"
    return out


def rows(path: Path) -> list[dict]:
    if not path.is_file():
        return []
    with path.open() as f:
        return list(csv.DictReader(f))


def collect(workdir: Path, suffix: str) -> dict:
    """{slot: [row, ...]} for one record kind, kept per slot."""
    return {slot: rows(workdir / f"slot{slot}.{suffix}") for slot in range(SLOTS)}


def I(row, key):
    return int(row[key])


def sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


# Derived by the simulator from the workload file name (main.cpp:396).  Taking
# the exact path rather than the first match of a glob keeps a document written
# by some other run from ever being read as this one's.
RESULT_DOC = "workload_scenario_1.xml"


def physical_digest(workdir: Path) -> str:
    doc = workdir / RESULT_DOC
    if not doc.is_file():
        return ""
    m = DIGEST.search(doc.read_text())
    return m.group(1) if m else ""


# ------------------------------------------------------------- predicates
#
# Pure functions over parsed records, so the mutation controls can feed them
# corrupted-but-well-formed data without relaunching the simulator.

def check_identity(sessions_by_slot) -> list[str]:
    """Every session is (wave * slots + slot), unique, and in the right slot."""
    problems, seen = [], {}
    for slot, sessions in sorted(sessions_by_slot.items()):
        if len(sessions) != WAVES:
            problems.append(f"slot {slot}: {len(sessions)} sessions, expected {WAVES}")
        for s in sessions:
            if I(s, "slot") != slot:
                problems.append(f"slot {slot}: a record claims slot {s['slot']}")
            wave = I(s, "wave_id")
            if not 0 <= wave < WAVES:
                problems.append(f"slot {slot}: wave {wave} out of range")
                continue
            want = wave * SLOTS + slot
            sid = I(s, "logical_session_id")
            if sid != want:
                problems.append(f"slot {slot} wave {wave}: id {sid}, expected {want}")
            if sid in seen:
                problems.append(f"logical session {sid} appears in slots {seen[sid]} and {slot}")
            seen[sid] = slot
    if len(seen) != SESSIONS:
        problems.append(f"{len(seen)} distinct logical sessions, expected {SESSIONS}")
    return problems


def check_completeness(sessions_by_slot, layers_by_slot, requests_by_slot) -> list[str]:
    """Every session has its layers, every layer its full request set, once."""
    problems = []
    for slot in range(SLOTS):
        ids = {I(s, "logical_session_id") for s in sessions_by_slot.get(slot, [])}
        layers = layers_by_slot.get(slot, [])
        reqs = requests_by_slot.get(slot, [])
        for sid in sorted(ids):
            mine = [l for l in layers if I(l, "logical_session_id") == sid]
            if {I(l, "layer_id") for l in mine} != set(range(LAYERS)):
                problems.append(f"session {sid}: layers {sorted(I(l, 'layer_id') for l in mine)}, "
                                f"expected 0..{LAYERS - 1}")
            for layer in range(LAYERS):
                group = [q for q in reqs
                         if I(q, "logical_session_id") == sid and I(q, "layer_id") == layer]
                if len(group) != REQS_PER_LAYER:
                    problems.append(f"session {sid} layer {layer}: {len(group)} requests, "
                                    f"expected {REQS_PER_LAYER}")
                if {I(q, "request_id") for q in group} != set(range(REQS_PER_LAYER)):
                    problems.append(f"session {sid} layer {layer}: request ids are not 0.."
                                    f"{REQS_PER_LAYER - 1}")
    # No request may be attributed to two logical sessions.
    keyed = {}
    for slot in range(SLOTS):
        for q in requests_by_slot.get(slot, []):
            key = (I(q, "logical_session_id"), I(q, "layer_id"), I(q, "request_id"))
            if key in keyed:
                problems.append(f"request {key} recorded twice")
            keyed[key] = slot
    if len(keyed) != REQUESTS:
        problems.append(f"{len(keyed)} distinct requests, expected {REQUESTS}")
    return problems


def check_placement(sessions_by_slot, requests_by_slot, seed) -> list[str]:
    """Recorded prefixes AND issued addresses match the independent oracle."""
    problems = []
    for slot in range(SLOTS):
        for s in sessions_by_slot.get(slot, []):
            sid = I(s, "logical_session_id")
            want = expected_base(sid, seed)
            if I(s, "prefix_base_lba") != want:
                problems.append(f"session {sid}: prefix base {s['prefix_base_lba']}, "
                                f"oracle says {want}")
        for q in requests_by_slot.get(slot, []):
            want = expected_lba(I(q, "logical_session_id"), I(q, "layer_id"),
                                I(q, "request_id"), seed)
            if I(q, "lba") != want:
                problems.append(f"session {q['logical_session_id']} layer {q['layer_id']} "
                                f"request {q['request_id']}: lba {q['lba']}, oracle says {want}")
    return problems


def check_address_space(sessions_by_slot, requests_by_slot) -> list[str]:
    """Nothing escapes the configured range, and prefixes stay aligned to it."""
    problems, last = [], ADDRESS_START + ADDRESS_SECTORS
    for slot in range(SLOTS):
        for s in sessions_by_slot.get(slot, []):
            base = I(s, "prefix_base_lba")
            if not ADDRESS_START <= base <= last - PREFIX_SECTORS:
                problems.append(f"session {s['logical_session_id']}: prefix base {base} leaves "
                                f"the configured space")
            if (base - ADDRESS_START) % PREFIX_SECTORS:
                problems.append(f"session {s['logical_session_id']}: prefix base {base} is not "
                                f"prefix-aligned")
        for q in requests_by_slot.get(slot, []):
            end = I(q, "lba") + REQUEST_SECTORS
            if not ADDRESS_START <= I(q, "lba") and end <= last:
                problems.append(f"request at {q['lba']} leaves the configured space")
    return problems


def ownership_intervals(sessions_by_slot):
    """[(prefix_base, start_ns, end_ns, session_id), ...].

    Ownership begins when the session arrives -- the prefix is assigned in
    beginWave, before any read is issued -- and ends when its final compute ends,
    which is arrival + ttft.  Taking the first and last REQUEST times instead
    would understate the interval at both ends.
    """
    out = []
    for slot in range(SLOTS):
        for s in sessions_by_slot.get(slot, []):
            start = I(s, "arrival_time_ns")
            out.append((I(s, "prefix_base_lba"), start, start + I(s, "ttft_ns"),
                        I(s, "logical_session_id")))
    return out


def check_exclusive_ownership(sessions_by_slot) -> list[str]:
    """Two sessions whose ownership overlaps in time never share a prefix."""
    problems = []
    intervals = ownership_intervals(sessions_by_slot)
    for i, (base_a, start_a, end_a, sid_a) in enumerate(intervals):
        for base_b, start_b, end_b, sid_b in intervals[i + 1:]:
            if base_a != base_b:
                continue
            if start_a < end_b and start_b < end_a:
                problems.append(f"sessions {sid_a} and {sid_b} hold prefix {base_a} at once "
                                f"([{start_a},{end_a}] vs [{start_b},{end_b}])")
    return problems


def check_no_reuse(sessions_by_slot) -> list[str]:
    """Distinct sessions never land on one prefix, concurrently or in sequence.

    The pool holds more prefixes than the run has sessions, and the mapping is a
    permutation, so on this branch reuse is not a capacity question -- it would
    be a broken permutation.
    """
    owners = {}
    problems = []
    for base, _s, _e, sid in ownership_intervals(sessions_by_slot):
        if base in owners and owners[base] != sid:
            problems.append(f"prefix {base} is used by sessions {owners[base]} and {sid}")
        owners[base] = sid
    if len(owners) != SESSIONS:
        problems.append(f"{len(owners)} distinct prefixes for {SESSIONS} sessions")
    return problems


def check_single_seed(sessions_by_slot, seed) -> list[str]:
    seen = {I(s, "address_layout_seed") for slot in range(SLOTS)
            for s in sessions_by_slot.get(slot, [])}
    if seen != {seed}:
        return [f"the run reports layout seeds {sorted(seen)}, expected only {seed}"]
    return []


def outstanding_peak(request_rows) -> int:
    """Greatest number in flight, from issue/completion events.

    At one timestamp a completion is applied before an issue, matching the flow:
    the completion handler decrements the count and only then refills the layer.
    Only events of ONE session are ever compared this way, so no ordering between
    unrelated slots is assumed.
    """
    events = [(I(q, "issue_time_ns"), +1) for q in request_rows]
    events += [(I(q, "completion_time_ns"), -1) for q in request_rows]
    events.sort(key=lambda e: (e[0], e[1]))
    current = peak = 0
    for _t, delta in events:
        current += delta
        peak = max(peak, current)
    return peak


def outstanding_timeline(request_rows):
    """[(timestamp, count_after)] for the aggregate, same tie rule."""
    events = [(I(q, "issue_time_ns"), +1) for q in request_rows]
    events += [(I(q, "completion_time_ns"), -1) for q in request_rows]
    events.sort(key=lambda e: (e[0], e[1]))
    current, out = 0, []
    for t, delta in events:
        current += delta
        out.append((t, current))
    return out


# ------------------------------------------------------------------- main

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="t9c2-"))
    try:
        cfg = with_per_request_log(BASE_CFG)
        wl = workload(LAYOUT_SEED)

        primary = root / "seeded_a"
        proc = run(binary, primary, cfg, wl)
        if not r.check(proc.returncode == 0, "the four-slot closed-loop run completes",
                       f"rc={proc.returncode} {(proc.stdout + proc.stderr)[-200:]}"):
            return report(r)

        sessions = collect(primary, "sessions.csv")
        layers = collect(primary, "layers.csv")
        requests = collect(primary, "requests.csv")
        all_requests = [q for slot in range(SLOTS) for q in requests[slot]]

        r.check(all(len(sessions[s]) == WAVES for s in range(SLOTS))
                and len(all_requests) == REQUESTS,
                f"every slot produced its artifacts: {SLOTS} slots x {WAVES} waves = "
                f"{SESSIONS} sessions, {REQUESTS} requests",
                f"{[len(sessions[s]) for s in range(SLOTS)]}, {len(all_requests)} requests")

        # ---------------------------------------------------- identity, scope
        r.check(not check_identity(sessions),
                "identity: every session is wave x slots + slot, unique across slots, and "
                "recorded in the slot that ran it", "; ".join(check_identity(sessions)[:3]))
        r.check(not check_completeness(sessions, layers, requests),
                "completeness: every session has all its layers, every layer its full request "
                "set, and no request belongs to two sessions",
                "; ".join(check_completeness(sessions, layers, requests)[:3]))
        r.check(not check_single_seed(sessions, LAYOUT_SEED),
                f"one address-layout seed ({LAYOUT_SEED}) is reported across the whole run",
                "; ".join(check_single_seed(sessions, LAYOUT_SEED)[:2]))

        # -------------------------------------------------- seeded placement
        a = layout_multiplier(LAYOUT_SEED, POOL_PREFIXES)
        b = layout_offset(LAYOUT_SEED, POOL_PREFIXES)
        r.check(a != 1 or b != 0,
                f"the fixture exercises a non-trivial permutation, not the identity mapping "
                f"(multiplier {a}, offset {b} over a pool of {POOL_PREFIXES})")
        r.check(not check_placement(sessions, requests, LAYOUT_SEED),
                "placement: every prefix base AND every issued request address matches the "
                "oracle computed from the configuration alone",
                "; ".join(check_placement(sessions, requests, LAYOUT_SEED)[:3]))
        r.check(not check_address_space(sessions, requests),
                "placement: nothing escapes the configured address space, and every prefix is "
                "prefix-aligned to its start",
                "; ".join(check_address_space(sessions, requests)[:3]))
        r.check(len({prefix_index(s, POOL_PREFIXES, LAYOUT_SEED) for s in range(POOL_PREFIXES)})
                == POOL_PREFIXES,
                "placement: the mapping is a permutation of the whole pool, so no two session "
                "ids can be placed on one prefix")

        # ----------------------------------------------- ownership and reuse
        r.check(not check_no_reuse(sessions),
                f"ownership: all {SESSIONS} sessions occupy {SESSIONS} distinct prefixes -- the "
                "pool holds more than the run needs, and the mapping never repeats",
                "; ".join(check_no_reuse(sessions)[:3]))
        r.check(not check_exclusive_ownership(sessions),
                "ownership: no two sessions hold one prefix at the same time, measured from "
                "session arrival to final compute end",
                "; ".join(check_exclusive_ownership(sessions)[:3]))
        overlapping = sum(1 for i, x in enumerate(ownership_intervals(sessions))
                          for y in ownership_intervals(sessions)[i + 1:]
                          if x[1] < y[2] and y[1] < x[2])
        r.check(overlapping > 0,
                f"ownership: the fixture really does run sessions concurrently, so the check "
                f"above is not vacuous ({overlapping} overlapping session pairs)")

        # --------------------------------------------------- per-slot depth
        peaks = {slot: outstanding_peak(requests[slot]) for slot in range(SLOTS)}
        r.check(all(len(requests[s]) == REQUESTS // SLOTS for s in range(SLOTS)),
                f"depth: every slot contributes its own {REQUESTS // SLOTS} requests",
                str({s: len(requests[s]) for s in range(SLOTS)}))
        r.check(all(v <= DEPTH for v in peaks.values()),
                f"depth: no slot ever exceeds its configured depth of {DEPTH}", str(peaks))
        r.check(all(v == DEPTH for v in peaks.values()),
                f"depth: every slot actually reaches its depth, so the bound is exercised "
                f"rather than merely satisfied", str(peaks))
        ends = {slot: outstanding_timeline(requests[slot])[-1][1] for slot in range(SLOTS)}
        r.check(all(v == 0 for v in ends.values()),
                "depth: every slot's outstanding count returns to zero -- nothing is left in "
                "flight at the end", str(ends))

        # -------------------------------------------------- aggregate concurrency
        aggregate = outstanding_peak(all_requests)
        r.check(aggregate <= DEPTH * SLOTS,
                f"aggregate: concurrency never exceeds the sum of the per-slot limits "
                f"({aggregate} <= {DEPTH * SLOTS})")
        # This fixture starts all four slots on one schedule, so overlap is
        # deliberate and verified -- not asserted as a universal property of
        # multi-slot runs.
        r.check(aggregate > DEPTH,
                f"aggregate: the slots really do overlap, so a per-slot limit is not a global "
                f"budget ({aggregate} in flight against one slot's {DEPTH})")
        timeline = outstanding_timeline(all_requests)
        r.check(timeline[-1][1] == 0,
                "aggregate: the aggregate timeline also drains to zero",
                f"ends at {timeline[-1][1]}")
        # The aggregate count is the sum of the per-slot counts at every instant.
        moments = sorted({t for t, _c in timeline})
        mismatch = [t for t in moments
                    if count_at(all_requests, t) != sum(count_at(requests[s], t)
                                                        for s in range(SLOTS))]
        r.check(not mismatch,
                "aggregate: at every event instant the aggregate outstanding count equals the "
                "sum of the independently derived per-slot counts",
                f"{len(mismatch)} instants differ")

        # ------------------------------------------------- closed-loop preserved
        # Storage dependencies still gate compute in every slot: a layer's compute
        # begins only once that layer's last read has completed.
        late = []
        for slot in range(SLOTS):
            per = {}
            for q in requests[slot]:
                per.setdefault((I(q, "logical_session_id"), I(q, "layer_id")), []).append(q)
            for l in layers[slot]:
                key = (I(l, "logical_session_id"), I(l, "layer_id"))
                group = per.get(key, [])
                if not group or I(l, "compute_start_ns") != max(I(q, "completion_time_ns")
                                                               for q in group):
                    late.append(f"{key}")
        r.check(not late,
                "closed loop: in every slot, a layer computes exactly when its last read "
                "completes -- the run is generator-driven, not replayed",
                "; ".join(late[:3]))

        # -------------------------------------------- seed changes the layout
        contrast = root / "seeded_b"
        proc_b = run(binary, contrast, cfg, workload(CONTRAST_SEED))
        r.check(proc_b.returncode == 0, "the contrast-seed run completes",
                f"rc={proc_b.returncode}")
        sessions_b = collect(contrast, "sessions.csv")
        moved = sum(1 for s in range(SESSIONS)
                    if expected_base(s, LAYOUT_SEED) != expected_base(s, CONTRAST_SEED))
        r.check(moved == SESSIONS,
                f"seed: the oracle predicts seed {CONTRAST_SEED} relocates all {SESSIONS} "
                f"sessions ({moved} of {SESSIONS}) -- a documented, non-trivial pair")
        r.check(not check_placement(sessions_b, collect(contrast, "requests.csv"),
                                    CONTRAST_SEED),
                f"seed: the run under seed {CONTRAST_SEED} matches that seed's oracle, so the "
                "layout follows the configured seed rather than being fixed")
        observed_a = {I(s, "logical_session_id"): I(s, "prefix_base_lba")
                      for slot in range(SLOTS) for s in sessions[slot]}
        observed_b = {I(s, "logical_session_id"): I(s, "prefix_base_lba")
                      for slot in range(SLOTS) for s in sessions_b[slot]}
        r.check(all(observed_a[k] != observed_b[k] for k in observed_a),
                "seed: and every session really does land somewhere else")
        r.check(physical_digest(primary) == physical_digest(contrast) != "",
                "seed: the PHYSICAL configuration digest is unchanged by the workload's "
                "layout seed -- it is workload identity, not device identity",
                f"{physical_digest(primary)} vs {physical_digest(contrast)}")
        r.check([prefix_index(s, POOL_PREFIXES, IDENTITY_SEED) for s in range(SESSIONS)]
                == list(range(SESSIONS)),
                f"seed: seed {IDENTITY_SEED} remains the identity layout, so an unseeded run "
                "is unchanged")

        # ---------------------------------------------------- determinism
        repeat = root / "seeded_a_again"
        proc_c = run(binary, repeat, cfg, wl)
        r.check(proc_c.returncode == 0, "the repeated run completes", f"rc={proc_c.returncode}")
        same = all(sha256_file(primary / f"slot{s}.{kind}")
                   == sha256_file(repeat / f"slot{s}.{kind}")
                   for s in range(SLOTS)
                   for kind in ("sessions.csv", "layers.csv", "requests.csv"))
        r.check(same,
                "determinism: a second run in a separate directory reproduces every per-slot "
                "record byte for byte -- identities, placements, addresses and timings")
        r.check(physical_digest(primary) == physical_digest(repeat),
                "determinism: and the physical digest is reproduced")

        # ------------------------------------------------- negative controls
        # Parsed copies, each breaking one invariant and staying well formed.
        def copy_by_slot(by_slot):
            return {s: [dict(x) for x in rowlist] for s, rowlist in by_slot.items()}

        m = copy_by_slot(sessions)
        m[1][0]["logical_session_id"] = str(I(m[1][0], "logical_session_id") + 1)
        r.check(bool(check_identity(m)),
                "negative A: a logical session id that breaks the slot/wave mapping is rejected")

        m = copy_by_slot(requests)
        m[0][0]["logical_session_id"] = str(I(m[0][0], "logical_session_id") + 4)
        r.check(bool(check_completeness(sessions, layers, m)),
                "negative B: a request attributed to the wrong session is rejected")

        m = copy_by_slot(requests)
        victim = dict(m[0][0])
        victim["request_id"] = str(REQS_PER_LAYER)      # a 9th request in the layer
        victim["completion_time_ns"] = str(max(I(q, "completion_time_ns") for q in m[0]))
        m[0].append(victim)
        r.check(outstanding_peak(m[0]) > DEPTH,
                f"negative C: an extra overlapping request pushes one slot past its depth "
                f"({outstanding_peak(m[0])} > {DEPTH})")

        m = copy_by_slot(requests)
        m[2] = []                                        # a slot's events vanish
        instant = I(requests[2][0], "issue_time_ns")
        r.check(count_at(all_requests, instant)
                != sum(count_at(m[s], instant) for s in range(SLOTS)),
                "negative D: losing one slot's attribution breaks the aggregate/per-slot "
                "identity")

        m = copy_by_slot(sessions)
        m[0][0]["prefix_base_lba"] = str(I(m[0][0], "prefix_base_lba") + PREFIX_SECTORS)
        r.check(bool(check_placement(m, requests, LAYOUT_SEED)),
                "negative E: a prefix moved off its seeded position is rejected")

        r.check(bool(check_placement(sessions, requests, CONTRAST_SEED)),
                f"negative F: validating the seed-{LAYOUT_SEED} run against seed "
                f"{CONTRAST_SEED}'s oracle is rejected -- the oracle is seed-specific")

        m = copy_by_slot(sessions)
        # Put wave 0 of slot 1 onto slot 0's wave-0 prefix: the two run together.
        m[1][0]["prefix_base_lba"] = m[0][0]["prefix_base_lba"]
        r.check(bool(check_exclusive_ownership(m)) and bool(check_no_reuse(m)),
                "negative G: two simultaneously active sessions on one prefix are rejected")

        m = copy_by_slot(sessions)
        m[3] = m[3][:-1]
        r.check(bool(check_identity(m)),
                "negative H: a missing session is rejected rather than silently skipped")
        m = copy_by_slot(requests)
        m[0] = m[0][:-1]
        r.check(bool(check_completeness(sessions, layers, m)),
                "negative H: a missing request is rejected too")

        # Positive boundary control: a completion and the refill it triggers share
        # a timestamp, and that must not read as depth+1.
        shared = sum(1 for slot in range(SLOTS)
                     for q in requests[slot]
                     for p in requests[slot]
                     if I(q, "completion_time_ns") == I(p, "issue_time_ns"))
        r.check(shared > 0 and all(v == DEPTH for v in peaks.values()),
                f"boundary: completions and the refills they trigger share a timestamp "
                f"({shared} such pairs) and the peak stays at the depth, not above it")

        # ------------------------------------------------------- provenance
        print("  --- provenance ---")
        commit = subprocess.run(["git", "-C", str(REPO), "rev-parse", "HEAD"],
                                capture_output=True, text=True).stdout.strip()
        for label, value in (
                ("git commit", commit),
                ("binary SHA-256", sha256_file(binary)),
                ("ssdconfig SHA-256", sha256_text(cfg)),
                ("workload SHA-256", sha256_text(wl)),
                ("address layout seed", f"{LAYOUT_SEED} (multiplier {a}, offset {b})"),
                ("contrast / identity seed", f"{CONTRAST_SEED} / {IDENTITY_SEED}"),
                ("address space", f"{ADDRESS_START}..{ADDRESS_START + ADDRESS_SECTORS - 1} "
                                  f"sectors, pool of {POOL_PREFIXES} prefixes"),
                ("physical digest", physical_digest(primary)),
                ("sessions / requests", f"{SESSIONS} / {REQUESTS}"),
                ("per-slot peaks / aggregate", f"{peaks} / {aggregate}")):
            print(f"      {label:28s} {value}")
        for slot in range(SLOTS):
            print(f"      slot{slot}.sessions.csv        {sha256_file(primary / f'slot{slot}.sessions.csv')}")

        return report(r)
    finally:
        if args.keep:
            print(f"  (working directories kept under {root})")
        else:
            shutil.rmtree(root, ignore_errors=True)


def count_at(rows_, when):
    return sum(1 for q in rows_ if I(q, "issue_time_ns") <= when < I(q, "completion_time_ns"))


def report(r: Result) -> int:
    for what, _ in r.passed:
        print(f"  PASS  {what}")
    for what, detail in r.failed:
        print(f"  FAIL  {what}")
        if detail:
            print(f"          {detail}")
    print(f"  {len(r.passed)} passed, {len(r.failed)} failed")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
