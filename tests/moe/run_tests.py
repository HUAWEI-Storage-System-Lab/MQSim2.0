#!/usr/bin/env python3
"""Correctness and characterization harness for IOFlowMoe.

The MoE expert-tier flow replays a captured routing schedule: for each forward
pass, for each MoE layer, the experts the router selected that the GPU pool does
not already hold are fetched from the SSD one after another, each followed by a
host install cost, and the layer's compute runs once they have all landed.

This harness asserts that flow's CURRENT behaviour - clauses A..P of Stage 5F's
correctness contract - and records a characterization baseline so the later
convergence onto one common AI-workload generator has something to be equivalent
to.  A baseline is a description of what the code does today; it is NOT a claim
that the behaviour is correct.  Anything suspected wrong is classified in the
stage artifacts instead of being frozen silently.

Every run happens in a temporary directory outside the source tree.  The binary
is never guessed: pass --binary or set MQSIM_BIN.

  tests/moe/run_tests.py --binary ./MQSim
  tests/moe/run_tests.py --binary ./MQSim --update-baselines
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
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
BASELINE_DIR = HERE / "baselines"

# ---------------------------------------------------------- T9d-1 inputs
#
# Each baseline case names the trace it was produced from, so a mismatch says
# WHICH input moved.  MoE cases do not share one trace: "tiny" and "splitting"
# run the same file, the others do not.  moe_tiny.jsonl and moe_lru.jsonl are
# byte-identical today, so they record the same hash -- that duplication is a
# property of the fixtures, not an error, and is recorded rather than hidden.
#
# No store-order hash appears here: no case in this suite sets <Store_Order>,
# and inventing an identity for an unused input would assert nothing.
# Filled from the "tiny" run's own result document, so the digest recorded is
# the EFFECTIVE one the simulator resolved rather than a guess from the XML.
MOE_DIGEST: dict = {}        # {case key: digest from THAT case's own result}

# Every DISTINCT workload configuration this baseline covers, keyed by case or
# "case.variant".  "splitting" and "concurrency" each run several variants, so a
# single hash per case would leave most configurations unbound -- which is what
# T9d-1 left behind.  One flat string -> hash map keeps the representation
# uniform; "tiny" keeps the key and value T9d-1 published.
def case_workloads() -> dict:
    T = TRACES
    out = {
        "tiny": moe_xml(trace=T / "moe_tiny.jsonl"),
        "lru": moe_xml(trace=T / "moe_lru.jsonl", gpu_cache=4),
        "two_layers": moe_xml(trace=T / "moe_two_layers.jsonl",
                              steps_out="steps.csv", fetches_out="fetches.csv"),
    }
    for xfer, mio in ((1024, 33792), (256, 33792), (1024, 512)):
        out[f"splitting.xfer{xfer}_maxio{mio}"] = moe_xml(
            trace=T / "moe_tiny.jsonl", xfer_kib=xfer, max_io=mio)
    for ssds in (1, 4):
        for inflight in (1, 4):
            out[f"concurrency.ssds{ssds}_inflight{inflight}"] = moe_xml(
                trace=T / "moe_concurrency.jsonl", fetches_out="fetches.csv",
                ssds=ssds, inflight=inflight, max_io=256, placement="LAYER_MAJOR")
    return out


CASE_TRACE = {
    "tiny": "moe_tiny.jsonl",
    "splitting": "moe_tiny.jsonl",
    "lru": "moe_lru.jsonl",
    "two_layers": "moe_two_layers.jsonl",
    "concurrency": "moe_concurrency.jsonl",
}

DIGEST_ELEMENT = re.compile(r'<Physical_Configuration_Provenance\s+Digest="([0-9a-f]{16})"')


def file_sha256(path) -> str:
    """The CONTENT identity of an input file, independent of where it sits."""
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def physical_digest(result_xml: str) -> str:
    """The effective digest, read from the run's own output rather than guessed."""
    m = DIGEST_ELEMENT.search(result_xml or "")
    return m.group(1) if m else ""


_TRACE_ELEMENT = re.compile(r"(<Trace>)([^<]*)(</Trace>)")


def workload_identity(xml: str) -> str:
    """SHA-256 of a workload with its trace PATH replaced by the trace's CONTENT.

    The generated MoE workload names its trace absolutely, so the raw document
    differs between two checkouts of one commit.  Substituting content for the
    path keeps every workload parameter in the identity while removing the only
    part that depends on where the repository lives.  Same contract as the KV
    suite's helper of this name; the two suites are independent by design.
    """
    def by_content(m):
        trace = Path(m.group(2))
        if not trace.is_file():
            raise FileNotFoundError(
                f"the workload names a trace that does not exist: {m.group(2)}")
        return m.group(1) + file_sha256(trace) + m.group(3)

    return hashlib.sha256(_TRACE_ELEMENT.sub(by_content, xml).encode()).hexdigest()


def check_inputs(r, case: str, expected: dict, observed: dict) -> None:
    """Verify input identity before a result is accepted, by category."""
    for key, label in (("ssdconfig_sha256", "SSD configuration content"),
                       ("trace_sha256", "input trace content"),
                       ("workload_identity_sha256", "workload identity"),
                       ("physical_digest", "PhysicalConfigDigest")):
        if key not in expected or expected[key] in (None, {}, ""):
            continue
        want, have = expected[key], observed.get(key)
        r.check(want == have, f"{case} input identity: {label} matches the baseline",
                f"baseline {want!r}, observed {have!r}")


def observed_inputs() -> dict:
    """The input identity of every case this baseline covers."""
    return {
        "ssdconfig_sha256": file_sha256(SSDCONFIG),
        "physical_digest": "",          # filled from the first run's output
        "case_trace": dict(CASE_TRACE),
        "trace_sha256": {name: file_sha256(TRACES / name)
                         for name in sorted(set(CASE_TRACE.values()))},
        "workload_identity_sha256": {k: workload_identity(x)
                                     for k, x in case_workloads().items()},
    }
TRACES = HERE / "traces"
# The frozen characterization checks read their OWN pinned configuration, not the
# product reference.  Reading the reference made the oracle track every product
# default change silently -- see the banner in that file.
SSDCONFIG = REPO / "tests" / "kv" / "ssdconfig-frozen-reference.xml"
# The real measured routing capture imported in Stage 5D, used for a provenance
# run alongside the small hand-built fixtures.
CAPTURE = REPO / "tests" / "kvgen" / "measured" / "routing" / "gate-capture.routing.jsonl"

SECTOR = 512
# dsv2-lite, from src/kvgen/moe/geometry.h: 3 projections x align(2048 x 1408 x 2, 4096).
EXPERT_BYTES = 3 * 2048 * 1408 * 2
EXPERTS_PER_LAYER = 64
RUN_TIMEOUT_S = int(os.environ.get("MQSIM_MOE_TIMEOUT", "3600"))


class Result:
    def __init__(self) -> None:
        self.passed: list[str] = []
        self.failed: list[tuple[str, str]] = []
        self.skipped: list[tuple[str, str]] = []

    def check(self, ok: bool, what: str, detail: str = "") -> bool:
        (self.passed.append(what) if ok else self.failed.append((what, detail)))
        return ok

    def skip(self, what: str, why: str) -> None:
        self.skipped.append((what, why))


STREAM = """		<Priority_Class>HIGH</Priority_Class>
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


def moe_xml(*, trace: Path, model="dsv2-lite", limit=0, gpu_cache=8,
            per_layer=True, host_cache=0, gpu_policy="LRU", max_io=33792,
            granularity=4096, xfer_kib=1024, placement="LAYER_MAJOR",
            fs="none", regions=1, hot=0.1, ssds=1, layer_us=1112.0,
            host_us=533.0, lookahead=0, inflight=1, steps_out="", fetches_out="") -> str:
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_Moe>
{STREAM}
			<Trace>{trace}</Trace>
			<Model>{model}</Model>
			<Limit>{limit}</Limit>
			<Gpu_Cache_Experts>{gpu_cache}</Gpu_Cache_Experts>
			<Gpu_Cache_Per_Layer>{'true' if per_layer else 'false'}</Gpu_Cache_Per_Layer>
			<Host_Cache_Experts>{host_cache}</Host_Cache_Experts>
			<Gpu_Policy>{gpu_policy}</Gpu_Policy>
			<Max_IO_Sectors>{max_io}</Max_IO_Sectors>
			<Alloc_Granularity>{granularity}</Alloc_Granularity>
			<Xfer_KiB>{xfer_kib}</Xfer_KiB>
			<Placement>{placement}</Placement>
			<Fs_Model>{fs}</Fs_Model>
			<Regions>{regions}</Regions>
			<Hot_Fraction>{hot}</Hot_Fraction>
			<Ssd_Count>{ssds}</Ssd_Count>
			<Layer_Compute_us>{layer_us}</Layer_Compute_us>
			<Host_Per_Expert_us>{host_us}</Host_Per_Expert_us>
			<Lookahead_Layers>{lookahead}</Lookahead_Layers>
			<Max_Inflight_Experts>{inflight}</Max_Inflight_Experts>
			<Steps_Out>{steps_out}</Steps_Out>
			<Fetches_Out>{fetches_out}</Fetches_Out>
		</IO_Flow_Parameter_Set_Moe>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


# The shared execution contract (T9d-2), loaded rather than reimplemented: this
# suite must not grow a second way to hash a binary or decide which result
# document belongs to which run.
EXEC = None


def _exec_module():
    global EXEC
    if EXEC is None:
        import importlib.util
        spec = importlib.util.spec_from_file_location(
            "execution_record", REPO / "tests" / "common" / "execution_record.py")
        EXEC = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(EXEC)
    return EXEC


def run_flow(binary: Path, xml: str, workdir: Path, ssdconfig: Path | None = None,
             *, required: tuple = (), expect_failure: bool = False) -> dict:
    """Run one MoE scenario under the execution contract.

    Five of this suite's scenarios never looked at the exit code, and the tiny
    case took its PhysicalConfigDigest one line BEFORE checking the exit code --
    so a failed run could contribute the digest that every other case is then
    compared against.  The contract settles execution validity first: the
    directory must hold no earlier result, the binary is hashed before the
    launch and again after, a non-zero exit is refused, the result is read from
    its exact expected path, and declared artifacts must exist.

    `expect_failure` is for the four cases that assert a configuration or trace
    is REJECTED.  Their outcome is returned rather than raised, with the status
    still reporting an invocation failure, so an intentional negative can never
    be read as a successful characterization.
    """
    started = time.monotonic()
    ex = _exec_module()
    cfg = ssdconfig or SSDCONFIG
    try:
        wd = ex.fresh_execution_dir(workdir.parent, workdir.name)
        record = ex.execute(binary=binary, workdir=wd,
                            inputs={"ssdconfig.xml": Path(cfg).read_text(),
                                    "workload.xml": xml},
                            argv_tail=["-i", "ssdconfig.xml", "-w", "workload.xml"],
                            repo=REPO, required_artifacts=required,
                            require_success=not expect_failure,
                            timeout=RUN_TIMEOUT_S)
    except ex.ExecutionProblem as problem:
        seconds = round(time.monotonic() - started, 1)
        print(f"  [run] {workdir.name}: {seconds}s  [{problem.status}]", flush=True)
        return {"returncode": -1, "stdout": "", "stderr": problem.message,
                "dir": workdir, "seconds": seconds, "result_xml": None,
                "status": problem.status, "problem": problem.message, "record": None}
    seconds = round(time.monotonic() - started, 1)
    produced = Path(record["invocation"]["working_directory"])
    if record["status"] in ex.RAN_SUCCESSFULLY:
        ex.write_record(record, produced)
    print(f"  [run] {workdir.name}: {seconds}s", flush=True)
    return {"returncode": record["observed"]["return_code"],
            "stdout": record["stdout"], "stderr": record.get("stderr", ""),
            "dir": produced, "seconds": seconds,
            "result_xml": record["result_xml"], "status": record["status"],
            "problem": "", "record": record}


def ran(r: "Result", case: str, out: dict) -> bool:
    """Did this invocation actually run and produce its artifacts?

    Recorded as a check, so a failed positive run REPORTS instead of skipping
    its assertions and quietly shrinking the suite.
    """
    ok = out.get("status") in _exec_module().RAN_SUCCESSFULLY and out["result_xml"]
    r.check(bool(ok), f"{case}: the invocation is execution-verified",
            f"[{out.get('status')}] {out.get('problem') or out.get('stderr', '')[:120]}")
    return bool(ok)


def field(text: str | None, tag: str) -> str | None:
    m = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", text or "")
    return m.group(1) if m else None


def num(run: dict, tag: str) -> int:
    v = field(run.get("result_xml"), tag)
    return int(v) if v is not None and v.lstrip("-").isdigit() else -1


def summary(stdout: str):
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", stdout)
    return (int(m.group(1)), int(m.group(2))) if m else None


def sha(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


def rows(path: Path) -> list[dict]:
    if not path.exists():
        return []
    with path.open() as f:
        return list(csv.DictReader(f))


def check_accounting(r: Result, run: dict, label: str) -> None:
    """Part 14.  One logical expert fetch fans out into several device commands,
    so fetches and commands are NOT one-to-one; the mapping is stated rather than
    asserted as equality.  Everything below IS an equality."""
    if not run.get("result_xml"):
        r.skip(f"{label}: accounting", "the run produced no result file")
        return
    gen_f, done_f = num(run, "Fetches_Generated"), num(run, "Expert_Fetches")
    gen_c, sub = num(run, "Commands_Generated"), num(run, "Device_Commands_Submitted")
    comp, pend = num(run, "Device_Commands_Completed"), num(run, "Commands_Pending_At_End")
    outst = num(run, "Commands_Outstanding_At_End")
    r.check(pend == 0, f"{label}: no generated command is left unsubmitted at end of run",
            f"Commands_Pending_At_End={pend}")
    r.check(outst == 0, f"{label}: no submitted command is still outstanding at end of run",
            f"Commands_Outstanding_At_End={outst}")
    r.check(gen_c == sub + pend, f"{label}: commands generated == submitted + still-pending",
            f"{gen_c} vs {sub}+{pend}")
    r.check(sub == comp, f"{label}: every submitted command was serviced", f"{sub} vs {comp}")
    r.check(gen_f == done_f, f"{label}: every logical expert fetch completed",
            f"generated {gen_f}, completed {done_f}")
    r.check(num(run, "Request_Count") == sub,
            f"{label}: Request_Count agrees with the flow's own submission count",
            f"{num(run, 'Request_Count')} vs {sub}")
    r.check(num(run, "Read_Request_Count") == sub and num(run, "Write_Request_Count") == 0,
            f"{label}: every MoE command is a read", "")
    g, s = summary(run["stdout"]) or (-1, -2)
    r.check(g == s == sub, f"{label}: the run summary agrees with the result file",
            f"generated {g}, serviced {s}, submitted {sub}")


def commands_per_expert(xfer_kib: int, max_io: int) -> int:
    """The expected fan-out, from first principles: the engine splits an expert
    at the loader's pread size and then at the device's command ceiling."""
    chunk = min(xfer_kib * 1024, max_io * SECTOR)
    return (EXPERT_BYTES + chunk - 1) // chunk


def test_contract(binary: Path, root: Path, r: Result) -> dict:
    observed: dict = {}

    # ---- A routing, C residency hit, D miss, G expert size, N completion -----
    tiny = run_flow(binary, moe_xml(trace=TRACES / "moe_tiny.jsonl"), root / "tiny")
    r.check(tiny["returncode"] == 0, "MoE: the tiny fixture runs cleanly",
            f"rc={tiny['returncode']}")
    # The digest is taken only AFTER the invocation is verified.  It used to be
    # read one line earlier, so a failed run could contribute the digest every
    # other case is then compared against.
    if ran(r, "MoE tiny", tiny):
        MOE_DIGEST["tiny"] = physical_digest(tiny["result_xml"])
    r.check(num(tiny, "Steps_Executed") == 2,
            "MoE N: both forward passes of the capture were executed",
            f"{num(tiny, 'Steps_Executed')}")
    r.check(num(tiny, "Expert_Demands") == 12,
            "MoE A: the routing input produces exactly the routed expert demand "
            "(2 passes x 6 experts)", f"{num(tiny, 'Expert_Demands')}")
    r.check(num(tiny, "SSD_Loads") == 6,
            "MoE D: the first pass misses every expert and creates six fetches",
            f"{num(tiny, 'SSD_Loads')}")
    r.check(num(tiny, "GPU_Hits") == 6,
            "MoE C: the second pass finds all six resident and fetches nothing",
            f"{num(tiny, 'GPU_Hits')}")
    r.check(num(tiny, "Expert_Fetches") == 6,
            "MoE C/D: six logical fetches in total, not twelve",
            f"{num(tiny, 'Expert_Fetches')}")
    want_bytes = 6 * EXPERT_BYTES
    got_bytes = int(float(field(tiny["result_xml"], "Bytes_Transferred") or 0))
    r.check(got_bytes == want_bytes,
            "MoE G: the transferred volume is exactly six experts of the model's "
            "computed size", f"{got_bytes} vs {want_bytes}")
    r.check(num(tiny, "Engine_Read_Bytes") == want_bytes,
            "MoE G: and the engine's own byte counter agrees with the device's", "")
    check_accounting(r, tiny, "MoE tiny")
    observed["tiny"] = {k: field(tiny["result_xml"], k) for k in (
        "Steps_Executed", "Expert_Demands", "GPU_Hits", "SSD_Loads", "Expert_Fetches",
        "Fetches_Generated", "Commands_Generated", "Device_Commands_Submitted",
        "Device_Commands_Completed", "Commands_Pending_At_End",
        "Commands_Outstanding_At_End", "Request_Count", "Read_Request_Count",
        "Write_Request_Count", "Bytes_Transferred", "Layer_Demands", "GPU_Evictions",
        "Engine_Device_Reads", "Engine_Read_Bytes")}

    # ---- J transfer splitting -----------------------------------------------
    # Same workload, three different split settings.  The command count must
    # follow the derivation exactly and the byte volume must not move.
    split_obs = {}
    for xfer, mio in ((1024, 33792), (256, 33792), (1024, 512)):
        run = run_flow(binary, moe_xml(trace=TRACES / "moe_tiny.jsonl",
                                       xfer_kib=xfer, max_io=mio),
                       root / f"split_{xfer}_{mio}")
        if not ran(r, f"MoE splitting {xfer}/{mio}", run):
            continue
        MOE_DIGEST[f"splitting.xfer{xfer}_maxio{mio}"] = physical_digest(run["result_xml"])
        want = 6 * commands_per_expert(xfer, mio)
        got = num(run, "Device_Commands_Submitted")
        r.check(got == want,
                f"MoE J: xfer {xfer} KiB / max_io {mio} sectors splits each expert "
                f"into {commands_per_expert(xfer, mio)} commands",
                f"{got} vs {want}")
        b = int(float(field(run["result_xml"], "Bytes_Transferred") or 0))
        r.check(b == want_bytes,
                f"MoE J: splitting at xfer {xfer}/max_io {mio} changes shape, not volume",
                f"{b} vs {want_bytes}")
        check_accounting(r, run, f"MoE split {xfer}/{mio}")
        split_obs[f"xfer{xfer}_maxio{mio}"] = {
            "commands": field(run["result_xml"], "Device_Commands_Submitted"),
            "bytes": field(run["result_xml"], "Bytes_Transferred")}
    observed["splitting"] = split_obs

    # ---- E LRU --------------------------------------------------------------
    # Four per-layer slots against six experts, visited twice.  The first pass
    # loads six and evicts two; the second finds whatever LRU kept.
    lru = run_flow(binary, moe_xml(trace=TRACES / "moe_lru.jsonl", gpu_cache=4),
                   root / "lru")
    ran(r, "MoE lru", lru)
    MOE_DIGEST["lru"] = physical_digest(lru["result_xml"] or "")
    loads, hits, evics = num(lru, "SSD_Loads"), num(lru, "GPU_Hits"), num(lru, "GPU_Evictions")
    r.check(loads + hits == 12,
            "MoE E: every one of the twelve demands is either a hit or a load",
            f"{loads} loads + {hits} hits")
    r.check(evics == loads - 4 if loads >= 4 else True,
            "MoE E: a four-slot pool evicts exactly the loads beyond its capacity",
            f"loads {loads}, evictions {evics}, capacity 4")
    # The exact prediction, not a vague "some hits".  Six experts accessed in a
    # fixed order, twice, through a four-slot LRU pool is the classic cyclic-scan
    # pathology: at the end of pass one LRU holds {2,3,4,5}; pass two asks for 0
    # first, which is the one LRU just discarded, and every subsequent request
    # evicts the entry that is about to be asked for.  The hit rate is exactly
    # ZERO and every demand is a load.
    #
    # An earlier version of this case asserted `0 < hits < 6` - "a partial hit
    # rate, not all or nothing" - which is a naive expectation rather than a
    # property of LRU, and it failed against correct behaviour.
    r.check(hits == 0 and loads == 12,
            "MoE E: six experts cycling through a four-slot LRU pool hit exactly zero "
            "times - the textbook scan pathology, reproduced exactly",
            f"hits {hits}, loads {loads}")
    r.check(evics == 8,
            "MoE E: and evict exactly eight times (12 loads into 4 slots)",
            f"{evics}")
    check_accounting(r, lru, "MoE lru")
    observed["lru"] = {k: field(lru["result_xml"], k) for k in (
        "SSD_Loads", "GPU_Hits", "GPU_Evictions", "Expert_Fetches",
        "Device_Commands_Submitted", "Bytes_Transferred")}

    # ---- B deduplication ----------------------------------------------------
    # The capture SCHEMA forbids an expert repeated inside one layer record, so
    # intra-layer deduplication is enforced at the loader and cannot be expressed
    # in a valid trace at all.  Asserted as the refusal it is.
    # expect_failure: this case asserts the trace is REJECTED.
    dup = run_flow(binary, moe_xml(trace=TRACES / "moe_dedup_rejected.jsonl"),
                   root / "dedup_rejected", expect_failure=True)
    blob = dup["stdout"] + dup["stderr"]
    r.check(dup["returncode"] == 1 and "appears twice in layer" in blob,
            "MoE B: a per-token routing record - the same expert twice in one layer - "
            "is refused by the loader rather than over-counting a shared load",
            f"rc={dup['returncode']}")

    # Expert identity is layer-scoped: the same expert index in two layers is two
    # distinct objects and both must load.
    scope = run_flow(binary, moe_xml(trace=TRACES / "moe_layer_scope.jsonl"),
                     root / "layer_scope")
    ran(r, "MoE layer_scope", scope)
    r.check(num(scope, "SSD_Loads") == 2 and num(scope, "Expert_Fetches") == 2,
            "MoE B: expert 3 of layer 1 and expert 3 of layer 2 are distinct objects "
            "and load separately", f"loads {num(scope, 'SSD_Loads')}")
    check_accounting(r, scope, "MoE layer_scope")

    # ---- L completion gating, M layer order ---------------------------------
    steps_csv, fetches_csv = "steps.csv", "fetches.csv"
    # Both CSVs are declared required: the assertions below read them, and
    # rows() would otherwise turn a missing file into an empty list that shows
    # up later as a numerical mismatch instead of a missing artifact.
    two = run_flow(binary, moe_xml(trace=TRACES / "moe_two_layers.jsonl",
                                   steps_out=steps_csv, fetches_out=fetches_csv),
                   root / "two_layers", required=(steps_csv, fetches_csv))
    ran(r, "MoE two_layers", two)
    MOE_DIGEST["two_layers"] = physical_digest(two["result_xml"] or "")
    sr = rows(two["dir"] / steps_csv)
    fr = rows(two["dir"] / fetches_csv)
    r.check(len(sr) == 1, "MoE M: the two-layer pass is recorded as one forward pass",
            f"{len(sr)} rows")
    r.check(len(fr) == 12, "MoE M: twelve experts across the two layers are fetched",
            f"{len(fr)} rows")
    if fr and sr:
        l1 = [x for x in fr if x["layer"] == "1"]
        l2 = [x for x in fr if x["layer"] == "2"]
        r.check(len(l1) == 6 and len(l2) == 6,
                "MoE M: six fetches attributed to each layer",
                f"layer1 {len(l1)} layer2 {len(l2)}")
        if l1 and l2:
            # At lookahead 0 the fetcher may only work on the layer about to
            # compute, so no layer-2 fetch may START before every layer-1 fetch
            # has finished.
            last_l1_end = max(int(x["end_ns"]) for x in l1)
            first_l2_start = min(int(x["start_ns"]) for x in l2)
            r.check(first_l2_start >= last_l1_end,
                    "MoE M: at lookahead 0 no layer-2 fetch starts before every "
                    "layer-1 fetch has landed",
                    f"first layer-2 start {first_l2_start} < last layer-1 end {last_l1_end}")
        # L: the pass cannot end before its last expert landed plus a compute.
        end_ns = int(sr[0]["end_ns"])
        last_land = max(int(x["end_ns"]) for x in fr)
        r.check(end_ns > last_land,
                "MoE L: the pass ends strictly after its last expert landed - compute "
                "is gated on readiness", f"end {end_ns} vs last landing {last_land}")
    check_accounting(r, two, "MoE two_layers")
    observed["two_layers"] = {
        "steps_csv_sha256": sha((two["dir"] / steps_csv).read_text()) if sr else None,
        "fetch_count": len(fr),
        "fetch_identity_sha256": sha("\n".join(
            f"{x['step']},{x['layer']},{x['expert']},{x['commands']},{x['issue']}"
            for x in sorted(fr, key=lambda y: (int(y["layer"]), int(y["expert"]))))) if fr else None,
        "commands": field(two["result_xml"], "Device_Commands_Submitted"),
        "bytes": field(two["result_xml"], "Bytes_Transferred")}

    # ---- O determinism ------------------------------------------------------
    again = run_flow(binary, moe_xml(trace=TRACES / "moe_tiny.jsonl"), root / "tiny_again")
    ran(r, "MoE tiny_again", again)
    r.check(again["result_xml"] is not None
            and sha(again["result_xml"]) == sha(tiny["result_xml"]),
            "MoE O: the same configuration twice produces a byte-identical result file")

    # ---- P error cases ------------------------------------------------------
    bad = [("Max_Inflight_Experts 0", dict(inflight=0)),
           ("Ssd_Count 0", dict(ssds=0)),
           ("Max_IO_Sectors 0", dict(max_io=0)),
           ("Max_IO_Sectors above the NVMe ceiling", dict(max_io=70000)),
           ("Xfer_KiB 0", dict(xfer_kib=0)),
           ("Regions 0", dict(regions=0)),
           ("a GPU pool larger than the model's experts per layer",
            dict(gpu_cache=EXPERTS_PER_LAYER + 1)),
           ("an unknown Placement", dict(placement="NO_SUCH_POLICY")),
           ("an unknown Gpu_Policy", dict(gpu_policy="NO_SUCH_POLICY")),
           ("an unknown Fs_Model", dict(fs="xfs")),
           ("an unknown Model", dict(model="no-such-model"))]
    for i, (what, kw) in enumerate(bad):
        run = run_flow(binary, moe_xml(trace=TRACES / "moe_tiny.jsonl", **kw),
                       root / f"bad_{i}", expect_failure=True)
        blob = run["stdout"] + run["stderr"]
        r.check(run["returncode"] == 1 and "ERROR:" in blob,
                f"MoE P: {what} is refused with exit 1 and a diagnostic",
                f"rc={run['returncode']}")
        r.check(not re.search(r"abort|terminating due to|libc\+\+abi", blob, re.I),
                f"MoE P: {what} fails cleanly, without an abort or uncaught exception", "")

    # Malformed and missing traces - the G-01 boundary.
    for i, (what, body) in enumerate([
            ("a missing trace file", None),
            ("a trace naming a dense layer",
             '{"timestamp_ns":0,"step":0,"phase":"prefill","batch_tokens":1,'
             '"request_ids":[0],"layers":[{"layer":0,"experts":[0,1,2,3,4,5]}]}'),
            ("a trace naming an expert outside the model",
             '{"timestamp_ns":0,"step":0,"phase":"prefill","batch_tokens":1,'
             '"request_ids":[0],"layers":[{"layer":1,"experts":[0,1,2,3,4,99]}]}'),
            ("a trace with more experts than the batch could route",
             '{"timestamp_ns":0,"step":0,"phase":"prefill","batch_tokens":1,'
             '"request_ids":[0],"layers":[{"layer":1,"experts":[0,1,2,3,4,5,6]}]}'),
            ("a trace carrying no routing steps", "")]):
        d = root / f"badtrace_{i}"
        d.mkdir(parents=True, exist_ok=True)
        if body is None:
            t = d / "does_not_exist.jsonl"
        else:
            t = d / "trace.jsonl"
            t.write_text(body + ("\n" if body else ""))
        run = run_flow(binary, moe_xml(trace=t), d, expect_failure=True)
        blob = run["stdout"] + run["stderr"]
        r.check(run["returncode"] == 1 and "ERROR:" in blob,
                f"MoE P: {what} is refused with exit 1 and a diagnostic",
                f"rc={run['returncode']}")
        r.check(not re.search(r"abort|terminating due to|libc\+\+abi", blob, re.I),
                f"MoE P: {what} fails cleanly, without an abort or uncaught exception", "")

    # ---- F pinning ----------------------------------------------------------
    r.skip("MoE F: an expert required by an active layer cannot be evicted",
           "NOT_IMPLEMENTED_CURRENTLY - src/kvgen/moe/expert_cache.h has no pin, lock or "
           "reserve concept, so the current implementation does not intend pinning. The "
           "consequence is recorded in correctness_contract.md: with a pool smaller than a "
           "layer's demand, an expert loaded early in a layer can be evicted by a later "
           "expert of the SAME layer before that layer computes. The flow still waits for "
           "every fetch, so no I/O is lost; what is affected is the modelled residency.")

    # ---- I placement / K multi-SSD ------------------------------------------
    r.skip("MoE I: a known (layer, expert) maps to a deterministic address",
           "covered by tests/kvgen/test_moe_placement.cpp (27 assertions over the address "
           "map). IOFlowMoe writes no per-command LBA record, so the address sequence is "
           "not observable through a simulator run; the flow-level guarantee asserted here "
           "instead is that the arena is the flow's own LHA range, which ExpertPlacement "
           "refuses to overflow.")
    return observed


def test_concurrency(binary: Path, root: Path, r: Result) -> dict:
    """Part 9.  Fetch concurrency 1 against > 1, on one and on several placement
    devices, proving the in-flight bound is real and nothing is lost either way."""
    obs = {}
    base = dict(trace=TRACES / "moe_concurrency.jsonl", fetches_out="fetches.csv")
    for ssds in (1, 4):
        prev_span = None
        for inflight in (1, 4):
            run = run_flow(binary, moe_xml(**base, ssds=ssds, inflight=inflight,
                                           max_io=256, placement="LAYER_MAJOR"),
                           root / f"conc_s{ssds}_i{inflight}",
                           required=("fetches.csv",))
            MOE_DIGEST[f"concurrency.ssds{ssds}_inflight{inflight}"] = \
                physical_digest(run["result_xml"] or "")
            tag = f"ssds {ssds}, in-flight {inflight}"
            r.check(run["returncode"] == 0, f"MoE H: {tag} runs cleanly",
                    f"rc={run['returncode']}")
            check_accounting(r, run, f"MoE conc s{ssds}i{inflight}")
            r.check(num(run, "Expert_Fetches") == 4,
                    f"MoE H: {tag} fetches all four experts exactly once",
                    f"{num(run, 'Expert_Fetches')}")
            fr = rows(run["dir"] / "fetches.csv")
            if len(fr) == 4:
                iv = sorted((int(x["start_ns"]), int(x["end_ns"])) for x in fr)
                overlaps = sum(1 for a, b in zip(iv, iv[1:]) if b[0] < a[1])
                if inflight == 1:
                    r.check(overlaps == 0,
                            f"MoE H: at in-flight 1 no two expert fetches overlap "
                            f"({tag})", f"{overlaps} overlapping pairs")
                else:
                    r.check(overlaps >= 1,
                            f"MoE H: above in-flight 1 expert fetches do overlap "
                            f"({tag}) - the bound is not vacuous",
                            f"{overlaps} overlapping pairs")
                span = max(x[1] for x in iv) - min(x[0] for x in iv)
                if prev_span is not None:
                    r.check(span <= prev_span,
                            f"MoE H: raising in-flight from 1 to 4 does not lengthen the "
                            f"fetch span ({tag})", f"{span} vs {prev_span}")
                prev_span = span
            obs[f"ssds{ssds}_inflight{inflight}"] = {
                "fetches": field(run["result_xml"], "Expert_Fetches"),
                "commands": field(run["result_xml"], "Device_Commands_Submitted"),
                "bytes": field(run["result_xml"], "Bytes_Transferred")}
    # K: the placement device count changes addresses, never the logical work.
    a = obs.get("ssds1_inflight1", {})
    b = obs.get("ssds4_inflight1", {})
    r.check(a.get("fetches") == b.get("fetches") and a.get("bytes") == b.get("bytes"),
            "MoE K: striping the store over four placement devices changes where the "
            "experts live, not how many or how large they are",
            f"{a} vs {b}")
    return obs


def test_termination(binary: Path, root: Path, r: Result) -> None:
    """Part 15.  Specifically hunting the class of bug found in IOFlowKvGen:
    'generator exhausted' treated as 'all work drained'."""
    # A capture with no routing steps at all.
    # expect_failure: a capture carrying no steps must be refused.
    zero = run_flow(binary, moe_xml(trace=TRACES / "moe_zero_steps.jsonl"),
                    root / "term_zero", expect_failure=True)
    blob = zero["stdout"] + zero["stderr"]
    r.check(zero["returncode"] == 1 and "carried no steps" in blob,
            "MoE term: a capture with no routing steps is refused, not run empty",
            f"rc={zero['returncode']}")

    # One pass; one pass whose last layer waits on several experts; and a Limit
    # strictly below the capture length.
    #
    # The Limit case used to run the real 72-step capture at the reference's
    # 128 KiB command ceiling - 813 expert demands over three passes, ~107,000
    # device commands, and around fifty minutes of CPU.  That is not a routine
    # regression.  It is replaced by moe_multi_step, which asserts exactly the
    # same property (a Limit below the capture executes precisely that many
    # passes, and the run terminates with nothing pending or outstanding) on a
    # five-step fixture that finishes in seconds.  The real capture is still run,
    # as an opt-in provenance case under --with-capture; see test_results.md.
    for name, trace, limit in (("one_step", TRACES / "moe_concurrency.jsonl", 0),
                               ("multi_expert_last_layer", TRACES / "moe_two_layers.jsonl", 0),
                               ("limit_below_capture", TRACES / "moe_multi_step.jsonl", 3)):
        if not Path(trace).exists():
            r.skip(f"MoE term: {name}", f"the trace {trace} is absent")
            continue
        run = run_flow(binary, moe_xml(trace=Path(trace), limit=limit, max_io=256),
                       root / f"term_{name}")
        r.check(run["returncode"] == 0, f"MoE term: {name} terminates cleanly",
                f"rc={run['returncode']}")
        check_accounting(r, run, f"MoE term {name}")
        # The drain question, stated directly.
        r.check(num(run, "Commands_Pending_At_End") == 0
                and num(run, "Commands_Outstanding_At_End") == 0,
                f"MoE term: {name} leaves nothing generated-but-unsubmitted and nothing "
                "submitted-but-unretired - generator exhaustion did not end the flow "
                "early", f"pending {num(run, 'Commands_Pending_At_End')}, "
                f"outstanding {num(run, 'Commands_Outstanding_At_End')}")
        if limit:
            r.check(num(run, "Steps_Executed") == limit,
                    f"MoE term: a Limit below the capture executes exactly that many passes",
                    f"{num(run, 'Steps_Executed')} vs {limit}")

    # Opt-in provenance run: the genuine measured capture, one forward pass, at a
    # coarse split so it stays minutes rather than an hour.  Off by default
    # because it is far heavier than every other case here; it proves the flow
    # runs on real router output, which no hand-built fixture can.
    if os.environ.get("MQSIM_MOE_WITH_CAPTURE") and CAPTURE.exists():
        run = run_flow(binary, moe_xml(trace=CAPTURE, limit=1, max_io=33792,
                                       xfer_kib=1024), root / "capture_provenance")
        r.check(run["returncode"] == 0,
                "MoE term: one forward pass of the real routing capture runs cleanly",
                f"rc={run['returncode']}")
        check_accounting(r, run, "MoE capture")
        r.check(num(run, "Steps_Executed") == 1,
                "MoE term: Limit 1 over a 72-step capture executes exactly one pass",
                f"{num(run, 'Steps_Executed')}")
    else:
        r.skip("MoE term: the real routing capture",
               "opt-in - set MQSIM_MOE_WITH_CAPTURE=1. One pass of the capture is ~8,500 "
               "device commands; three passes at the reference's 128 KiB ceiling is "
               "~107,000 and around fifty minutes of CPU, which is why it is not in the "
               "routine set.")

    # Queue backpressure: many commands due against a shallow submission queue.
    shallow = HERE / "ssdconfig-shallow-queue.xml"
    if shallow.exists():
        # The last direct launch in this suite, now through the same contract.
        # It is the only case running a different SSD configuration, which is why
        # run_flow takes one rather than being bypassed.
        run = run_flow(binary, moe_xml(trace=TRACES / "moe_two_layers.jsonl",
                                       max_io=256, inflight=8),
                       root / "term_backpressure", shallow)
        r.check(run["returncode"] == 0,
                "MoE term: eight concurrent expert fetches through a 16-deep submission "
                "queue run cleanly", f"rc={run['returncode']}")
        if ran(r, "MoE term backpressure", run):
            check_accounting(r, run, "MoE term backpressure")
    else:
        r.skip("MoE term: submission-queue backpressure", f"{shallow} is absent")


def main() -> int:
    ap = argparse.ArgumentParser(description="IOFlowMoe correctness and characterization")
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    ap.add_argument("--update-baselines", action="store_true")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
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
    print(f"capture : {CAPTURE} {'(present)' if CAPTURE.exists() else '(ABSENT)'}")
    print("=" * 78)

    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-moe-"))
    observed: dict = {}
    try:
        print("\n-- correctness contract (clauses A..P) ----------------------------")
        observed.update(test_contract(binary, root, r))
        print("\n-- fetch concurrency and multi-device placement -------------------")
        observed["concurrency"] = test_concurrency(binary, root, r)
        print("\n-- termination ----------------------------------------------------")
        test_termination(binary, root, r)

        # T9d-1: record the input identity of every covered case, and check it
        # against the frozen expectation before the results are compared.
        inputs = observed_inputs()
        # One digest value for the baseline: every case runs the same frozen SSD
        # configuration.  It is still READ from each case's own result below, so
        # the shared expectation is verified case by case rather than assumed.
        inputs["physical_digest"] = MOE_DIGEST.get("tiny", "")
        observed["inputs"] = inputs
        _bpath = BASELINE_DIR / "moe.json"
        if _bpath.exists() and not args.update_baselines:
            _exp = json.loads(_bpath.read_text()).get("inputs", {})
            # The configuration is shared, so it is checked once.
            r.check(_exp.get("ssdconfig_sha256") == inputs["ssdconfig_sha256"],
                    "MoE input identity: SSD configuration content matches the baseline",
                    f"baseline {_exp.get('ssdconfig_sha256')!r}, "
                    f"observed {inputs['ssdconfig_sha256']!r}")

            # Then every workload configuration separately: its own trace, its
            # own identity, and the digest READ FROM ITS OWN result document.
            # A trace hash alone does not bind a result -- "lru" and "tiny" read
            # byte-identical traces and differ only in Gpu_Cache_Experts, so
            # without the workload identity a changed cache size would leave the
            # recorded inputs looking untouched.
            exp_wl = _exp.get("workload_identity_sha256", {})
            exp_traces = _exp.get("trace_sha256", {})
            want_digest = _exp.get("physical_digest")
            for case in sorted(set(exp_wl) | set(inputs["workload_identity_sha256"])):
                trace_name = _exp.get("case_trace", {}).get(case.split(".")[0])
                check_inputs(r, f"MoE.{case}", {
                    "trace_sha256": exp_traces.get(trace_name),
                    "workload_identity_sha256": exp_wl.get(case),
                    "physical_digest": want_digest,
                }, {
                    "trace_sha256": inputs["trace_sha256"].get(trace_name),
                    "workload_identity_sha256":
                        inputs["workload_identity_sha256"].get(case),
                    "physical_digest": MOE_DIGEST.get(case),
                })

        print("\n-- characterization baseline --------------------------------------")
        BASELINE_DIR.mkdir(exist_ok=True)
        path = BASELINE_DIR / "moe.json"
        if args.update_baselines or not path.exists():
            path.write_text(json.dumps(observed, indent=2, sort_keys=True) + "\n")
            print(f"  recorded {path.relative_to(REPO)}")
            r.skip("characterization moe: compared against a baseline",
                   "baseline (re-)recorded on this run")
        else:
            want = json.loads(path.read_text())
            same = want == observed
            r.check(same, "characterization moe: matches the recorded baseline",
                    "" if same else json.dumps({"expected": want, "observed": observed},
                                               indent=2, sort_keys=True))
    finally:
        if args.keep:
            print(f"\n(run tree kept at {root})")
        else:
            shutil.rmtree(root, ignore_errors=True)

    print("\n" + "=" * 78)
    for w in r.passed:
        print(f"  PASS   {w}")
    for w, why in r.skipped:
        print(f"  SKIP   {w}\n           {why}")
    for w, d in r.failed:
        print(f"  FAIL   {w}")
        for line in str(d).splitlines():
            print(f"           {line}")
    print("=" * 78)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}   skipped {len(r.skipped)}")
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
