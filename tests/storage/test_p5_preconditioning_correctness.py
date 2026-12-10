#!/usr/bin/env python3
"""A5.5 Phase 5: preconditioning correctness for KvGen, MoE, and the shared
FTL CMT-sizing path.

THREE DEFECTS, EACH PINNED DIRECTLY AGAINST THE ACTUAL FTL STATE.

A4STAT-01 (P5-2).  IOFlowKvGen::GetStatistics and IOFlowMoe::GetStatistics each
built a Utils::WorkloadStatistics from scratch and never copied this flow's own
(correctly configured) initial_occupancy_ratio member into it.
FTL::PerformPrecondition reads ONLY the stats object, so a configured nonzero
<Initial_Occupancy_Percentage> silently preconditioned ZERO pages for every
KvGen and MoE flow, regardless of what was asked for. The simulator's own
"Preconditioned stream N: requested X% ..." diagnostic (the same line
test_preconditioning_contract.py and test_n37_preconditioning_occupancy_source.py
read) is the witness: before the fix it always reported "requested 0%" for
KvGen/MoE no matter the configuration; after the fix it reports the configured
percentage with a matching nonzero target/selected/mapped.

A4STAT-02 (P5-8).  FTL::PerformPrecondition's CMT_Sharing_Mode::SHARED branch
weights each stream's share of a shared CMT by
1/Average_inter_arrival_time_nano_sec * Average_request_size_sector.  KvGen and
MoE have no notion of a fixed inter-arrival rate, so both fields stay at
WorkloadStatistics's own default of 0 -- 1.0/0.0 is +inf, and inf * 0 is NaN.
Casting a non-finite double to unsigned int is undefined behaviour; measured
directly (see below), the pre-fix binary did not merely compute a wrong number
-- it HUNG, past any reasonable timeout, on a configuration this exact (an
Ideal_Mapping_Table=false, CMT_Sharing_Mode=SHARED device with a KvGen flow).
The fix weights every stream by FTL::ComputeWorkloadRate's actual output and
falls back to EQUAL_SIZE_PARTITIONING's own formula -- not a new policy --
whenever that output, or the aggregate rate, is zero or non-finite.

P5-9.  Initial_Occupancy_Percentage is unsigned, and std::stoul accepts a
leading '-' by wrapping the negated value into the unsigned range rather than
rejecting it. A negative or out-of-range configuration is now refused
explicitly, by StreamParameterSet itself, naming the actual value the user
wrote.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import importlib.util       # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

sys.path.insert(0, str(REPO / "tests" / "common"))
from live_exec import run_live  # noqa: E402


def _run_mqsim(binary: Path, cwd: Path, *, timeout: int, label: str):
    """This file's own shared wrapper around run_live(), used by
    every one of this script's four simulator invocations -- each
    previously its own bare subprocess.run(capture_output=True), silently
    buffered for however long a preconditioning sweep took (measured at
    up to ~720s for this file's own full run).
    Returns (returncode_or_"TIMEOUT", merged_stdout_plus_stderr), matching
    the exact shape every call site below already expects -- full content
    read back from the log files run_live always writes, not its bounded
    in-memory tail, since several call sites search for a substring
    ("ERROR", a specific occupancy value) that is not guaranteed to be near
    the end of the output.
    """
    result = run_live([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                       cwd=cwd, stdin=subprocess.DEVNULL, timeout=timeout,
                       label=label, phase="simulate", log_dir=cwd)
    if result.timed_out:
        return "TIMEOUT", ""
    stdout = result.stdout_path.read_text(errors="replace") if result.stdout_path else ""
    stderr = result.stderr_path.read_text(errors="replace") if result.stderr_path else ""
    return result.returncode, stdout + stderr

# tests/kv/run_tests.py and tests/moe/run_tests.py share the same module
# basename ("run_tests"), so a plain `import run_tests` after inserting both
# directories onto sys.path resolves to whichever one sys.path happens to list
# first -- not necessarily the one actually wanted. Both are loaded explicitly
# by file path instead, under distinct names, so which one is "KV" and which is
# "MOE" is never left to path ordering.
def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


KV = _load("kv_run_tests", REPO / "tests" / "kv" / "run_tests.py")
MOE = _load("moe_run_tests", REPO / "tests" / "moe" / "run_tests.py")

SUMMARY = re.compile(
    r"Preconditioned stream (\d+): requested (\d+)% of (\d+) usable logical pages, "
    r"target (\d+), selected (\d+), mapped (\d+), distribution (\w+), digest 0x([0-9a-f]+)")

# A small geometry, exactly test_preconditioning_contract.py's: a 100% KvGen
# precondition on the shipped geometry would need tens of millions of mapping
# entries before the simulation even starts.
GEOMETRY = {
    "Flash_Channel_Count": 4,
    "Chip_No_Per_Channel": 1,
    "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 128,
    "Page_No_Per_Block": 512,
}


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def small_kvgen_config(enable_preconditioning=True, ideal_mapping=None, cmt_capacity=None,
                        overprovisioning=None) -> str:
    cfg = KV.SSDCONFIG.read_text()
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 f"<Enabled_Preconditioning>{'true' if enable_preconditioning else 'false'}</Enabled_Preconditioning>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    if ideal_mapping is not None:
        cfg = re.sub(r"<Ideal_Mapping_Table>\w+</Ideal_Mapping_Table>",
                     f"<Ideal_Mapping_Table>{'true' if ideal_mapping else 'false'}</Ideal_Mapping_Table>", cfg)
    if cmt_capacity is not None:
        cfg = re.sub(r"<CMT_Capacity>\d+</CMT_Capacity>", f"<CMT_Capacity>{cmt_capacity}</CMT_Capacity>", cfg)
    if overprovisioning is not None:
        cfg = re.sub(r"<Overprovisioning_Ratio>[\d.]+</Overprovisioning_Ratio>",
                     f"<Overprovisioning_Ratio>{overprovisioning}</Overprovisioning_Ratio>", cfg)
    return cfg


def small_kvgen_workload(occupancy: int, limit: int = 6) -> str:
    wl = KV.kvgen_xml(limit=limit)
    wl = wl.replace("<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>",
                     f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>")
    wl = wl.replace("<Channel_IDs>0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15</Channel_IDs>",
                     "<Channel_IDs>0,1,2,3</Channel_IDs>")
    wl = wl.replace("<Chip_IDs>0,1</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>")
    wl = wl.replace("<Die_IDs>0,1</Die_IDs>", "<Die_IDs>0</Die_IDs>")
    wl = wl.replace("<Plane_IDs>0,1,2,3</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>")
    return wl


def run_kvgen(binary: Path, root: Path, name: str, *, occupancy: int,
              ideal_mapping=None, cmt_capacity=None, overprovisioning=None, timeout=120) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(small_kvgen_config(
        ideal_mapping=ideal_mapping, cmt_capacity=cmt_capacity, overprovisioning=overprovisioning))
    (d / "workload.xml").write_text(small_kvgen_workload(occupancy))
    rc, out = _run_mqsim(binary, d, timeout=timeout, label=name)
    if rc == "TIMEOUT":
        return {"rc": "TIMEOUT", "out": "", "summary": None, "error": "did not terminate"}
    m = SUMMARY.search(out)
    summary = None
    if m:
        summary = {"stream": int(m.group(1)), "percent": int(m.group(2)),
                   "capacity": int(m.group(3)), "target": int(m.group(4)),
                   "selected": int(m.group(5)), "mapped": int(m.group(6)),
                   "distribution": m.group(7), "digest": m.group(8)}
    err = next((l.strip() for l in out.splitlines() if "ERROR" in l), "")
    return {"rc": rc, "out": out, "summary": summary, "error": err}


def run_moe(binary: Path, root: Path, name: str, *, occupancy: int, timeout=180) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = MOE.SSDCONFIG.read_text()
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 "<Enabled_Preconditioning>true</Enabled_Preconditioning>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)
    trace = MOE.TRACES / "moe_tiny.jsonl"
    wl = MOE.moe_xml(trace=trace, limit=0)
    wl = wl.replace("<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>",
                     f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>")
    (d / "workload.xml").write_text(wl)
    rc, out = _run_mqsim(binary, d, timeout=timeout, label=name)
    if rc == "TIMEOUT":
        return {"rc": "TIMEOUT", "out": "", "summary": None, "error": "did not terminate"}
    m = SUMMARY.search(out)
    summary = None
    if m:
        summary = {"stream": int(m.group(1)), "percent": int(m.group(2)),
                   "capacity": int(m.group(3)), "target": int(m.group(4)),
                   "selected": int(m.group(5)), "mapped": int(m.group(6)),
                   "distribution": m.group(7), "digest": m.group(8)}
    err = next((l.strip() for l in out.splitlines() if "ERROR" in l), "")
    return {"rc": rc, "out": out, "summary": summary, "error": err}


def expected_target(capacity: int, percent: int) -> int:
    return (capacity * percent + 50) // 100


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN", "./MQSim"))
    args = ap.parse_args()
    binary = Path(args.binary).resolve()
    if not binary.exists():
        print(f"binary not found: {binary}")
        return 2

    r = Result()
    root = Path(tempfile.mkdtemp(prefix="p5-precond-"))
    try:
        # ---- A4STAT-01: KvGen occupancy propagation, at every required level --
        # 80%+ at this geometry's default 7% overprovisioning genuinely has no
        # room (the same FDP write-frontier arithmetic test_preconditioning_
        # contract.py and test_fdp_preconditioning.py document: 84 of 95 free
        # blocks per plane after the frontier reservation), so the "valid
        # high-occupancy configuration" case below raises overprovisioning to
        # its own ROOMY_OP rather than asking this geometry to do something it
        # was never meant to at 7%.
        #
        # occ=50 needs the same treatment, for the same underlying reason,
        # independently confirmed: this KvGen replay never overwrites or
        # trims a previously-written LPA within Limit=6 (IOFlowKvGen does
        # not issue real TRIM commands, and its allocator's address-reuse
        # is reserve-gated and never activates at this scale), so the
        # device's free-block pool is a hard, one-way budget for this
        # workload's entire live footprint. At occ=50 that budget is exceeded
        # at the stock 7% overprovisioning (confirmed: a quiescent-deadlock
        # ERROR after 8796/9360 requests) and is NOT exceeded, with every
        # other setting identical, once Overprovisioning_Ratio is raised to
        # 0.40 (confirmed: 9360/9360). occ=0 and occ=5 precondition little
        # enough that they were never affected and keep the stock 7% -- this
        # is strictly a physical-capacity correction, not a change to what
        # occupancy, preconditioning, CMT-sharing or mapping behaviour any
        # case exercises.
        OVERPROVISIONING_FOR_OCCUPANCY = {50: 0.40}
        # This fixture's KvGen trace (conversation_trace.jsonl at Limit=6)
        # expands to 9360 serviced requests regardless of occupancy -- confirmed
        # by running this exact fixture against the unmodified Phase 4 binary
        # (c9407bfe...), which took 121s wall-clock for the identical 9360/9360
        # run. The default run_kvgen timeout of 120s is therefore marginal
        # against the fixture's own cost, not against anything this stage
        # changed; raised here rather than lowering the request count, since a
        # smaller trace would weaken the occupancy-propagation check itself.
        for occ in (0, 5, 50):
            res = run_kvgen(binary, root, f"kvgen-occ-{occ}", occupancy=occ,
                             overprovisioning=OVERPROVISIONING_FOR_OCCUPANCY.get(occ), timeout=240)
            if not r.check(res["rc"] == 0 and res["summary"] is not None,
                            f"KvGen {occ}%: the run completes cleanly",
                            f"rc={res['rc']} err={res['error'][:160]}"):
                continue
            s = res["summary"]
            want = expected_target(s["capacity"], occ)
            r.check(s["percent"] == occ,
                    f"KvGen {occ}%: the simulator reports the CONFIGURED percentage, not 0% "
                    "regardless of configuration (the exact A4STAT-01 symptom)",
                    f"reported {s['percent']}%")
            r.check(s["target"] == want and s["selected"] == want and s["mapped"] == want,
                    f"KvGen {occ}%: target/selected/mapped all equal {want} "
                    "(capacity x percent, half-up) -- not silently zero",
                    f"capacity {s['capacity']} want {want} "
                    f"target {s['target']} selected {s['selected']} mapped {s['mapped']}")

        # ---- A valid high-occupancy configuration ------------------------------
        # 0.40 (the previous value) is insufficient at 90% occupancy --
        # preconditioning 90% rather than 50% of the same usable capacity
        # leaves materially less absolute free-block headroom for this
        # workload's own live footprint even at the same overprovisioning
        # ratio. 0.6 is independently confirmed (not merely scaled up from
        # the 50% figure) to complete 9360/9360.
        ROOMY_OP = 0.6
        high_res = run_kvgen(binary, root, "kvgen-occ-90-roomy", occupancy=90,
                             overprovisioning=ROOMY_OP, timeout=240)
        if r.check(high_res["rc"] == 0 and high_res["summary"] is not None,
                   "KvGen 90% at roomier overprovisioning: a valid high-occupancy "
                   "configuration completes cleanly",
                   f"rc={high_res['rc']} err={high_res['error'][:200]}"):
            s = high_res["summary"]
            want = expected_target(s["capacity"], 90)
            r.check(s["percent"] == 90 and s["target"] == want and s["selected"] == want and s["mapped"] == want,
                    f"KvGen 90%: target/selected/mapped all equal {want} -- a genuinely high "
                    "occupancy is realized exactly, not clamped down",
                    f"want {want} got {s['target']}/{s['selected']}/{s['mapped']}")

        # ---- A4STAT-01: MoE occupancy propagation ------------------------------
        moe_res = run_moe(binary, root, "moe-occ-5", occupancy=5)
        if r.check(moe_res["rc"] == 0 and moe_res["summary"] is not None,
                   "MoE 5%: the run completes cleanly",
                   f"rc={moe_res['rc']} err={moe_res['error'][:160]}"):
            s = moe_res["summary"]
            want = expected_target(s["capacity"], 5)
            r.check(s["percent"] == 5,
                    "MoE 5%: the simulator reports the CONFIGURED percentage, not 0% "
                    "regardless of configuration (the exact A4STAT-01 symptom)",
                    f"reported {s['percent']}%")
            r.check(s["target"] == want and s["selected"] == want and s["mapped"] == want,
                    f"MoE 5%: target/selected/mapped all equal {want} -- not silently zero",
                    f"capacity {s['capacity']} want {want} target {s['target']}")

        # ---- A4STAT-02: the zero-rate CMT NaN/hang guard -----------------------
        # Ideal_Mapping_Table=false (so Step 4's CMT-sizing code actually runs)
        # and CMT_Sharing_Mode=SHARED (the base config's own default) with a
        # KvGen flow, whose GetStatistics never sets Average_inter_arrival_
        # time_nano_sec or Average_request_size_sector. Pre-fix this HUNG past
        # any reasonable timeout (measured directly: 120s, still running) rather
        # than merely computing a wrong number -- casting a non-finite double to
        # unsigned int is undefined behaviour, and this build's UB manifested as
        # an unbounded warm-up loop, not a clean crash.
        # This case's own genuine cost, measured in isolation, is ~155s --
        # already marginal against the previous 150s budget before the
        # unrelated occ=50/90 correction above made the whole suite's
        # cumulative runtime longer and more exposed to it. Raised to 240s
        # (matching the
        # budget every other slow case in this file already uses) rather than
        # left timing out on a pass that completes fine given enough wall-clock.
        nan_res = run_kvgen(binary, root, "kvgen-nan-guard", occupancy=10,
                             ideal_mapping=False, cmt_capacity=4096, timeout=240)
        r.check(nan_res["rc"] == 0,
                "zero-rate CMT guard: a non-ideal-mapping, SHARED-CMT KvGen device "
                "completes (previously hung indefinitely)",
                f"rc={nan_res['rc']}")
        if nan_res["summary"] is not None:
            s = nan_res["summary"]
            want = expected_target(s["capacity"], 10)
            r.check(s["target"] == want and s["selected"] == want and s["mapped"] == want,
                    "zero-rate CMT guard: preconditioning itself is unaffected by the "
                    "CMT-sizing fallback -- occupancy is still exactly as requested",
                    f"want {want} got {s['target']}/{s['selected']}/{s['mapped']}")
        r.check("nan" not in nan_res["out"].lower() and "-nan" not in nan_res["out"].lower(),
                "zero-rate CMT guard: no NaN artifact anywhere in the run's output",
                nan_res["out"][-300:])

        # ---- P5-9: negative and out-of-range occupancy are refused explicitly --
        d = root / "p5-9-negative"
        d.mkdir(parents=True, exist_ok=True)
        (d / "ssdconfig.xml").write_text(small_kvgen_config())
        wl = KV.kvgen_xml(limit=6).replace(
            "<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>",
            "<Initial_Occupancy_Percentage>-5</Initial_Occupancy_Percentage>")
        (d / "workload.xml").write_text(wl)
        rc, out = _run_mqsim(binary, d, timeout=30, label="p5-9-negative")
        r.check(rc != 0 and "ERROR" in out and "-5" in out,
                "P5-9: a negative Initial_Occupancy_Percentage (\"-5\") is refused "
                "explicitly, naming the actual value written -- not silently wrapped "
                "into a huge unsigned number",
                f"rc={rc} out_tail={out[-300:]}")

        d = root / "p5-9-over100"
        d.mkdir(parents=True, exist_ok=True)
        (d / "ssdconfig.xml").write_text(small_kvgen_config())
        wl = KV.kvgen_xml(limit=6).replace(
            "<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>",
            "<Initial_Occupancy_Percentage>150</Initial_Occupancy_Percentage>")
        (d / "workload.xml").write_text(wl)
        rc, out = _run_mqsim(binary, d, timeout=30, label="p5-9-over100")
        r.check(rc != 0 and "ERROR" in out and "150" in out,
                "P5-9: an Initial_Occupancy_Percentage over 100 (\"150\") is refused "
                "explicitly, naming the actual value",
                f"rc={rc} out_tail={out[-300:]}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 78)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"         {detail}")
    print("=" * 78)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: PASS" if not r.failed else "RESULT: FAIL")
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
