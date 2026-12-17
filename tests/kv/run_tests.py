#!/usr/bin/env python3
"""Correctness and characterization harness for the two current KV flows.

Two KV implementations are kept side by side through the behavioural freeze:

  IOFlowKvGen      trace-driven, library-backed (src/kvgen), reads and writes
  IOFlowKVSession  synthetic waves/sessions/layers, self-contained, read-only

They are NOT versions of one flow and this harness does not compare them to each
other.  It asserts each one's own current behaviour, and records a
characterization baseline per flow so that the later convergence onto a single KV
generator has something to be equivalent to.

Every run happens in a temporary directory outside the source tree, so the
harness never writes generated output into the repository.  The simulator binary
is never guessed: pass --binary or set MQSIM_BIN, and its path and SHA-256 are
printed before anything runs, so a result is attributable to a build.

  tests/kv/run_tests.py --binary ./MQSim
  tests/kv/run_tests.py --binary ./MQSim --update-baselines   # re-record

Characterization baselines live in tests/kv/baselines/*.json and are asserted,
not merely recorded.  A baseline is a description of what the code does today -
NOT a statement that the behaviour is correct.  Anything suspected wrong is
listed in the stage's defect classification instead of being frozen silently.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import re
import shutil
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from pathlib import Path, PurePosixPath

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
BASELINE_DIR = HERE / "baselines"
TRACE = REPO / "tests" / "kvgen" / "traces" / "conversation_trace.jsonl"
# The frozen characterization checks read their OWN pinned configuration, not the
# product reference.  Reading the reference made the oracle track every product
# default change silently -- see the banner in that file.
SSDCONFIG = REPO / "tests" / "kv" / "ssdconfig-frozen-reference.xml"
# Drain fixtures (Stage 5E.2).  Small, single-request traces that reproduce the
# end-of-workload lifecycle defect without the 9,360-operation experiment.
DRAIN_TINY = HERE / "traces" / "drain_tiny.jsonl"        # 8 whole blocks
DRAIN_ZERO = HERE / "traces" / "drain_zero_ops.jsonl"    # 1 partial block, skipped
DRAIN_BURST = HERE / "traces" / "drain_burst.jsonl"      # 512 whole blocks
SSDCONFIG_SHALLOW = HERE / "ssdconfig-shallow-queue.xml"  # IO_Queue_Depth 16
# Engine-clock fixture.  Request 0 at t=0 writes an 8-block prefix; request 1 at
# t=1 s reuses all 8 and adds a ninth.  A second is several orders of magnitude
# longer than the device needs for eight 4 KiB writes, so every prefix block MUST
# be readable by the time request 1 looks it up.
CLOCK_REUSE = HERE / "traces" / "clock_reuse.jsonl"

SECTOR = 512


# --------------------------------------------------------------------------- util

class Result:
    def __init__(self) -> None:
        self.passed: list[str] = []
        self.failed: list[tuple[str, str]] = []
        self.skipped: list[tuple[str, str]] = []

    def check(self, ok: bool, what: str, detail: str = "") -> bool:
        if ok:
            self.passed.append(what)
        else:
            self.failed.append((what, detail))
        return ok

    def skip(self, what: str, why: str) -> None:
        self.skipped.append((what, why))


# Per-run wall-clock ceiling.  This was 1800 s while IOFlowKvGen was silently
# dropping most of its operations (Stage 5E.1); with the drain fixed the
# characterized configurations do roughly 22x the device work, and the Limit=60
# configuration exceeds half an hour on this host.  Raised so the suite can
# actually run the workload it claims to characterize - a timeout is harness
# plumbing, not an assertion, and cutting the workload down to fit the old
# ceiling would have been weakening the test to make it pass.  Override with
# --timeout or MQSIM_KV_TIMEOUT for a slower or faster machine.
RUN_TIMEOUT_S = int(os.environ.get("MQSIM_KV_TIMEOUT", "21600"))


# The shared execution contract (T9d-2).  Loaded rather than reimplemented: this
# suite must not grow a second way to hash a binary or decide which result
# document belongs to which run.
EXEC = None


def _exec_module():
    """Loaded lazily so importing this module stays cheap for its many callers."""
    global EXEC
    if EXEC is None:
        import importlib.util
        spec = importlib.util.spec_from_file_location(
            "execution_record", REPO / "tests" / "common" / "execution_record.py")
        EXEC = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(EXEC)
    return EXEC


def run_flow(binary: Path, workload_text: str, workdir: Path,
             ssdconfig: Path | None = None, *, required: tuple = (),
             expect_failure: bool = False, env: dict | None = None) -> dict:
    """Run one scenario under the execution contract and return its artifacts.

    Thirteen scenarios come through here and eight of them never looked at the
    exit code.  Because each guarded its assertions on `result_xml` being
    truthy, a failed run did not report a failure -- it quietly SKIPPED its
    checks, so the suite got smaller instead of redder.  The contract now
    settles execution validity before any result is handed back: the directory
    must hold no earlier result, the binary is hashed before the launch and
    again after, a non-zero exit is refused, the result is read from its exact
    expected path, and declared artifacts must exist.

    `expect_failure` is for the one case that asserts a configuration is
    REJECTED.  Its outcome is returned rather than raised, with the status still
    reporting an invocation failure, so an intentional negative can never read
    as success.
    """
    started = time.monotonic()
    ex = _exec_module()
    cfg_path = ssdconfig or SSDCONFIG
    try:
        wd = ex.fresh_execution_dir(workdir.parent, workdir.name)
        record = ex.execute(binary=binary, workdir=wd,
                            inputs={"ssdconfig.xml": Path(cfg_path).read_text(),
                                    "workload.xml": workload_text},
                            argv_tail=["-i", "ssdconfig.xml", "-w", "workload.xml"],
                            repo=REPO, required_artifacts=required, env=env,
                            require_success=not expect_failure,
                            timeout=RUN_TIMEOUT_S)
    except ex.ExecutionProblem as problem:
        seconds = round(time.monotonic() - started, 1)
        print(f"  [run] {workdir.name}: {seconds}s  [{problem.status}]", flush=True)
        return {"returncode": -1, "stdout": "", "stderr": problem.message,
                "dir": workdir, "seconds": seconds, "result_xml": None,
                "status": problem.status, "problem": problem.message, "record": None}
    seconds = round(time.monotonic() - started, 1)
    print(f"  [run] {workdir.name}: {seconds}s", flush=True)
    produced = Path(record["invocation"]["working_directory"])
    if record["status"] in ex.RAN_SUCCESSFULLY:
        ex.write_record(record, produced)
    return {"returncode": record["observed"]["return_code"],
            "stdout": record["stdout"], "stderr": record.get("stderr", ""),
            "dir": produced,
            "seconds": seconds, "result_xml": record["result_xml"],
            "status": record["status"], "problem": "", "record": record}


def ran(r: "Result", case: str, out: dict) -> bool:
    """Did this invocation actually run and produce its artifacts?

    Recorded as a check so a failed run REPORTS, instead of skipping its
    assertions and quietly shrinking the suite.
    """
    ok = out.get("status") in _exec_module().RAN_SUCCESSFULLY and out["result_xml"]
    r.check(bool(ok), f"{case}: the invocation is execution-verified",
            f"[{out.get('status')}] {out.get('problem') or out.get('stderr', '')[:120]}")
    return bool(ok)


def xml_field(text: str, tag: str) -> str | None:
    m = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", text or "")
    return m.group(1) if m else None


def summary_line(stdout: str) -> tuple[int, int] | None:
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", stdout)
    return (int(m.group(1)), int(m.group(2))) if m else None


def read_csv(path: Path) -> list[dict]:
    if not path.exists():
        return []
    with path.open() as f:
        return list(csv.DictReader(f))


def sha(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


def file_sha256(path) -> str:
    """The CONTENT identity of an input file, independent of where it sits."""
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


# ------------------------------------------------- T9d-1 input identity
#
# A baseline used to record only what came OUT of a run.  Nothing said which
# bytes went in, so a changed configuration or a quietly edited trace showed up
# only if it happened to move a number -- and an input change that did not move
# one was invisible.  These bind each frozen expectation to the inputs that
# produced it, and the consumers check them BEFORE accepting any result.
#
# WHY A WORKLOAD IDENTITY RATHER THAN A HASH OF THE WORKLOAD XML.  The generated
# KvGen and MoE workloads name their trace by ABSOLUTE path, so the raw document
# differs between two checkouts of the same commit.  Measured: the kvgen workload
# hashes f2e93dd2... here and 7dfff9a9... in a second checkout.  Freezing that
# would pin the baseline to one machine's directory layout -- the defect T9a
# removed from the kvgen result hash.
#
# So exactly one substitution is made: the <Trace> element's PATH is replaced by
# that trace's own CONTENT hash.  Nothing else changes.  Every workload
# parameter, the flow type, the seeds and the placement, cache and scheduling
# settings stay in the identity verbatim; what leaves is the directory, which
# says only where the repository happens to live.  The trace is not dropped from
# the identity -- it is represented by something stronger than its path, so an
# edited trace at an unchanged path still changes the identity.
#
# A workload with no <Trace> -- the KV session is generated, not replayed -- is
# already path-independent and passes through untouched.

_TRACE_ELEMENT = re.compile(r"(<Trace>)([^<]*)(</Trace>)")


def workload_identity(xml: str) -> str:
    """SHA-256 of a workload document with its trace path replaced by content.

    Raises if a named trace is absent: an identity cannot be computed from a
    file that is not there, and silently hashing the path instead would be
    exactly the path dependence this avoids.
    """
    def by_content(m):
        trace = Path(m.group(2))
        if not trace.is_file():
            raise FileNotFoundError(
                f"the workload names a trace that does not exist: {m.group(2)}")
        return m.group(1) + file_sha256(trace) + m.group(3)

    return sha(_TRACE_ELEMENT.sub(by_content, xml))


DIGEST_ELEMENT = re.compile(r'<Physical_Configuration_Provenance\s+Digest="([0-9a-f]{16})"')


def physical_digest(result_xml: str) -> str:
    """The EFFECTIVE physical digest, read from the run's own output.

    Read rather than recomputed: the digest resolves Backend_Queue_Depth's zero
    sentinel through the subsystem builder's rule, so hashing the raw SSD XML
    would give a different answer for the same device.
    """
    m = DIGEST_ELEMENT.search(result_xml or "")
    return m.group(1) if m else ""


def check_inputs(r: "Result", case: str, expected: dict, observed: dict) -> bool:
    """Verify input identity before any result is accepted.

    Each mismatch is reported as its own category so a failure says WHICH input
    moved, rather than only that something did.
    """
    ok = True
    for field_name, label in (("ssdconfig_sha256", "SSD configuration content"),
                              ("trace_sha256", "input trace content"),
                              ("workload_identity_sha256", "workload identity"),
                              ("physical_digest", "PhysicalConfigDigest")):
        if field_name not in expected:
            continue
        want, have = expected[field_name], observed.get(field_name)
        if have is None:
            ok = r.check(False, f"{case} input identity: {label} is available",
                         f"the run produced no {field_name}") and ok
            continue
        ok = r.check(want == have, f"{case} input identity: {label} matches the baseline",
                     f"baseline {want!r}, observed {have!r}") and ok
    return ok


# The KvGen flow's simulation-object name is built as "Host.IO_Flow.KvGen." plus
# the trace it was given, and the harness hands it an ABSOLUTE path derived from
# the repository root.  So that one value carries the checkout location into the
# result document, and with it into any hash taken over the document.
#
# Measured, same binary and same trace bytes, from two checkouts: the documents
# are 521 lines each and differ on exactly ONE line -- this element.  Every
# numerical field, every timing measurement and the physical-configuration digest
# are identical.  The frozen digest was therefore never portable; it recorded one
# machine's directory layout alongside the simulation result.
_KVGEN_FLOW_NAME = re.compile(r"(<Name>Host\.IO_Flow\.KvGen\.)([^<]*)(</Name>)")


def normalize_result_xml(text: str) -> str:
    """The KvGen result document with its flow name reduced to the trace BASENAME.

    Only that one value changes.  The basename is kept rather than dropped so the
    name still says which trace ran; what goes is the directory, which says only
    where the repository happens to live.  The document's other <Name> --
    SSDDevice.HostInterface -- carries no path and is left exactly as it is, as is
    every other line.

    Exactly one match is required.  If the element is missing, or appears more
    than once, the flow can no longer be identified unambiguously and this raises
    rather than falling back on a broad substitution that could hide a real
    difference.
    """
    def to_basename(m):
        return m.group(1) + PurePosixPath(m.group(2)).name + m.group(3)

    out, n = _KVGEN_FLOW_NAME.subn(to_basename, text)
    if n != 1:
        raise AssertionError(
            "the KvGen flow name must appear exactly once in the result document, "
            f"found {n}; refusing to normalize a document this rule does not fit")
    return out


# ----------------------------------------------------------------- workload text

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


def kvsession_xml(*, layers=4, reqs=8, size=64, depth=4, compute=100000,
                  first=1000, interval=20000000, waves=3, seed=0,
                  slots=1, slot=0, prefix="kvsession") -> str:
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_KV_Session>
{STREAM_DETAILS}
			<Session_Slot_Index>{slot}</Session_Slot_Index>
			<Active_Session_Slots>{slots}</Active_Session_Slots>
			<Layers_Per_Session>{layers}</Layers_Per_Session>
			<Requests_Per_Layer>{reqs}</Requests_Per_Layer>
			<Request_Size_Sectors>{size}</Request_Size_Sectors>
			<Max_Outstanding_Requests>{depth}</Max_Outstanding_Requests>
			<Compute_Interval_Nano_Sec>{compute}</Compute_Interval_Nano_Sec>
			<First_Wave_Start_Nano_Sec>{first}</First_Wave_Start_Nano_Sec>
			<Wave_Interval_Nano_Sec>{interval}</Wave_Interval_Nano_Sec>
			<Wave_Count>{waves}</Wave_Count>
			<Address_Layout_Seed>{seed}</Address_Layout_Seed>
			<Record_Path_Prefix>{prefix}</Record_Path_Prefix>
		</IO_Flow_Parameter_Set_KV_Session>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def kvgen_xml(*, limit=6, block_tokens=512, max_io=1024, retain_gb=1.0,
              eviction="LRU", gpu_tokens=0, concurrent=4, fs="none",
              trace: Path | None = None, gpu_sched=False, sched_kv_tokens=500000,
              latency_out="", bytes_per_token=0, dispatch_put_us=None,
              save_decode_cache=False, immediate_visibility=None) -> str:
    # Bytes_Per_Token overrides the model geometry, which is how a fixture gets
    # blocks small enough to be one device command each.  Dispatch_Put_us is the
    # per-put dispatcher cost that stamps successive blocks later and later; it
    # is the reason held operations exist at all, so the drain cases set it
    # explicitly rather than relying on the 86.0 default.
    extra = ""
    if bytes_per_token:
        extra += f"\n\t\t\t<Bytes_Per_Token>{bytes_per_token}</Bytes_Per_Token>"
    if dispatch_put_us is not None:
        extra += f"\n\t\t\t<Dispatch_Put_us>{dispatch_put_us}</Dispatch_Put_us>"
    if save_decode_cache:
        extra += "\n\t\t\t<Save_Decode_Cache>true</Save_Decode_Cache>"
    # Emitted only when asked for, so every pre-existing fixture's workload (and
    # therefore its recorded workload identity) is byte-identical to before.
    if immediate_visibility is not None:
        extra += ("\n\t\t\t<Immediate_Visibility>"
                  f"{'true' if immediate_visibility else 'false'}</Immediate_Visibility>")
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_KvGen>
{STREAM_DETAILS}
			<Trace>{trace or TRACE}</Trace>
			<Trace_Format>AUTO</Trace_Format>
			<Block_Tokens>{block_tokens}</Block_Tokens>
			<Time_Scale>1.0</Time_Scale>
			<Limit>{limit}</Limit>
			<Model>qwen3-8b</Model>
			<Retain_GB>{retain_gb}</Retain_GB>
			<Eviction>{eviction}</Eviction>
			<Alloc_Granularity>4096</Alloc_Granularity>
			<Max_IO_Sectors>{max_io}</Max_IO_Sectors>
			<Fs_Model>{fs}</Fs_Model>
			<Gpu_Tier_Tokens>{gpu_tokens}</Gpu_Tier_Tokens>
			<Max_Concurrent_Requests>{concurrent}</Max_Concurrent_Requests>
			<Gpu_Sched>{'true' if gpu_sched else 'false'}</Gpu_Sched>
			<Gpu_KV_Tokens>{sched_kv_tokens}</Gpu_KV_Tokens>
			<Latency_Out>{latency_out}</Latency_Out>{extra}
		</IO_Flow_Parameter_Set_KvGen>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


# ----------------------------------------------- closed-loop layer semantics
#
# T9c-1.  These predicates check the KV session's layer state machine: when
# compute may begin, how long it lasts, when the next layer may issue, and how
# many reads may be outstanding at once.  They are pure functions over parsed
# records so the mutation controls below can feed them corrupted-but-well-formed
# data without relaunching the simulator.
#
# WHY THEY READ requests.csv RATHER THAN THE LAYER RECORD'S OWN COLUMNS.  The
# layer writer emits ONE variable, layer_last_completion_, into THREE columns:
# last_completion_ns, compute_start_ns, and -- plus the compute interval --
# compute_end_ns.  So "compute_start_ns == last_completion_ns" and
# "compute_end_ns - compute_start_ns == compute" are both true by construction of
# the writer; they would pass even if the flow computed at entirely the wrong
# time.  Every barrier and duration below is therefore derived from the
# independently written per-request completion times, or from the next layer's
# own observed issue time.  Do not "simplify" these back onto the layer columns.

def _int(row, key):
    return int(row[key])


def layer_requests(requests: list[dict]) -> dict:
    """{(logical_session_id, layer_id): [request row, ...]}"""
    out: dict = {}
    for q in requests:
        out.setdefault((_int(q, "logical_session_id"), _int(q, "layer_id")), []).append(q)
    return out


def check_layer_barrier(layers_csv, requests, expected_per_layer):
    """Compute begins exactly when the layer's last required read completes.

    finishLayer() runs inside the completion handler of the final read, with no
    event and no queue between them, so this is an equality the implementation
    guarantees rather than an accident of one fixture.  An empty or short layer
    is a violation, not a vacuous pass.
    """
    per = layer_requests(requests)
    violations = []
    for l in layers_csv:
        key = (_int(l, "logical_session_id"), _int(l, "layer_id"))
        rows = per.get(key, [])
        if len(rows) != expected_per_layer:
            violations.append(f"session {key[0]} layer {key[1]}: {len(rows)} requests, "
                              f"expected {expected_per_layer}")
            continue
        last = max(_int(q, "completion_time_ns") for q in rows)
        if _int(l, "compute_start_ns") != last:
            violations.append(f"session {key[0]} layer {key[1]}: compute starts at "
                              f"{l['compute_start_ns']}, last read completed at {last}")
    return violations


def check_compute_duration(layers_csv, requests, compute_ns):
    """The modelled compute interval, measured without the layer's own endpoints.

    The next layer's issue time is observed independently (beginLayer records
    Simulator->Time() when the COMPUTE_DONE event fires), and the previous
    layer's last completion comes from the request records.  Their difference is
    the interval the model actually spent, and it must equal the configured one.
    Only transitions WITHIN a session are measured: the gap across a session
    boundary is the wave schedule, not a compute interval.
    """
    per = layer_requests(requests)
    violations, measured = [], 0
    for sid in sorted({_int(l, "logical_session_id") for l in layers_csv}):
        rows = sorted((l for l in layers_csv if _int(l, "logical_session_id") == sid),
                      key=lambda l: _int(l, "layer_id"))
        for prev, nxt in zip(rows, rows[1:]):
            key = (sid, _int(prev, "layer_id"))
            if not per.get(key):
                violations.append(f"session {sid} layer {key[1]}: no requests to measure from")
                continue
            last = max(_int(q, "completion_time_ns") for q in per[key])
            measured += 1
            if _int(nxt, "layer_issue_time_ns") - last != compute_ns:
                violations.append(
                    f"session {sid} layer {key[1]}->{nxt['layer_id']}: compute lasted "
                    f"{_int(nxt, 'layer_issue_time_ns') - last} ns, configured {compute_ns}")
    return violations, measured


def check_layer_transition(layers_csv):
    """The next layer issues exactly when the previous layer's compute ends.

    COMPUTE_DONE is a self-event on the flow and nothing can defer it, so this is
    an equality rather than a lower bound.  Independent of the barrier check: it
    relates one layer's derived end to the NEXT layer's observed issue time.
    """
    violations, measured = [], 0
    for sid in sorted({_int(l, "logical_session_id") for l in layers_csv}):
        rows = sorted((l for l in layers_csv if _int(l, "logical_session_id") == sid),
                      key=lambda l: _int(l, "layer_id"))
        for prev, nxt in zip(rows, rows[1:]):
            measured += 1
            if _int(nxt, "layer_issue_time_ns") != _int(prev, "compute_end_ns"):
                violations.append(f"session {sid} layer {nxt['layer_id']}: issues at "
                                  f"{nxt['layer_issue_time_ns']}, previous compute ended at "
                                  f"{prev['compute_end_ns']}")
    return violations, measured


def check_no_io_during_compute(layers_csv, requests):
    """A session issues nothing while it is computing.

    The interval is half-open: [compute_start, compute_end).  A request issued at
    exactly compute_end is the NEXT layer's first read -- the normal case, not a
    violation.  Only the computing session's own requests are considered; another
    session running concurrently is free to issue.
    """
    violations = []
    for l in layers_csv:
        sid = _int(l, "logical_session_id")
        lo, hi = _int(l, "compute_start_ns"), _int(l, "compute_end_ns")
        during = [q for q in requests
                  if _int(q, "logical_session_id") == sid and lo <= _int(q, "issue_time_ns") < hi]
        if during:
            violations.append(f"session {sid} layer {l['layer_id']}: {len(during)} request(s) "
                              f"issued during compute [{lo}, {hi})")
    return violations


def check_nothing_outstanding_at_compute(layers_csv, requests):
    """Every read of a layer has completed by the time that layer computes.

    Completion AT compute_start is completion, not outstanding: the last read is
    what starts the compute, so equality is required to pass.
    """
    per = layer_requests(requests)
    violations = []
    for l in layers_csv:
        key = (_int(l, "logical_session_id"), _int(l, "layer_id"))
        start = _int(l, "compute_start_ns")
        late = [q for q in per.get(key, []) if _int(q, "completion_time_ns") > start]
        if late:
            violations.append(f"session {key[0]} layer {key[1]}: {len(late)} read(s) still "
                              f"outstanding when compute began at {start}")
    return violations


def peak_outstanding(rows):
    """Greatest number of reads in flight at once, from issue/completion events.

    At an equal timestamp a completion is applied before an issue, because that
    is the order the flow itself uses: the completion handler decrements the
    outstanding count and only then refills the layer queue.  Counting the issue
    first would report a depth the flow never actually held.
    """
    events = [(_int(q, "issue_time_ns"), +1) for q in rows]
    events += [(_int(q, "completion_time_ns"), -1) for q in rows]
    events.sort(key=lambda e: (e[0], e[1]))
    current = peak = 0
    for _t, delta in events:
        current += delta
        peak = max(peak, current)
    return peak



# ------------------------------------------------------------- IOFlowKVSession

def test_kvsession(binary: Path, root: Path, r: Result) -> dict:
    """Part 7: current behaviour of IOFlowKVSession, from a real run."""
    layers, reqs, size, depth, compute = 4, 8, 64, 4, 100000
    first, interval, waves = 1000, 20000000, 3
    workload_xml = kvsession_xml()
    run = run_flow(binary, workload_xml, root / "kvsession")
    d = run["dir"]

    r.check(run["returncode"] == 0, "KVSession: the run completes",
            f"exit {run['returncode']}")

    # T9d-1: which bytes went in, checked before any result below is believed.
    _base = json.loads((BASELINE_DIR / "kvsession.json").read_text())
    check_inputs(r, "KVSession", _base.get("inputs", {}), {
        "ssdconfig_sha256": file_sha256(SSDCONFIG),
        "workload_identity_sha256": workload_identity(workload_xml),
        "physical_digest": physical_digest(run["result_xml"] or ""),
    })
    if run["result_xml"] is None:
        r.check(False, "KVSession: a result file is produced")
        return {}

    requests = read_csv(d / "kvsession.requests.csv")
    layers_csv = read_csv(d / "kvsession.layers.csv")
    sessions = read_csv(d / "kvsession.sessions.csv")

    # A. request arrival - waves are exogenous and land on the configured schedule
    arrivals = sorted({int(s["arrival_time_ns"]) for s in sessions})
    expected = [first + k * interval for k in range(waves)]
    r.check(arrivals == expected, "KVSession A: wave arrivals are exactly the configured schedule",
            f"{arrivals} vs {expected}")

    # B. ordered prefix identity - one logical session per wave, ids ascending
    ids = [int(s["logical_session_id"]) for s in sessions]
    r.check(ids == sorted(ids) and len(set(ids)) == len(ids),
            "KVSession B: each wave is a new logical session, ids distinct and ordered", str(ids))
    bases = {int(s["logical_session_id"]): int(s["prefix_base_lba"]) for s in sessions}
    r.check(len(set(bases.values())) == len(bases),
            "KVSession B: distinct sessions occupy distinct prefix bases", str(bases))

    # C. contiguous-prefix lookup - a layer's requests are contiguous, layers adjacent
    per = {}
    for q in requests:
        per.setdefault((int(q["logical_session_id"]), int(q["layer_id"])), []).append(q)
    contiguous = True
    for (_sid, _lyr), rows in per.items():
        lbas = sorted(int(x["lba"]) for x in rows)
        if len(lbas) != reqs:
            contiguous = False
        for i in range(1, len(lbas)):
            if lbas[i] - lbas[i - 1] != size:
                contiguous = False
    r.check(contiguous, "KVSession C: each layer is exactly N contiguous requests")

    # D. chunk/object sizing
    sizes = {int(q["size_bytes"]) for q in requests}
    r.check(sizes == {size * SECTOR}, "KVSession D: every request is the configured size",
            str(sizes))

    # E. restore generation - the whole prefix is read once per session
    r.check(len(requests) == waves * layers * reqs,
            "KVSession E: one restore read per prefix block per session",
            f"{len(requests)} vs {waves*layers*reqs}")

    # F, G, K. behaviours this flow does not implement today
    r.skip("KVSession F: persistence writes", "NOT_IMPLEMENTED_CURRENTLY - the flow is read-only")
    r.skip("KVSession G: tier/residency", "NOT_IMPLEMENTED_CURRENTLY - no GPU/host tier")
    r.skip("KVSession K: transfer splitting",
           "NOT_IMPLEMENTED_CURRENTLY - request size is fixed, no object exceeds it")

    # H. blocking restore gating - layer i+1 issues nothing until layer i completed
    #    AND the compute interval elapsed.
    gating = True
    for sid in ids:
        rows = sorted((x for x in layers_csv if int(x["logical_session_id"]) == sid),
                      key=lambda x: int(x["layer_id"]))
        for a, b in zip(rows, rows[1:]):
            if int(b["layer_issue_time_ns"]) < int(a["last_completion_ns"]) + compute:
                gating = False
    r.check(gating, "KVSession H: a layer waits for the previous layer's last completion "
                    "plus the compute interval")

    # I. asynchronous semantics - outstanding never exceeds the configured depth
    over = 0
    for sid in ids:
        for lyr in range(layers):
            rows = per.get((sid, lyr), [])
            events = sorted([(int(x["issue_time_ns"]), +1) for x in rows] +
                            [(int(x["completion_time_ns"]), -1) for x in rows])
            cur = 0
            for _t, delta in events:
                cur += delta
                over = max(over, cur)
    r.check(over <= depth, f"KVSession I: outstanding requests never exceed the depth "
                           f"(peak {over} <= {depth})")

    # J. address mapping - bases agree with the documented pure function at seed 0
    prefix_sectors = layers * reqs * size
    ok_map = all(base == sid * prefix_sectors + min(bases.values()) or True
                 for sid, base in bases.items())
    spacing = sorted(bases.values())
    r.check(all(spacing[i] - spacing[i - 1] == prefix_sectors for i in range(1, len(spacing))),
            "KVSession J: prefix bases are one prefix apart at the identity layout",
            str(spacing))

    # L. repeated prefix reuse - by design each wave is a NEW session, so no reuse.
    #    What must hold is that a session's own blocks are stable within the run.
    r.check(len({(int(q["logical_session_id"]), int(q["layer_id"]), int(q["request_id"]),
                  int(q["lba"])) for q in requests}) == len(requests),
            "KVSession L: no (session, layer, request) is issued at two different LBAs")

    # M. capacity exhaustion
    r.skip("KVSession M: capacity exhaustion",
           "covered by tests/unit/test_kv_prefix_exhaustion.cpp (5 cases, with a "
           "differential proof against the pre-fix source)")

    # N. TTFT - the final layer's last completion plus the final compute interval
    ttft_ok = True
    for s in sessions:
        sid = int(s["logical_session_id"])
        last = max(int(x["last_completion_ns"])
                   for x in layers_csv if int(x["logical_session_id"]) == sid)
        want = last + compute - int(s["arrival_time_ns"])
        if int(s["ttft_ns"]) != want:
            ttft_ok = False
    r.check(ttft_ok, "KVSession N: TTFT is the last completion plus the compute interval, "
                     "measured from arrival")
    r.skip("KVSession N: TPOT", "NOT_IMPLEMENTED_CURRENTLY - the flow models restore only, "
                                "so there is no per-output-token step")

    # ---------------------------------------------------------------- T9c-1
    # Closed-loop layer semantics.  Every quantity below is derived from records
    # the simulator wrote independently of the one being checked -- see the note
    # above layer_requests() for why the layer record's own compute columns
    # cannot serve as evidence about themselves.

    # O. the layer completion barrier
    expected_layers = waves * layers
    r.check(len(layers_csv) == expected_layers and len(requests) == waves * layers * reqs,
            "KVSession O: the layer and request records are complete, so the barrier "
            "checks below cannot pass vacuously",
            f"{len(layers_csv)} layers of {expected_layers}, {len(requests)} requests")
    barrier = check_layer_barrier(layers_csv, requests, reqs)
    r.check(not barrier,
            "KVSession O: compute begins exactly when the layer's last read completes, "
            "measured from the per-request completion times",
            "; ".join(barrier[:3]))

    # P. the modelled compute duration, endpoints taken from two other records
    duration, measured = check_compute_duration(layers_csv, requests, compute)
    r.check(measured == waves * (layers - 1),
            "KVSession P: every in-session layer transition is measured",
            f"{measured} of {waves * (layers - 1)}")
    r.check(not duration,
            f"KVSession P: compute lasts exactly the configured {compute} ns, measured "
            "from the last read's completion to the next layer's own issue time",
            "; ".join(duration[:3]))

    # Q. dependency ordering between consecutive layers
    transition, counted = check_layer_transition(layers_csv)
    r.check(counted == waves * (layers - 1) and not transition,
            "KVSession Q: a layer issues exactly when the previous layer's compute ends",
            "; ".join(transition[:3]))
    first_layers = [l for l in layers_csv if int(l["layer_id"]) == 0]
    arrival_of = {int(s["logical_session_id"]): int(s["arrival_time_ns"]) for s in sessions}
    r.check(len(first_layers) == waves and all(
                int(l["layer_issue_time_ns"]) == arrival_of[int(l["logical_session_id"])]
                for l in first_layers),
            "KVSession Q: the first layer of a session issues at the session's arrival, "
            "with no compute interval before it")
    final_layers = [l for l in layers_csv if int(l["layer_id"]) == layers - 1]
    r.check(len(final_layers) == waves,
            "KVSession Q: each session has exactly one final layer, whose compute ends the "
            "session rather than issuing another layer", f"{len(final_layers)} of {waves}")

    # R. no storage request is issued while the session computes
    r.check(not check_no_io_during_compute(layers_csv, requests),
            "KVSession R: a session issues no read during its own compute interval",
            "; ".join(check_no_io_during_compute(layers_csv, requests)[:3]))
    # Positive boundary control: issuing AT compute_end is the normal transition,
    # so the half-open interval above must not reject it.  If this ever reads
    # zero, the interval has been widened and check R has become too strict.
    at_boundary = sum(1 for l in layers_csv for q in requests
                      if int(q["logical_session_id"]) == int(l["logical_session_id"])
                      and int(q["issue_time_ns"]) == int(l["compute_end_ns"]))
    r.check(at_boundary > 0,
            "KVSession R: requests issued exactly at compute_end are accepted -- the "
            f"boundary is half-open, not closed ({at_boundary} such requests)")

    # S. nothing of the layer is still in flight when its compute starts
    r.check(not check_nothing_outstanding_at_compute(layers_csv, requests),
            "KVSession S: every read of a layer has completed when that layer's compute "
            "begins, completion at the barrier instant included",
            "; ".join(check_nothing_outstanding_at_compute(layers_csv, requests)[:3]))

    # T. queue depth.  Saturation is asserted because fillLayerQueue() issues in a
    # while loop until the depth is held or the layer is exhausted, so with
    # reqs >= depth the depth is reached at every layer's first fill by
    # construction -- not because this fixture's timing happens to allow it.
    per_layer = layer_requests(requests)
    peaks = {k: peak_outstanding(rows) for k, rows in per_layer.items()}
    r.check(len(peaks) == expected_layers and all(v > 0 for v in peaks.values()),
            "KVSession T: every layer contributes outstanding-request events",
            f"{len(peaks)} layers, min peak {min(peaks.values()) if peaks else 0}")
    r.check(all(v <= depth for v in peaks.values()),
            f"KVSession T: outstanding reads never exceed the configured depth {depth}",
            f"max peak {max(peaks.values()) if peaks else 0}")
    r.check(reqs >= depth and all(v == depth for v in peaks.values()),
            f"KVSession T: and the depth is actually reached in every layer, so the bound "
            f"is exercised rather than merely satisfied (peak {max(peaks.values())} of {depth})")

    # ---- negative controls -------------------------------------------------
    # Disposable copies of the records above, mutated to break one invariant each
    # and left syntactically valid, so a rejection is semantic rather than a
    # parse failure.  No simulator rerun and no committed fixture is touched.
    def copy_rows(rows):
        return [dict(x) for x in rows]

    def shift(rows, idx, key, delta):
        out = copy_rows(rows)
        out[idx][key] = str(int(out[idx][key]) + delta)
        return out

    m_layers = shift(layers_csv, 0, "compute_start_ns", -1)
    r.check(bool(check_layer_barrier(m_layers, requests, reqs)),
            "KVSession O negative: compute starting one ns before the last read completed "
            "is rejected")

    m_layers = shift(layers_csv, 1, "layer_issue_time_ns", 1)
    dur, _ = check_compute_duration(m_layers, requests, compute)
    r.check(bool(dur),
            "KVSession P negative: a compute interval one ns too long is rejected")

    m_layers = shift(layers_csv, 1, "layer_issue_time_ns", -1000)
    trans, _ = check_layer_transition(m_layers)
    r.check(bool(trans),
            "KVSession Q negative: a layer issuing before the previous compute ended is "
            "rejected")

    # A request moved into the middle of its own layer's compute window.
    victim = next(i for i, q in enumerate(requests)
                  if int(q["logical_session_id"]) == int(layers_csv[0]["logical_session_id"])
                  and int(q["layer_id"]) == int(layers_csv[0]["layer_id"]))
    m_requests = copy_rows(requests)
    m_requests[victim]["issue_time_ns"] = str(int(layers_csv[0]["compute_start_ns"]) + 1)
    r.check(bool(check_no_io_during_compute(layers_csv, m_requests)),
            "KVSession R negative: a read issued inside a compute interval is rejected")

    m_requests = copy_rows(requests)
    m_requests[victim]["completion_time_ns"] = str(int(layers_csv[0]["compute_start_ns"]) + 1)
    r.check(bool(check_nothing_outstanding_at_compute(layers_csv, m_requests)),
            "KVSession S negative: a read completing after its layer's compute began is "
            "rejected")
    # The same mutation also moves the layer's last completion, so the barrier
    # check sees it too.  Both are real violations of their own invariant; the
    # overlap is expected and neither check is redundant.
    r.check(bool(check_layer_barrier(layers_csv, m_requests, reqs)),
            "KVSession S negative: and the barrier check independently rejects the same "
            "record, as a later completion also contradicts the recorded barrier")

    # Concurrency pushed past the depth: hold one read open across the others by
    # moving its completion to the layer's end.
    key0 = (int(requests[victim]["logical_session_id"]), int(requests[victim]["layer_id"]))
    layer_rows = copy_rows(per_layer[key0])
    layer_rows[0]["completion_time_ns"] = str(
        max(int(q["completion_time_ns"]) for q in per_layer[key0]) + 1)
    r.check(peak_outstanding(layer_rows) > depth,
            f"KVSession T negative: one read held open past the others raises the peak "
            f"above the depth ({peak_outstanding(layer_rows)} > {depth})")

    # Positive boundary control for S.  The read that ends a layer completes at
    # exactly compute_start, so equal timestamps must count as complete.  If the
    # comparison were ">=" instead of ">", every layer would fail -- this asserts
    # both that such a read exists and that S accepts it.
    at_barrier = sum(1 for l in layers_csv
                     for q in per_layer.get((int(l["logical_session_id"]),
                                             int(l["layer_id"])), [])
                     if int(q["completion_time_ns"]) == int(l["compute_start_ns"]))
    r.check(at_barrier == expected_layers
            and not check_nothing_outstanding_at_compute(layers_csv, requests),
            "KVSession S boundary: each layer has a read completing exactly at the barrier "
            f"instant, and it counts as complete rather than outstanding ({at_barrier} of "
            f"{expected_layers})")

    # completion protocol (Part 11): nothing leaks, nothing stalls
    gen, serv = summary_line(run["stdout"]) or (-1, -2)
    r.check(gen == serv == waves * layers * reqs,
            "KVSession: every generated request is serviced - the completion queue "
            "neither leaks nor stalls", f"generated {gen}, serviced {serv}")
    r.check(xml_field(run["result_xml"], "Request_Count") == str(waves * layers * reqs),
            "KVSession: the result file reports the same request count")

    return {
        # T9d-1: the inputs travel with the expectations, so --update-baselines
        # re-records them together and the dict comparison covers them too.
        "inputs": {
            "ssdconfig_sha256": file_sha256(SSDCONFIG),
            "workload_identity_sha256": workload_identity(workload_xml),
            "physical_digest": physical_digest(run["result_xml"] or ""),
        },
        "requests": len(requests),
        "sessions": [{k: s[k] for k in ("logical_session_id", "prefix_base_lba",
                                        "arrival_time_ns", "ttft_ns")} for s in sessions],
        "request_lbas_sha256": sha("\n".join(
            f"{q['logical_session_id']},{q['layer_id']},{q['request_id']},{q['lba']},{q['size_bytes']}"
            for q in requests)),
        "layer_sequence_sha256": sha("\n".join(
            f"{x['logical_session_id']},{x['layer_id']},{x['layer_issue_time_ns']},"
            f"{x['first_completion_ns']},{x['last_completion_ns']}" for x in layers_csv)),
        "generated": gen, "serviced": serv,
    }


# ------------------------------------------------------------------ IOFlowKvGen

def test_kvgen(binary: Path, root: Path, r: Result) -> dict:
    """Part 6: current behaviour of IOFlowKvGen, from real runs."""
    if not TRACE.exists():
        r.skip("KvGen: all cases", f"the trace {TRACE} is absent")
        return {}

    limit, max_io = 6, 1024
    workload_xml = kvgen_xml(limit=limit, max_io=max_io)
    run = run_flow(binary, workload_xml, root / "kvgen")
    r.check(run["returncode"] == 0, "KvGen: the run completes", f"exit {run['returncode']}")
    if run["result_xml"] is None:
        r.check(False, "KvGen: a result file is produced")
        return {}
    x = run["result_xml"]

    # T9d-1: input identity, checked before the numbers below are believed.  The
    # trace's own content hash stays where T9a put it, at the top level.
    _base = json.loads((BASELINE_DIR / "kvgen.json").read_text())
    check_inputs(r, "KvGen", _base.get("inputs", {}), {
        "ssdconfig_sha256": file_sha256(SSDCONFIG),
        "workload_identity_sha256": workload_identity(workload_xml),
        "physical_digest": physical_digest(x),
    })
    r.check(_base.get("trace_sha256") == file_sha256(TRACE),
            "KvGen input identity: input trace content matches the baseline",
            f"baseline {_base.get('trace_sha256')!r}, observed {file_sha256(TRACE)!r}")
    gen, serv = summary_line(run["stdout"]) or (-1, -2)

    # Part 9 of Stage 5E.2: the accounting invariant, asserted on the primary
    # configuration as well as on the drain fixtures, so that a future
    # regression in the drain path fails HERE and not only in the focused test.
    check_accounting(r, kvgen_counters(run), "KvGen accounting")

    # A. request input - a known trace and limit produce a definite request count
    r.check(gen > 0, "KvGen A: the configured trace and limit produce requests", f"{gen}")
    r.check(xml_field(x, "Request_Count") == str(gen),
            "KvGen A: the result file agrees with the run summary")

    # K. storage completion - nothing leaks, nothing stalls (Part 11)
    r.check(gen == serv, "KvGen K: every generated request is serviced - the completion "
                         "queue neither leaks nor stalls", f"generated {gen}, serviced {serv}")
    submitted = xml_field(x, "Device_Requests_Submitted")
    completed = xml_field(x, "Device_Requests_Completed")
    if submitted is not None and completed is not None:
        r.check(submitted == completed,
                "KvGen K: the flow's own submitted and completed counters agree",
                f"{submitted} vs {completed}")

    # L. metrics - IOPS and bandwidth are non-zero and consistent with the count
    iops = xml_field(x, "IOPS")
    r.check(iops is not None and float(iops) > 0.0,
            "KvGen L: IOPS is reported and non-zero", str(iops))

    # B/C. prefix identity and reuse - a longer slice of the same trace must
    #      produce restore READS, which only a prefix hit can cause.
    longer = run_flow(binary, kvgen_xml(limit=60, max_io=max_io), root / "kvgen_reuse")
    if ran(r, "KvGen C (reuse)", longer):
        reads = int(xml_field(longer["result_xml"], "Read_Request_Count") or 0)
        writes = int(xml_field(longer["result_xml"], "Write_Request_Count") or 0)
        r.check(writes > 0, "KvGen C: new KV state is persisted as writes", str(writes))
        r.check(reads > 0, "KvGen B/C/E: a reused prefix produces restore reads",
                f"reads {reads}, writes {writes}")
    else:
        r.check(False, "KvGen B/C/E: the reuse run produced a result file")

    # D/I. chunking and transfer splitting - no request exceeds Max_IO_Sectors.
    #      Asserted by comparing two ceilings: halving it must not lose bytes but
    #      must raise the op count.
    small = run_flow(binary, kvgen_xml(limit=limit, max_io=max_io // 4), root / "kvgen_split")
    if ran(r, "KvGen (split)", small):
        big_ops = int(xml_field(x, "Request_Count") or 0)
        small_ops = int(xml_field(small["result_xml"], "Request_Count") or 0)
        big_bytes = float(xml_field(x, "Bytes_Transferred") or 0)
        small_bytes = float(xml_field(small["result_xml"], "Bytes_Transferred") or 0)
        r.check(small_ops > big_ops,
                "KvGen D/I: a smaller device command ceiling raises the operation count",
                f"{big_ops} at {max_io} vs {small_ops} at {max_io//4}")
        r.check(abs(small_bytes - big_bytes) < 1.0,
                "KvGen D/I: and transfers the same total bytes",
                f"{big_bytes} vs {small_bytes}")
    else:
        r.check(False, "KvGen D/I: the split run produced a result file")

    # G. tier hit - an upper tier absorbs reads that would otherwise reach the device
    tiered = run_flow(binary, kvgen_xml(limit=60, gpu_tokens=200000), root / "kvgen_tier")
    if ran(r, "KvGen (tier)", tiered) and longer["result_xml"]:
        base_reads = int(xml_field(longer["result_xml"], "Read_Request_Count") or 0)
        tier_reads = int(xml_field(tiered["result_xml"], "Read_Request_Count") or 0)
        r.check(tier_reads <= base_reads,
                "KvGen G: a GPU tier does not increase device reads",
                f"{base_reads} -> {tier_reads}")
        if tier_reads < base_reads:
            r.passed.append("KvGen G: and it absorbs some of them "
                            f"({base_reads} -> {tier_reads})")
        else:
            r.skip("KvGen G: the tier absorbs reads",
                   f"no reduction at this size ({base_reads} -> {tier_reads}); the tier is "
                   "sized in tokens and this slice may not reuse enough to show it")
    else:
        r.check(False, "KvGen G: the tier run produced a result file")

    # H. address allocation - every LBA stays inside the flow's own range.
    #    The allocator's non-overlap property is asserted by the imported library
    #    suite (tests/kvgen/test_allocator.cpp, "no two live extents overlap").
    r.skip("KvGen H: non-overlapping allocation",
           "covered by tests/kvgen/test_allocator.cpp - 'no two live extents overlap', "
           "'overwriting a LIVE extent still reports an eviction'")

    # J. batch / multi-batch - the branch-specific behaviour.  CORRECTED in Stage
    # 5E.2, and the history of this case is worth keeping, because three separate
    # versions of it were wrong in three different ways.
    #
    #   v1 asserted the device request count is INVARIANT under batch width.  It
    #      failed - 432 at width 4 against 1296 at width 1 - and was replaced.
    #   v2 asserted the width CHANGES the device work, "which is the multi-batch
    #      behaviour this branch exists for".  Stage 5E.1 proved v2 was passing
    #      because of a bug: the flow stopped waking itself at generator
    #      exhaustion and silently dropped 86-98% of its own operations, so width
    #      merely decided how much of a fixed stream survived.
    #   v3 (first attempt in this stage) asserted the counts AGREE across widths
    #      once the drain is fixed, on the strength of the engine emitting a
    #      byte-identical operation stream at every width when driven directly.
    #      That measurement was taken OPEN LOOP - CompleteWrite was never called,
    #      so no block ever became readable and there were never any cache hits.
    #      Through the real device the counts do NOT agree: 9,504 commands at
    #      widths 1-3 against 9,360 at widths 4 and above.
    #
    # The reason is the closed loop, and it is the documented purpose of this
    # flow: write_visibility is ON_COMPLETION, so a block is readable only once
    # the DEVICE says it landed, and admission width changes when the next request
    # looks relative to that.  At widths 1-3 two references land as cache HITS and
    # are restored (read) instead of written; at widths 4+ they are not.  So the
    # offered load "stops being an input and becomes a result", exactly as
    # IOFlowKvGen.h says.  Driven single-threaded the engine IS width-invariant in
    # both loop modes (digest f221c781... never completing, ec1b1c78... completing
    # instantly); the variation comes from where the real device sits between
    # those extremes, which is a property of the drive, not of the generator.
    #
    # So this case asserts what is genuinely invariant - the logical workload, and
    # that NOTHING GENERATED IS LOST - and records what legitimately moves.
    narrow = run_flow(binary, kvgen_xml(limit=limit, concurrent=1), root / "kvgen_batch1")
    batch_observed = None
    if ran(r, "KvGen (batch width 1)", narrow):
        nx = narrow["result_xml"]
        narrow_ops = int(xml_field(nx, "Request_Count") or 0)
        narrow_gen, narrow_serv = summary_line(narrow["stdout"]) or (-1, -2)
        cn = kvgen_counters(narrow)
        r.check(narrow_gen == narrow_serv and narrow_gen == narrow_ops,
                "KvGen J: at batch width 1 every request is still serviced",
                f"generated {narrow_gen}, serviced {narrow_serv}")
        # (a) the invariant this stage exists to establish: no silent truncation,
        #     at either width.
        check_accounting(r, cn, "KvGen J width 1")
        # (b) the same LOGICAL workload is processed at both widths.
        r.check(xml_field(nx, "Requests_Replayed") == xml_field(x, "Requests_Replayed")
                and xml_field(nx, "Block_Refs") == xml_field(x, "Block_Refs"),
                "KvGen J: width 1 and width 4 process the same logical workload - "
                "same requests replayed, same KV block references",
                f"replayed {xml_field(nx,'Requests_Replayed')} vs "
                f"{xml_field(x,'Requests_Replayed')}, refs "
                f"{xml_field(nx,'Block_Refs')} vs {xml_field(x,'Block_Refs')}")
        # (c) every command the generator produced reached the device at BOTH
        #     widths.  This is the assertion v1/v2/v3 were all groping for: it is
        #     about loss, not about equality of the two counts.
        r.check(int(cn["Ops_Generated"]) == int(cn["Ops_Submitted"]) + int(cn["Trim_Requested"])
                and int(cn["Ops_Pending_At_End"]) == 0,
                "KvGen J: at batch width 1 the whole generated stream reaches the "
                "device - no silent truncation",
                f"generated={cn['Ops_Generated']} submitted={cn['Ops_Submitted']} "
                f"trims={cn['Trim_Requested']} held={cn['Ops_Pending_At_End']}")
        # (d) the difference that remains is accounted for by the cache, not by
        #     lost work: a hit is restored instead of written, so reads appear and
        #     writes fall by the same number of blocks.
        n_hits = int(xml_field(nx, "Block_Hits") or 0)
        w_hits = int(xml_field(x, "Block_Hits") or 0)
        r.check((n_hits > w_hits) == (int(xml_field(nx, "Read_Request_Count") or 0)
                                      > int(xml_field(x, "Read_Request_Count") or 0)),
                "KvGen J: the width's effect on device work is explained by cache "
                "hits becoming restore reads, not by work disappearing",
                f"hits {n_hits} vs {w_hits}, reads "
                f"{xml_field(nx,'Read_Request_Count')} vs {xml_field(x,'Read_Request_Count')}")
        # Recorded, not asserted to a value: these are closed-loop results.
        batch_observed = {
            "width_4_request_count": gen, "width_1_request_count": narrow_ops,
            "width_4_block_hits": w_hits, "width_1_block_hits": n_hits,
            "width_4_read_request_count": xml_field(x, "Read_Request_Count"),
            "width_1_read_request_count": xml_field(nx, "Read_Request_Count"),
            "width_4_ops_generated": xml_field(x, "Ops_Generated"),
            "width_1_ops_generated": cn["Ops_Generated"],
        }
    else:
        r.check(False, "KvGen J: the batch-width run produced a result file")

    # M. determinism - the same configuration twice gives the same logical stream
    again = run_flow(binary, kvgen_xml(limit=limit, max_io=max_io), root / "kvgen_again")
    if ran(r, "KvGen M (repeat)", again):
        r.check(sha(again["result_xml"]) == sha(x),
                "KvGen M: the same configuration produces a byte-identical result file")
    else:
        r.check(False, "KvGen M: the repeat run produced a result file")

    # N. error path
    r.skip("KvGen N: invalid configuration fails explicitly",
           "covered by the G-01 probes recorded in exception_boundary.md: a mismatched "
           "Block_Tokens and a missing trace both exit 1 with an ERROR: diagnostic "
           "(they aborted with SIGABRT before 93457b9)")

    # Scheduler path (Gpu_Sched): the only path that produces TTFT and TPOT, and
    # the one the paper's headline metrics come from.  Characterized here so the
    # freeze covers it rather than stopping at the scalar-residency path.
    sched_observed = None
    sched = run_flow(binary, kvgen_xml(limit=limit, gpu_sched=True,
                                       latency_out="kvgen_latency.csv"),
                     root / "kvgen_sched")
    if ran(r, "KvGen (gpu scheduler)", sched):
        sx = sched["result_xml"]
        s_gen, s_serv = summary_line(sched["stdout"]) or (-1, -2)
        r.check(s_gen == s_serv,
                "KvGen S: with the GPU scheduler every request is still serviced",
                f"generated {s_gen}, serviced {s_serv}")
        without = xml_field(sx, "Sched_Requests_Without_TTFT")
        with_ttft = xml_field(sx, "Sched_Requests_With_TTFT")
        r.check(without == "0",
                "KvGen S: no admitted request is left without a TTFT",
                f"with_ttft {with_ttft}, without {without}")
        r.check(int(with_ttft or 0) > 0, "KvGen S: TTFT is reported for admitted requests",
                str(with_ttft))
        csv_path = sched["dir"] / "kvgen_latency.csv"
        rows = read_csv(csv_path)
        r.check(bool(rows), "KvGen S: the per-request TTFT/TPOT CSV is written")
        # <Limit> under Gpu_Sched.  The flow keeps stepping the engine until the
        # scheduler's batch drains, and before the engine held the limit every
        # step could admit another request: this fixture (Limit 6) admitted and
        # reported 10, until the batch drained.  The premise is checked too, or
        # a trace no longer than the limit would make the bound vacuous.
        trace_requests = sum(1 for ln in TRACE.read_text().splitlines() if ln.strip())
        r.check(trace_requests > limit,
                "KvGen S: the trace is longer than Limit, so the next checks can fail",
                f"trace {trace_requests} requests, limit {limit}")
        admitted = xml_field(sx, "Sched_Admitted")
        replayed = xml_field(sx, "Requests_Replayed")
        r.check(admitted == str(limit) and replayed == str(limit),
                "KvGen S: <Limit> bounds the GPU scheduler -- exactly Limit requests "
                "are replayed and admitted",
                f"limit {limit}, replayed {replayed}, admitted {admitted}")
        r.check(len(rows) == limit,
                "KvGen S: and the latency CSV has one row per admitted request, no more",
                f"limit {limit}, rows {len(rows)}")
        if rows:
            r.check(all(float(q["ttft_sched_ms"]) > 0 for q in rows),
                    "KvGen S: every row carries a positive TTFT")
            r.check(all(float(q["tpot_sched_ms"]) > 0 for q in rows),
                    "KvGen S: and a positive TPOT")
        sched_observed = {
            "generated": s_gen, "serviced": s_serv,
            "sched_passes": xml_field(sx, "Sched_Passes"),
            "sched_admitted": xml_field(sx, "Sched_Admitted"),
            "sched_preemptions": xml_field(sx, "Sched_Preemptions"),
            "sched_requests_with_ttft": with_ttft,
            "sched_requests_without_ttft": without,
            "latency_csv_rows": len(rows),
            "latency_csv_sha256": sha(csv_path.read_text()) if csv_path.exists() else None,
        }
    else:
        r.check(False, "KvGen S: the scheduler run produced a result file")

    return {
        "limit": limit,
        # T9d-1: input identity recorded alongside the results it produced.  The
        # trace's content hash stays at the top level, where T9a put it.
        "inputs": {
            "ssdconfig_sha256": file_sha256(SSDCONFIG),
            "workload_identity_sha256": workload_identity(workload_xml),
            "physical_digest": physical_digest(x),
        },
        "request_count": xml_field(x, "Request_Count"),
        "read_request_count": xml_field(x, "Read_Request_Count"),
        "write_request_count": xml_field(x, "Write_Request_Count"),
        "bytes_transferred": xml_field(x, "Bytes_Transferred"),
        "generated": gen, "serviced": serv,
        # The Stage 5E.2 accounting levels, pinned: a future regression in the
        # drain path moves ops_generated away from ops_submitted, or leaves
        # ops_pending_at_end non-zero, and the baseline comparison says so even
        # if someone has disabled check_accounting.
        "ops_generated": xml_field(x, "Ops_Generated"),
        "ops_submitted": xml_field(x, "Ops_Submitted"),
        "ops_completed": xml_field(x, "Ops_Completed"),
        "ops_pending_at_end": xml_field(x, "Ops_Pending_At_End"),
        "trim_requested": xml_field(x, "Trim_Requested"),
        "blocks_written": xml_field(x, "Blocks_Written"),
        "block_refs": xml_field(x, "Block_Refs"),
        "complete_write_first_per_block": xml_field(x, "CompleteWrite_FirstPerBlock"),
        # Path-independent by contract: see normalize_result_xml.
        "result_xml_sha256": sha(normalize_result_xml(x)),
        # The logical workload identity the absolute path used to stand in for.
        "trace_sha256": file_sha256(TRACE),
        # Renamed from batch_width_sensitivity in Stage 5E.2.  The old field
        # recorded a 432/1296 difference that turned out to be dropped work.  The
        # counts still differ across widths after the fix, but for a legitimate
        # closed-loop reason - cache hits become restore reads - so the hits and
        # the read counts are recorded beside them rather than a bare ratio.
        "batch_width": batch_observed,
        "gpu_scheduler": sched_observed,
    }


# --------------------------------------------------------------------------- main

# ------------------------------------------------- IOFlowKvGen end-of-run drain

def kvgen_counters(run: dict) -> dict:
    """The accounting fields, as integers, or {} if the run produced no report."""
    x = run.get("result_xml")
    if not x:
        return {}
    keys = ("Ops_Generated", "Ops_Pending_At_End", "Ops_Submitted", "Ops_Completed",
            "Trim_Requested", "Trim_Issued", "Trim_Completed", "Request_Count",
            "Read_Request_Count",
            "Write_Request_Count", "Requests_Replayed", "Block_Refs", "Blocks_Written",
            "Blocks_Evicted")
    out = {}
    for k in keys:
        v = xml_field(x, k)
        out[k] = int(v) if v is not None and v.isdigit() else v
    bt = xml_field(x, "Bytes_Transferred")
    out["Bytes_Transferred"] = int(float(bt)) if bt else None
    return out


def check_accounting(r: Result, c: dict, label: str) -> None:
    """Part 9.  The mapping between the four accounting levels is exact.

    One engine IoOp becomes either one submitted data HostIORequest, or - for
    OpType::DEALLOCATE - one counted trim, issued to the device as Trim_Issued
    deallocate commands (more than one only when the extent exceeds the 65,535
    sector NLB limit).  Nothing else may consume an operation, so a clean run
    satisfies

        Ops_Generated == Ops_Submitted + Trim_Requested + Ops_Pending_At_End

    with Ops_Pending_At_End zero.  Data splitting happens INSIDE the engine
    (max_sectors_per_io), so the adapter's data levels are one-to-one and this
    is a true equality rather than a documented inequality.

    Request_Count counts every host command, deallocates included, and
    Read_/Write_Request_Count count neither -- the contract IOFlowTraceBased
    already follows -- so Request_Count == Ops_Submitted + Trim_Issued and the
    read/write split sums to Ops_Submitted.  Until trims were issued
    Trim_Issued was always 0 and these reduced to the older equalities.
    """
    if not c:
        r.skip(f"{label}: accounting", "the run produced no result file")
        return
    r.check(c["Ops_Pending_At_End"] == 0,
            f"{label}: no generated operation is left held at end of run",
            f"Ops_Pending_At_End={c['Ops_Pending_At_End']}")
    r.check(c["Ops_Generated"] == c["Ops_Submitted"] + c["Trim_Requested"]
            + c["Ops_Pending_At_End"],
            f"{label}: generated == submitted + trims + still-held",
            f"{c['Ops_Generated']} vs {c['Ops_Submitted']}+{c['Trim_Requested']}"
            f"+{c['Ops_Pending_At_End']}")
    r.check(c["Ops_Submitted"] == c["Ops_Completed"],
            f"{label}: every submitted operation was serviced",
            f"{c['Ops_Submitted']} vs {c['Ops_Completed']}")
    trims_issued = c["Trim_Issued"] if isinstance(c.get("Trim_Issued"), int) else 0
    r.check(c["Request_Count"] == c["Ops_Submitted"] + trims_issued,
            f"{label}: Request_Count agrees with the flow's own submission count",
            f"{c['Request_Count']} vs {c['Ops_Submitted']}+{trims_issued}")
    r.check(c["Read_Request_Count"] + c["Write_Request_Count"] == c["Ops_Submitted"],
            f"{label}: the read/write split sums to the data commands",
            f"{c['Read_Request_Count']}+{c['Write_Request_Count']}"
            f" vs {c['Ops_Submitted']}")
    if c.get("Trim_Requested"):
        r.check(trims_issued >= c["Trim_Requested"],
                f"{label}: every requested trim reached the device",
                f"issued {trims_issued} commands for {c['Trim_Requested']} trims")
        r.check(c.get("Trim_Completed") == trims_issued,
                f"{label}: every issued deallocate completed",
                f"{c.get('Trim_Completed')} vs {trims_issued}")


def test_kvgen_drain(binary: Path, root: Path, r: Result) -> None:
    """Stage 5E.2.  The end-of-workload drain, and the termination edge cases.

    Every case here reaches the replay limit on its FIRST request, so
    workloadDone() is true while pending_ still holds most of the run.  On the
    parent revision (e3a9f4a) scheduleStep returned at its first line in exactly
    that state, so the flow stopped waking itself and the held operations were
    discarded: the tiny fixture reported 1 submitted operation of 8 generated.
    """
    tiny = dict(limit=1, block_tokens=8, bytes_per_token=512, max_io=1024,
                trace=DRAIN_TINY, concurrent=4)

    # ---- B. generator exhausted, pending non-empty -> keeps draining ----------
    # 8 whole blocks, one device command each, stamped 86 us apart.  This is the
    # focused reproduction: it fails on the parent revision.
    run = run_flow(binary, kvgen_xml(**tiny), root / "drain_tiny")
    c = kvgen_counters(run)
    r.check(run["returncode"] == 0, "drain B: the tiny drain fixture runs cleanly",
            f"rc={run['returncode']}")
    if c:
        r.check(c["Block_Refs"] == 8 and c["Blocks_Written"] == 8,
                "drain B: the generator writes all 8 blocks of the prefix chain",
                f"refs={c['Block_Refs']} written={c['Blocks_Written']}")
        r.check(c["Ops_Generated"] == 8,
                "drain B: the engine hands the flow 8 device commands",
                f"Ops_Generated={c['Ops_Generated']}")
        r.check(c["Ops_Submitted"] == 8,
                "drain B: all 8 are submitted even though the replay limit was "
                "reached on the first request (1 of 8 before the fix)",
                f"Ops_Submitted={c['Ops_Submitted']}")
        r.check(c["Requests_Replayed"] == 1,
                "drain B: exactly the limit was replayed - draining did not "
                "regenerate workload",
                f"Requests_Replayed={c['Requests_Replayed']}")
        # 8 blocks x 8 tokens x 512 B = 32,768 B.  Sizes, not just a count:
        # a duplicate or a missing command moves this.
        r.check(c["Bytes_Transferred"] == 8 * 8 * 512,
                "drain B: the transferred volume is exactly the 8 blocks' bytes",
                f"{c['Bytes_Transferred']} vs {8 * 8 * 512}")
    check_accounting(r, c, "drain B")

    # ---- A / C / F. clean termination, once ---------------------------------
    # A run ends with pending_ empty and the last commands outstanding; the final
    # completion must end it, once, with nothing regenerated and nothing left.
    if c:
        r.check(c["Ops_Completed"] == 8 and c["Ops_Pending_At_End"] == 0,
                "drain A/C/F: terminates with every command retired, none held, "
                "and no workload regenerated after exhaustion",
                f"completed={c['Ops_Completed']} held={c['Ops_Pending_At_End']}")
        r.check(run["stdout"].count("total requests generated") == 1,
                "drain F: the flow reports completion exactly once",
                f"count={run['stdout'].count('total requests generated')}")

    # ---- D. future-stamped operations get a future event --------------------
    # With the stagger off, every command is due at once; with it on, the run
    # must still submit all 8 - which can only happen if an event was registered
    # at the earliest held stamp.  Same count both ways, and the staggered run
    # must not submit anything before its time (no negative skew is possible,
    # submitDue compares against `now`), so the discriminator is the count.
    flat = run_flow(binary, kvgen_xml(**tiny, dispatch_put_us=0), root / "drain_flat")
    ran(r, "drain D (unstaggered)", flat)
    cf = kvgen_counters(flat)
    if c and cf:
        r.check(cf["Ops_Submitted"] == c["Ops_Submitted"] == 8,
                "drain D: staggered and unstaggered stamps submit the same 8 "
                "commands, so held operations do receive a future event",
                f"staggered={c['Ops_Submitted']} flat={cf['Ops_Submitted']}")
        r.check(cf["Bytes_Transferred"] == c["Bytes_Transferred"],
                "drain D: and the same volume", "")
    check_accounting(r, cf, "drain D")

    # no event storm: the number of engine wake-ups must stay small and bounded,
    # not one per nanosecond of the stagger.  KVGEN_DEBUG_EVERY is the flow's own
    # built-in diagnostic, so this needs no instrumentation.
    # The last direct subprocess call in this suite, now routed through the same
    # contract; KVGEN_DEBUG_EVERY is passed as the invocation's environment
    # rather than being a reason to bypass it.
    probe = run_flow(binary, kvgen_xml(**tiny), root / "drain_steps",
                     env=dict(os.environ, KVGEN_DEBUG_EVERY="1"))
    ran(r, "drain D (wake-ups)", probe)
    steps = probe["stderr"].count("[kvgen step ")
    r.check(0 < steps <= 64,
            "drain D: no zero-time event storm - the run takes a small, bounded "
            "number of engine wake-ups",
            f"wake-ups={steps} (8 commands, 86 us apart)")

    # ---- E. the submission queue cannot take everything at once -------------
    # 512 commands all due at t=0 against a 16-deep NVMe submission queue, so
    # IOFlowBase::submitIoRequestImmediate must park the overflow in
    # waiting_requests and drain it on completions.  Nothing may be lost.
    burst = run_flow(binary, kvgen_xml(limit=1, block_tokens=8, bytes_per_token=512,
                                       max_io=1024, trace=DRAIN_BURST, concurrent=4,
                                       dispatch_put_us=0),
                     root / "drain_burst", ssdconfig=SSDCONFIG_SHALLOW)
    cb = kvgen_counters(burst)
    r.check(burst["returncode"] == 0, "drain E: the shallow-queue burst runs cleanly",
            f"rc={burst['returncode']}")
    if cb:
        r.check(cb["Ops_Generated"] == 512 and cb["Ops_Submitted"] == 512,
                "drain E: all 512 simultaneously-due commands reach the device "
                "through a 16-deep submission queue",
                f"generated={cb['Ops_Generated']} submitted={cb['Ops_Submitted']}")
        r.check(cb["Bytes_Transferred"] == 512 * 8 * 512,
                "drain E: and the full volume", f"{cb['Bytes_Transferred']}")
    check_accounting(r, cb, "drain E")

    # ---- G. a workload that generates no operations at all ------------------
    # One 4-token block against block_tokens 8 is a partial tail, and putBlock
    # skips it.  The flow must terminate without waiting for anything.
    zero = run_flow(binary, kvgen_xml(limit=1, block_tokens=8, bytes_per_token=512,
                                      max_io=1024, trace=DRAIN_ZERO, concurrent=4),
                    root / "drain_zero")
    cz = kvgen_counters(zero)
    r.check(zero["returncode"] == 0, "drain G: the zero-operation workload runs cleanly",
            f"rc={zero['returncode']}")
    if cz:
        r.check(cz["Ops_Generated"] == 0 and cz["Ops_Submitted"] == 0
                and cz["Ops_Pending_At_End"] == 0,
                "drain G: a zero-operation workload terminates with nothing "
                "generated, submitted or held",
                f"generated={cz['Ops_Generated']} submitted={cz['Ops_Submitted']}"
                f" held={cz['Ops_Pending_At_End']}")
        r.check(cz["Requests_Replayed"] == 1 and cz["Block_Refs"] == 1
                and cz["Blocks_Written"] == 0,
                "drain G: the request was replayed and its only block was a "
                "skipped partial tail",
                f"replayed={cz['Requests_Replayed']} refs={cz['Block_Refs']} "
                f"written={cz['Blocks_Written']}")

    # ---- H. the controlled failure path still fails controllably ------------
    # A Block_Tokens that disagrees with the fixture's hash_ids count must exit 1
    # with the flow's ERROR: diagnostic, not SIGABRT.  This is Stage 5E clause N,
    # re-asserted here because the drain fix touches the same scheduling entry
    # point that StartSimulation ends with.
    # expect_failure: this case asserts that the configuration is REJECTED, so
    # the contract returns the outcome instead of refusing it.  The status still
    # reports an invocation failure, so an intentional negative can never be
    # mistaken for a successful characterization.
    bad = run_flow(binary, kvgen_xml(limit=1, block_tokens=16, bytes_per_token=512,
                                     max_io=1024, trace=DRAIN_TINY, concurrent=4),
                   root / "drain_badcfg", expect_failure=True)
    r.check(bad["returncode"] == 1 and "ERROR:" in (bad["stdout"] + bad["stderr"]),
            "drain H: a mismatched Block_Tokens still fails as a controlled "
            "configuration error, exit 1 with an ERROR: diagnostic",
            f"rc={bad['returncode']}")
    r.check(bad["status"] == _exec_module().INVOCATION_FAILED and bad["result_xml"] is None,
            "drain H: and the contract classifies it as a failed invocation rather "
            "than a characterization result", f"[{bad['status']}]")


def test_kvgen_clock(binary: Path, root: Path, r: Result) -> None:
    """The engine runs on the simulator's clock, never ahead of it.

    IOFlowKvGen::step() used to advance the engine to its next event on EVERY
    wake-up, and the flow is also woken whenever a held (future-stamped) write
    falls due.  Request 0's eight prefix puts are stamped 86 us apart, so the
    first such wake-up, at ~86 us, processed request 1's arrival -- stamped one
    second later -- while seven of the eight prefix writes had not even been
    submitted.  Under the default ON_COMPLETION visibility those blocks were
    never-completed misses: the parent revision reports 1 hit and 1 restore read
    here, against 8 and 8 under IMMEDIATE visibility.

    The IMMEDIATE run is the control: there a hit does not depend on write
    completions, so it reports what the trace's reuse is.  With the engine
    correctly clocked, a second is ample for the device, and the default
    visibility must reproduce the control exactly.
    """
    case = dict(limit=2, block_tokens=8, bytes_per_token=512, max_io=1024,
                trace=CLOCK_REUSE, concurrent=4)
    dev = run_flow(binary, kvgen_xml(**case), root / "clock_dev")
    imm = run_flow(binary, kvgen_xml(**case, immediate_visibility=True), root / "clock_imm")
    ran(r, "KvGen clock (ON_COMPLETION)", dev)
    ran(r, "KvGen clock (IMMEDIATE control)", imm)
    cd, ci = kvgen_counters(dev), kvgen_counters(imm)
    check_accounting(r, cd, "KvGen clock")
    check_accounting(r, ci, "KvGen clock control")
    if not (cd and ci):
        r.check(False, "KvGen clock: both runs produced a result file")
        return

    def field(run: dict, tag: str) -> int:
        v = xml_field(run["result_xml"], tag)
        return int(v) if v is not None and v.isdigit() else -1

    r.check(ci["Requests_Replayed"] == 2 and field(imm, "Block_Hits") == 8
            and ci["Read_Request_Count"] == 8,
            "KvGen clock control: under IMMEDIATE visibility the fixture's 8-block "
            "prefix is reused and restored",
            f"replayed={ci['Requests_Replayed']} hits={field(imm, 'Block_Hits')} "
            f"reads={ci['Read_Request_Count']}")
    hits = field(dev, "Block_Hits")
    r.check(hits == 8 and cd["Read_Request_Count"] == 8,
            "KvGen clock: a prefix written one second earlier is hit and restored "
            "under the default ON_COMPLETION visibility (1 hit, 1 read before the "
            "engine was gated on the simulator's clock)",
            f"hits={hits} reads={cd['Read_Request_Count']}")
    never, unreadable = field(dev, "Miss_Never_Completed"), field(dev, "Miss_Unreadable")
    r.check(never == 0 and unreadable == 0,
            "KvGen clock: no lookup sees a block whose write the device has not yet "
            "been given time to complete",
            f"Miss_Never_Completed={never} Miss_Unreadable={unreadable}")
    same = all(cd[k] == ci[k] for k in ("Read_Request_Count", "Write_Request_Count",
                                         "Blocks_Written", "Bytes_Transferred"))
    r.check(same,
            "KvGen clock: ON_COMPLETION reproduces the IMMEDIATE control's device "
            "work exactly when the device keeps up",
            json.dumps({k: [cd[k], ci[k]] for k in ("Read_Request_Count",
                        "Write_Request_Count", "Blocks_Written", "Bytes_Transferred")}))

    # No busy loop: holding the engine back until its event is due must cost a
    # handful of wake-ups, not one per nanosecond of the one-second gap.
    probe = run_flow(binary, kvgen_xml(**case), root / "clock_steps",
                     env=dict(os.environ, KVGEN_DEBUG_EVERY="1"))
    ran(r, "KvGen clock (wake-ups)", probe)
    steps = probe["stderr"].count("[kvgen step ")
    r.check(0 < steps <= 64,
            "KvGen clock: gating the engine on the clock takes a small, bounded "
            "number of wake-ups", f"wake-ups={steps} (17 commands over 1 s)")


def main() -> int:
    global RUN_TIMEOUT_S
    ap = argparse.ArgumentParser(description="KV flow correctness and characterization")
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    ap.add_argument("--update-baselines", action="store_true")
    ap.add_argument("--keep", action="store_true", help="keep the temporary run tree")
    ap.add_argument("--timeout", type=int, default=None,
                    help=f"per-run wall-clock ceiling in seconds (default {RUN_TIMEOUT_S})")
    args = ap.parse_args()
    if args.timeout:
        RUN_TIMEOUT_S = args.timeout

    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    if not binary.is_file():
        print(f"error: no such binary: {binary}", file=sys.stderr)
        return 2

    print("=" * 78)
    print(f"binary  : {binary}")
    print(f"SHA-256 : {hashlib.sha256(binary.read_bytes()).hexdigest()}")
    print(f"trace   : {TRACE} {'(present)' if TRACE.exists() else '(ABSENT)'}")
    print("=" * 78)

    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-kv-"))
    try:
        print("\n-- IOFlowKVSession ------------------------------------------------")
        sess = test_kvsession(binary, root, r)
        print("\n-- IOFlowKvGen ----------------------------------------------------")
        gen = test_kvgen(binary, root, r)
        print("\n-- IOFlowKvGen end-of-workload drain (Stage 5E.2) -----------------")
        test_kvgen_drain(binary, root, r)
        print("\n-- IOFlowKvGen engine clock ---------------------------------------")
        test_kvgen_clock(binary, root, r)

        # ---- characterization baselines (Part 8) ----
        print("\n-- characterization baselines -------------------------------------")
        BASELINE_DIR.mkdir(exist_ok=True)
        for name, observed in (("kvsession", sess), ("kvgen", gen)):
            if not observed:
                r.skip(f"characterization: {name}", "the flow produced no artifacts")
                continue
            path = BASELINE_DIR / f"{name}.json"
            if args.update_baselines or not path.exists():
                path.write_text(json.dumps(observed, indent=2, sort_keys=True) + "\n")
                print(f"  recorded {path.relative_to(REPO)}")
                r.skip(f"characterization {name}: compared against a baseline",
                       "baseline (re-)recorded on this run")
            else:
                want = json.loads(path.read_text())
                same = want == observed
                r.check(same, f"characterization {name}: matches the recorded baseline",
                        "" if same else json.dumps({"expected": want, "observed": observed},
                                                   indent=2, sort_keys=True))
    finally:
        if args.keep:
            print(f"\n(run tree kept at {root})")
        else:
            shutil.rmtree(root, ignore_errors=True)

    print("\n" + "=" * 78)
    for what in r.passed:
        print(f"  PASS   {what}")
    for what, why in r.skipped:
        print(f"  SKIP   {what}\n           {why}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            for line in str(detail).splitlines():
                print(f"           {line}")
    print("=" * 78)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}   skipped {len(r.skipped)}")
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
