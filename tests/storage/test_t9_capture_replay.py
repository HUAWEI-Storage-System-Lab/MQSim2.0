#!/usr/bin/env python3
"""T9b: a KV-session capture replays as a TraceBased workload, request for request.

WHAT THIS PINS.  A closed-loop KV-session run writes, beside its own records, a
five-column ASCII trace in exactly the format IOFlowTraceBased reads.  That is
the capture.  Feeding it back as a TraceBased workload is the replay.  This file
is the regression for that round trip: the storage-request stream that comes out
of the replay must be the one that went into the capture.

WHAT A TIMESTAMP MEANS, which is the whole hazard here.  Four boundaries exist
and only some are observable, so they are named rather than conflated:

  A  requested release   the trace's Time column.  IOFlowKVSession writes
                         Simulator->Time() at the moment it builds the request,
                         so it is SIMULATION-ABSOLUTE nanoseconds -- not relative
                         to the trace, not to the session.  IOFlowTraceBased
                         schedules on `time_offset + <that value>`, and with
                         Relay_Count 1 time_offset stays 0, so the number is
                         consumed verbatim as an absolute release time.  It
                         reappears as the replayed request's Arrival_time.
  B  host admission      enqueue_ns.  A is when the host DECIDED to issue; B is
                         when the request actually entered the queue, which
                         Host_Request_Submission_Delay and flow control can push
                         later.  B is never asserted to equal A.
  C  service initiation  not separately exposed; device_response_ns = D - B is.
  D  completion          completion_ns.

The sidecar's absolute_issue_time_ns is A again, exactly; relative_issue_time_ns
is A - session_arrival_ns.  So trace time, sidecar absolute time and the
per-request log's arrival_ns are three views of one value, and the test asserts
that rather than assuming it.

UNITS DIFFER BETWEEN THE TWO CAPTURE FILES and the difference is deliberate: the
trace's size column and the sidecar's size_sectors are SECTORS, while the
KV-session's own requests.csv reports size_bytes -- 64 sectors against 32768
bytes for the same request.  Checked below rather than assumed.

Time_Unit is declared NANOSECOND because that is what the capture writes.  Note
that IOFlowTraceBased currently stores the field and never reads it, so no
scaling is applied to any declaration; NANOSECOND is the declaration that matches
the data either way.  No check here freezes that inertness as intended
behaviour.

ADDRESSES ARE NOT TRANSLATED, under one condition.  IOFlowTraceBased offsets
every trace address by its flow's start LHA, folding by modulo when the address
exceeds the flow's span.  Both the capture and the replay run as the single flow
0, which owns the whole device, so the start LHA is 0 and the fold never fires --
captured LBAs replay as themselves.  A multi-flow replay would shift them, which
is why this regression stays single-flow.

WHAT THIS DOES NOT CLAIM.  Replay reproduces the captured STORAGE STREAM.  It
does not reproduce the KV-session's decision-making: prefix restoration, layer
dependencies, when a new session starts, or how the generator would have reacted
to storage that behaved differently.  Those decisions are already baked into the
captured timestamps.  The difference is demonstrated, not just described -- see
the open-loop section, where a closed-loop run adapts to a slower device and the
replay of the original capture does not.

The fixture is the 96-request reference from the T9 audit: 4 layers x 8 requests
x 3 waves, one session slot.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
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
SECTOR_BYTES = 512

# The fixture, and the counts it implies.  Named so the expected 96 is derived
# rather than written down as a magic number that could outlive its fixture.
LAYERS, REQS_PER_LAYER, WAVES = 4, 8, 3
REQUEST_SIZE_SECTORS = 64
EXPECTED_REQUESTS = LAYERS * REQS_PER_LAYER * WAVES          # 96
SUBMISSION_DELAY_NS = 1000

READ_CODE, WRITE_CODE, TRIM_CODE = "1", "0", "2"


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


# --------------------------------------------------------------- configuration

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


def with_per_request_log(cfg: str) -> str:
    """Turn on the per-request completion log.

    It is the only channel that reports a REPLAYED request's address, size, type
    and timing: IOFlowTraceBased is not given a Record_Path_Prefix, so the
    KV-session's own CSVs have no counterpart on the replay side.
    """
    out = cfg.replace("<Enable_ResponseTime_Logging>",
                      "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>\n"
                      "\t\t\t<Enable_ResponseTime_Logging>", 1)
    assert out != cfg, "per-request logging anchor not found"
    return out


def slower_reads(cfg: str) -> str:
    """A device whose reads take ten times as long.  Used only to show adaptation."""
    out, n = re.subn(r"<Page_Read_Latency_LSB>\d+</Page_Read_Latency_LSB>",
                     "<Page_Read_Latency_LSB>630000</Page_Read_Latency_LSB>", cfg)
    assert n == 1, "read latency anchor not found"
    return out


def kv_session_workload(record_prefix: str, *, layers=LAYERS, reqs=REQS_PER_LAYER,
                        size=REQUEST_SIZE_SECTORS, depth=4, compute=100000,
                        first=1000, interval=20000000, waves=WAVES, seed=0) -> str:
    """The closed-loop capture workload.

    Record_Path_Prefix is the only path parameter: HostSystem passes it as BOTH
    the record prefix and the capture prefix, so one value yields .requests.csv,
    .layers.csv, .sessions.csv, .trace and .sidecar.csv.
    """
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_KV_Session>
{STREAM_DETAILS}
			<Session_Slot_Index>0</Session_Slot_Index>
			<Active_Session_Slots>1</Active_Session_Slots>
			<Layers_Per_Session>{layers}</Layers_Per_Session>
			<Requests_Per_Layer>{reqs}</Requests_Per_Layer>
			<Request_Size_Sectors>{size}</Request_Size_Sectors>
			<Max_Outstanding_Requests>{depth}</Max_Outstanding_Requests>
			<Compute_Interval_Nano_Sec>{compute}</Compute_Interval_Nano_Sec>
			<First_Wave_Start_Nano_Sec>{first}</First_Wave_Start_Nano_Sec>
			<Wave_Interval_Nano_Sec>{interval}</Wave_Interval_Nano_Sec>
			<Wave_Count>{waves}</Wave_Count>
			<Address_Layout_Seed>{seed}</Address_Layout_Seed>
			<Record_Path_Prefix>{record_prefix}</Record_Path_Prefix>
		</IO_Flow_Parameter_Set_KV_Session>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def replay_workload(trace_name: str) -> str:
    """The open-loop replay workload.

    Deliberately one flow, so the flow owns the whole device and trace addresses
    are used as they stand.  Relay_Count 1 keeps the scheduler's time_offset at
    zero, which is what makes the trace's absolute timestamps absolute again.
    """
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_Trace_Based>
{STREAM_DETAILS}
			<File_Path>{trace_name}</File_Path>
			<Time_Unit>NANOSECOND</Time_Unit>
			<Relay_Count>1</Relay_Count>
			<Percentage_To_Be_Executed>100</Percentage_To_Be_Executed>
		</IO_Flow_Parameter_Set_Trace_Based>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


# ------------------------------------------------------------------- execution

def run(binary: Path, workdir: Path, cfg: str, wl: str):
    """Returns an object with .returncode/.stdout/.stderr (run_live_compat's
    own CompatResult, not a real subprocess.CompletedProcess -- see
    tests/common/live_exec.py), read by every call site below exactly as
    the subprocess.run(...) result this replaces was."""
    (workdir / "ssdconfig.xml").write_text(cfg)
    (workdir / "workload.xml").write_text(wl)
    # stdin is closed because PRINT_ERROR waits on cin.get() before exiting; a
    # run without it would hang here rather than fail.
    return run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=workdir, timeout=1800, label=f"{_MqsimPath(__file__).stem}:run")


def sha256(path: Path) -> str:
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def text_sha256(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


def per_request_rows(workdir: Path) -> list[dict]:
    """The one per-request log of the single flow in this run."""
    logs = sorted(workdir.glob("*.flow0.requests.csv"))
    if len(logs) != 1:
        return []
    with logs[0].open() as f:
        return list(csv.DictReader(f))


# The simulator derives this from the workload file name (main.cpp:396), so the
# exact path is knowable.  Globbing for "*_scenario_*.xml" and taking whatever
# sorts first would silently accept another run's document if one were ever
# present -- see tests/common/execution_record.py.
RESULT_DOC = "workload_scenario_1.xml"


def result_field(workdir: Path, name: str) -> str:
    """The first occurrence of an element in THIS run's result document.

    The counts are written as elements, not attributes, and the flow's own
    section comes first -- which is the one these checks are about.
    """
    doc = workdir / RESULT_DOC
    if not doc.is_file():
        return ""
    m = re.search(rf"<{name}>([^<]*)</{name}>", doc.read_text())
    return m.group(1) if m else ""


def physical_digest(workdir: Path) -> str:
    doc = workdir / RESULT_DOC
    if not doc.is_file():
        return ""
    m = DIGEST.search(doc.read_text())
    return m.group(1) if m else ""


# ------------------------------------------------- parsing and the validators
#
# Everything below works on parsed values, never on file text.  That is what
# lets the negative controls mutate a stream in memory and re-validate without
# relaunching the simulator -- and it means a mutation can never "fail" merely by
# making a file unparseable, because the mutated object is still well formed.

def parse_trace(text: str) -> list[tuple]:
    """(time_ns, device, lba, sectors, type_code) per line, in file order."""
    out = []
    for line in text.splitlines():
        if not line.strip():
            continue
        parts = line.split(" ")
        if len(parts) != 5:
            raise ValueError(f"trace line is not five space-separated fields: {line!r}")
        t, dev, lba, size, typ = parts
        out.append((int(t), int(dev), int(lba), int(size), typ))
    return out


def parse_sidecar(text: str) -> list[dict]:
    return list(csv.DictReader(text.splitlines()))


def validate_capture(trace: list[tuple], sidecar: list[dict]) -> list[str]:
    """Problems with a capture, as a list of messages.  Empty means consistent.

    The trace and the sidecar are the same requests written twice, so every
    shared field must agree and the ordering must be the same ordering.
    """
    problems = []
    if len(trace) != len(sidecar):
        problems.append(f"trace has {len(trace)} requests, sidecar has {len(sidecar)} rows")
        return problems                      # nothing below is meaningful now

    for i, (line, row) in enumerate(zip(trace, sidecar)):
        time_ns, _device, lba, sectors, _typ = line
        if int(row["line_no"]) != i:
            problems.append(f"row {i}: sidecar line_no is {row['line_no']}, expected {i}")
        if int(row["absolute_issue_time_ns"]) != time_ns:
            problems.append(f"row {i}: trace time {time_ns} != sidecar absolute "
                            f"{row['absolute_issue_time_ns']}")
        if int(row["lba"]) != lba:
            problems.append(f"row {i}: trace address {lba} != sidecar lba {row['lba']}")
        if int(row["size_sectors"]) != sectors:
            problems.append(f"row {i}: trace size {sectors} != sidecar size_sectors "
                            f"{row['size_sectors']}")
        rel = int(row["relative_issue_time_ns"])
        arrival = int(row["session_arrival_ns"])
        if rel != time_ns - arrival:
            problems.append(f"row {i}: relative {rel} != absolute {time_ns} - "
                            f"session arrival {arrival}")

    times = [line[0] for line in trace]
    if times != sorted(times):
        problems.append("trace timestamps are not monotonically non-decreasing, "
                        "which IOFlowTraceBased rejects outright")
    return problems


def validate_replay(trace: list[tuple], replayed: list[dict]) -> list[str]:
    """Problems with a replayed stream measured against the trace that produced it.

    Compares only what the five-column format actually carries: release time,
    address, size and direction, in order.  Request identity is deliberately NOT
    compared -- the trace encodes no session, layer, wave or logical request id,
    so there is no mapping to check and inventing one would test nothing.
    """
    problems = []
    if len(trace) != len(replayed):
        problems.append(f"trace has {len(trace)} requests, replay produced {len(replayed)}")
        return problems

    type_name = {READ_CODE: "READ", WRITE_CODE: "WRITE", TRIM_CODE: "TRIM"}
    for i, (line, row) in enumerate(zip(trace, replayed)):
        time_ns, _device, lba, sectors, typ = line
        if int(row["arrival_ns"]) != time_ns:
            problems.append(f"row {i}: scheduled release {time_ns} != replayed arrival "
                            f"{row['arrival_ns']}")
        if int(row["lba"]) != lba:
            problems.append(f"row {i}: address {lba} != replayed lba {row['lba']}")
        if int(row["sectors"]) != sectors:
            problems.append(f"row {i}: size {sectors} != replayed sectors {row['sectors']}")
        if row["type"] != type_name.get(typ, typ):
            problems.append(f"row {i}: type code {typ} != replayed type {row['type']}")
    return problems


# ----------------------------------------------------------------------- main

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    ap.add_argument("--keep", action="store_true", help="keep the working directories")
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    r = Result()

    root = Path(tempfile.mkdtemp(prefix="t9b-"))
    try:
        cfg = with_per_request_log(BASE_CFG)
        capture_wl = kv_session_workload("cap")
        replay_wl = replay_workload("cap.trace")

        # ---------------------------------------------------------- 1. capture
        cap_a = root / "capture_a"
        cap_a.mkdir()
        proc = run(binary, cap_a, cfg, capture_wl)
        if not r.check(proc.returncode == 0, "capture run completes",
                       f"rc={proc.returncode} {(proc.stdout + proc.stderr)[-200:]}"):
            return report(r)

        artifacts = {suffix: cap_a / f"cap{suffix}" for suffix in
                     (".trace", ".sidecar.csv", ".requests.csv", ".layers.csv", ".sessions.csv")}
        missing = [s for s, p in artifacts.items() if not p.is_file()]
        if not r.check(not missing, "the capture writes all five artifacts from one "
                       "Record_Path_Prefix", f"missing {missing}"):
            return report(r)

        trace = parse_trace(artifacts[".trace"].read_text())
        sidecar = parse_sidecar(artifacts[".sidecar.csv"].read_text())
        captured_log = per_request_rows(cap_a)

        r.check(len(trace) == EXPECTED_REQUESTS,
                f"the capture holds {EXPECTED_REQUESTS} requests "
                f"({LAYERS} layers x {REQS_PER_LAYER} per layer x {WAVES} waves)",
                f"got {len(trace)}")
        r.check(all(len(line) == 5 for line in trace),
                "every trace line carries the documented five fields")
        r.check(all(line[4] == READ_CODE for line in trace),
                "every captured request is a read, as the KV-session workload is read-only")
        r.check(all(line[1] == 0 for line in trace),
                "the device column is 0 throughout")

        # ---------------------------------------------- 2. capture invariants
        problems = validate_capture(trace, sidecar)
        r.check(not problems, "trace and sidecar agree on count, order, address, size "
                "and issue time", "; ".join(problems[:3]))

        line_nos = [int(row["line_no"]) for row in sidecar]
        r.check(len(set(line_nos)) == len(line_nos) == EXPECTED_REQUESTS,
                "no capture row is lost or duplicated: line numbers are unique and complete",
                f"{len(set(line_nos))} distinct of {len(line_nos)}")

        with artifacts[".requests.csv"].open() as f:
            kv_requests = list(csv.DictReader(f))
        r.check(len(kv_requests) == EXPECTED_REQUESTS,
                "the generator's own request record agrees on the request count",
                f"got {len(kv_requests)}")
        # The unit difference between the two capture files, checked rather than assumed.
        r.check(all(int(row["size_bytes"]) == int(side["size_sectors"]) * SECTOR_BYTES
                    for row, side in zip(kv_requests, sidecar)),
                "requests.csv reports BYTES where the trace and sidecar report SECTORS, "
                f"and the two differ by exactly {SECTOR_BYTES}")
        r.check(all(int(row["issue_time_ns"]) == line[0]
                    for row, line in zip(kv_requests, trace)),
                "every trace line is a request the generator actually issued, at the "
                "time the generator recorded issuing it")

        r.check(len(captured_log) == EXPECTED_REQUESTS,
                "the capture run's per-request log has one row per captured request",
                f"got {len(captured_log)}")
        r.check(all(int(row["arrival_ns"]) == line[0]
                    for row, line in zip(captured_log, trace)),
                "boundary A: the trace time is the request's Arrival_time, so trace time, "
                "sidecar absolute time and arrival_ns are one value")
        r.check(result_field(cap_a, "Request_Count") == str(EXPECTED_REQUESTS),
                "the capture's result document counts the same requests",
                result_field(cap_a, "Request_Count"))

        # ------------------------------------------------------------ 3. replay
        rep_a = root / "replay_a"
        rep_a.mkdir()
        shutil.copy(artifacts[".trace"], rep_a / "cap.trace")
        proc = run(binary, rep_a, cfg, replay_wl)
        if not r.check(proc.returncode == 0, "replay run completes",
                       f"rc={proc.returncode} {(proc.stdout + proc.stderr)[-200:]}"):
            return report(r)

        replayed = per_request_rows(rep_a)
        r.check(len(replayed) == EXPECTED_REQUESTS,
                "replay consumes every captured request and invents none",
                f"got {len(replayed)}")
        problems = validate_replay(trace, replayed)
        r.check(not problems, "the replayed stream matches the captured stream on release "
                "time, address, size and direction, in order", "; ".join(problems[:3]))
        r.check(result_field(rep_a, "Request_Count") == str(EXPECTED_REQUESTS),
                "the replay's result document counts the same requests",
                result_field(rep_a, "Request_Count"))
        r.check(result_field(rep_a, "Read_Request_Count") == str(EXPECTED_REQUESTS)
                and result_field(rep_a, "Write_Request_Count") == "0",
                "replay reproduces the direction mix: all reads, no writes")
        r.check(physical_digest(cap_a) == physical_digest(rep_a) != "",
                "capture and replay ran on the same physical configuration",
                f"{physical_digest(cap_a)} vs {physical_digest(rep_a)}")

        # ------------------------------------------------- 4. timing boundaries
        r.check(all(int(row["enqueue_ns"]) >= int(row["arrival_ns"]) for row in replayed),
                "boundary B never precedes boundary A: admission cannot happen before "
                "the scheduled release")
        r.check(all(int(row["enqueue_ns"]) == int(row["arrival_ns"]) + SUBMISSION_DELAY_NS
                    for row in replayed),
                "with queues uncongested at this depth, admission follows release by "
                f"exactly the configured {SUBMISSION_DELAY_NS} ns submission delay")
        r.check(all(int(row["device_response_ns"]) == int(row["completion_ns"]) - int(row["enqueue_ns"])
                    for row in replayed),
                "boundary D is internally consistent: device response is completion "
                "minus admission")
        # Same binary, same configuration, same physical digest and -- just checked --
        # the same arrival stream.  The device is deterministic, so completions are
        # comparable and equality is the expected outcome rather than a coincidence.
        divergent = [i for i, (a, b) in enumerate(zip(captured_log, replayed))
                     if a["completion_ns"] != b["completion_ns"]]
        r.check(not divergent,
                "boundary D matches too: an identical arrival stream on an identical "
                "device completes at identical times",
                f"{len(divergent)} rows differ, first at {divergent[:1]}")

        # ----------------------------------- 5. the open-loop limitation, shown
        # A closed loop reacts to slower storage; a replay cannot, because the
        # reaction is already fixed in the timestamps it is replaying.
        slow_cfg = with_per_request_log(slower_reads(BASE_CFG))
        cap_slow = root / "capture_slow"
        cap_slow.mkdir()
        run(binary, cap_slow, slow_cfg, capture_wl)
        rep_slow = root / "replay_slow"
        rep_slow.mkdir()
        shutil.copy(artifacts[".trace"], rep_slow / "cap.trace")
        run(binary, rep_slow, slow_cfg, replay_wl)

        slow_trace = parse_trace((cap_slow / "cap.trace").read_text())
        slow_replay = per_request_rows(rep_slow)
        fast_times = [line[0] for line in trace]
        slow_times = [line[0] for line in slow_trace]
        replayed_times = [int(row["arrival_ns"]) for row in slow_replay]

        r.check(slow_times != fast_times,
                "closed-loop generation ADAPTS: on slower storage the KV session issues "
                "its later requests at different times",
                f"fast {fast_times[:5]} vs slow {slow_times[:5]}")
        r.check(replayed_times == fast_times,
                "replay does NOT adapt: on that same slower storage it still releases at "
                "the originally captured times")
        r.check(replayed_times != slow_times,
                "so captured storage-stream fidelity is NOT closed-loop generator "
                "equivalence -- the replay reproduces the stream, not the decisions "
                "that produced it")

        # ------------------------------------------------------ 6. determinism
        cap_b = root / "capture_b"
        cap_b.mkdir()
        run(binary, cap_b, cfg, capture_wl)
        rep_b = root / "replay_b"
        rep_b.mkdir()
        shutil.copy(cap_b / "cap.trace", rep_b / "cap.trace")
        run(binary, rep_b, cfg, replay_wl)

        r.check(sha256(artifacts[".trace"]) == sha256(cap_b / "cap.trace"),
                "two independent capture runs produce a byte-identical trace")
        r.check(sha256(artifacts[".sidecar.csv"]) == sha256(cap_b / "cap.sidecar.csv"),
                "and a byte-identical sidecar")

        # ---- T9d-3b: the identities this file treats as portable ------------
        # The two hashes just compared are the only artifact identities this test
        # freezes, so they are the ones that must not inherit the checkout
        # location.  This is deliberately NOT a rule about input paths: a
        # TraceBased workload may legitimately name an absolute File_Path, and
        # the result document may carry execution-specific path information.
        # What must hold is that nothing portable depends on either.
        checkout_root = str(REPO)
        carriers = [name for name, path in (("cap.trace", artifacts[".trace"]),
                                            ("cap.sidecar.csv", artifacts[".sidecar.csv"]))
                    if checkout_root in path.read_text(errors="replace")]
        r.check(not carriers,
                "portable identity: neither the captured trace nor its sidecar carries "
                "the checkout root, so their frozen hashes stay location-independent",
                f"carrying it: {carriers}")

        # The replay must consume THIS capture's trace, not merely a file of the
        # same name: the fixture's relative File_Path is resolved against the
        # replay's own execution directory, into which the capture's bytes were
        # copied.
        named = re.search(r"<File_Path>([^<]*)</File_Path>", replay_wl)
        r.check(named is not None and not Path(named.group(1)).is_absolute(),
                "portable identity: the replay fixture names its trace relatively, so "
                "the workload document itself carries no checkout location",
                named.group(1) if named else "no File_Path")
        r.check(named is not None
                and sha256(rep_a / named.group(1)) == sha256(artifacts[".trace"]),
                "portable identity: and that relative name resolves to the bytes this "
                "capture produced")
        replay_b_rows = per_request_rows(rep_b)
        r.check([tuple(row.values()) for row in replayed] ==
                [tuple(row.values()) for row in replay_b_rows],
                "two independent replay runs produce identical request rows, timing "
                "fields included")

        # ------------------------------------------- 7. negative controls
        # Mutations are applied to PARSED streams, so each stays syntactically
        # valid and the validator must reject it for the intended reason.  No
        # committed fixture is touched and the simulator is not relaunched.
        base_problems = validate_capture(trace, sidecar)
        r.check(not base_problems, "control: the unmutated capture validates clean")
        r.check(not validate_replay(trace, replayed),
                "control: the unmutated replay validates clean")

        dropped = trace[:10] + trace[11:]
        r.check(bool(validate_replay(dropped, replayed)),
                "negative: a missing request is detected")

        bad_addr = list(trace)
        bad_addr[7] = (bad_addr[7][0], bad_addr[7][1], bad_addr[7][2] + 64,
                       bad_addr[7][3], bad_addr[7][4])
        r.check(bool(validate_replay(bad_addr, replayed)),
                "negative: an altered request address is detected")

        bad_size = list(trace)
        bad_size[3] = (bad_size[3][0], bad_size[3][1], bad_size[3][2],
                       bad_size[3][3] + 8, bad_size[3][4])
        r.check(bool(validate_replay(bad_size, replayed)),
                "negative: an altered request size is detected")

        bad_type = list(trace)
        bad_type[5] = (bad_type[5][0], bad_type[5][1], bad_type[5][2],
                       bad_type[5][3], WRITE_CODE)
        r.check(bool(validate_replay(bad_type, replayed)),
                "negative: a changed operation type is detected")

        bad_time = list(trace)
        bad_time[20] = (bad_time[20][0] + 1, bad_time[20][1], bad_time[20][2],
                        bad_time[20][3], bad_time[20][4])
        r.check(bool(validate_replay(bad_time, replayed)),
                "negative: a changed scheduled timestamp is detected")

        r.check(bool(validate_capture(trace, sidecar[:-1])),
                "negative: a trace/sidecar row-count mismatch is detected")

        bad_sidecar_lba = [dict(row) for row in sidecar]
        bad_sidecar_lba[12]["lba"] = str(int(bad_sidecar_lba[12]["lba"]) + 64)
        r.check(bool(validate_capture(trace, bad_sidecar_lba)),
                "negative: a trace/sidecar address disagreement is detected")

        bad_sidecar_time = [dict(row) for row in sidecar]
        bad_sidecar_time[4]["absolute_issue_time_ns"] = \
            str(int(bad_sidecar_time[4]["absolute_issue_time_ns"]) + 1)
        r.check(bool(validate_capture(trace, bad_sidecar_time)),
                "negative: a trace/sidecar issue-time disagreement is detected")

        # --------------------------------------------------------- provenance
        print("  --- provenance ---")
        for label, value in (
                ("binary SHA-256", sha256(binary)),
                ("ssdconfig SHA-256", text_sha256(cfg)),
                ("capture workload SHA-256", text_sha256(capture_wl)),
                ("replay workload SHA-256", text_sha256(replay_wl)),
                ("physical digest", physical_digest(cap_a)),
                ("captured trace SHA-256", sha256(artifacts[".trace"])),
                ("captured sidecar SHA-256", sha256(artifacts[".sidecar.csv"])),
                ("address layout seed", "0"),
                ("device seed", "1 (from the base configuration)"),
                ("requests captured / replayed", f"{len(trace)} / {len(replayed)}")):
            print(f"      {label:30s} {value}")

        return report(r)
    finally:
        if args.keep:
            print(f"  (working directories kept under {root})")
        else:
            shutil.rmtree(root, ignore_errors=True)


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
