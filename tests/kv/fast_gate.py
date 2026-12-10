#!/usr/bin/env python3
"""Fast frozen-characterization gate for KV and MoE.

WHY THIS EXISTS.  The full KV suite (tests/kv/run_tests.py) is ~75 minutes,
because kvgen_reuse and kvgen_tier are each ~30 minutes of device simulation.
Running it after every device-side change during Stage 5G's feature-by-feature
integration costs more than it buys: the overwhelming majority of those changes
either move nothing at all or move everything, and both outcomes are visible in
the two PRIMARY characterization runs within ninety seconds.

This gate runs exactly those:

    IOFlowKVSession  - the ENTIRE frozen kvsession baseline, including the
                       per-request LBA digest, the layer issue/completion digest
                       and the per-session TTFTs, all come from this one run
    IOFlowKvGen      - the PRIMARY configuration (Limit=6, width 4)
    IOFlowMoe        - the primary MoE fixture

and asserts the fields of the frozen baselines that those runs produce, byte for
byte.  It is a SENTINEL, not a replacement: see the escalation rule below.

WHAT IT DOES NOT COVER, and must not be claimed to.  The kvgen baseline also
carries fields produced by other runs - `batch_width` (from kvgen_batch1) and
`gpu_scheduler` (from kvgen_sched) - and the suite additionally exercises
kvgen_reuse, kvgen_split, kvgen_tier, kvgen_again and the five drain fixtures.
None of those run here.  A change that only affects restore reads, the GPU tier,
the scheduler, batch width or the end-of-workload drain can pass this gate and
still be wrong.

ESCALATION.  Run the full suite (tests/kv/run_tests.py, tests/moe/run_tests.py)
when any of these holds:

  * this gate reports a difference - then the full suite says how far it reaches;
  * the change directly touches behaviour unique to an excluded case, e.g. the
    GPU scheduler, the KV tier, transfer splitting, batch admission, or the
    submit/drain path;
  * a focused feature regression shows anything unexplained;
  * and unconditionally, once, as the FULL STAGE GATE after the last production
    change of the stage.

  tests/kv/fast_gate.py --binary ./MQSim
"""
from __future__ import annotations

import argparse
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


def load(name: str, path: Path):
    """Load a harness by PATH. Both suites are called run_tests.py, so importing
    by name picks whichever directory happens to be first on sys.path."""
    import importlib.util
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def field(text, tag):
    m = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", text or "")
    return m.group(1) if m else None


# The shared execution contract (T9d-2).  Loaded here rather than reimplemented:
# this gate must not grow a second way to hash a binary or find a result.
ex = load("execution_record", REPO / "tests" / "common" / "execution_record.py")

ARGV = ["-i", "ssdconfig.xml", "-w", "workload.xml"]


def run(binary: Path, xml: str, parent: Path, name: str, ssdconfig: Path,
        *, required: tuple = ()) -> dict:
    """One PROTECTED invocation.  Every simulator launch in this gate is here.

    This used to store the return code and never read it, so a simulator that
    exited non-zero but left a plausible workload_scenario_1.xml behind -- the
    previous run's, in a reused directory -- was parsed and compared against the
    frozen baseline as though it were this run's output.  The execution contract
    now refuses that: the directory must be free of result documents, the exit
    code must be zero before anything is parsed, the result is read from its
    exact expected path, and every artifact the caller declares is required must
    exist before its contents are used.

    Failures are returned rather than raised so the caller can report WHICH
    stage refused and skip only that case's comparisons.
    """
    t0 = time.monotonic()
    workdir = parent / name
    try:
        workdir = ex.fresh_execution_dir(parent, name)
        record = ex.execute(binary=binary, workdir=workdir,
                            inputs={"ssdconfig.xml": Path(ssdconfig).read_text(),
                                    "workload.xml": xml},
                            argv_tail=ARGV, repo=REPO, required_artifacts=required)
    except ex.ExecutionProblem as problem:
        return {"status": problem.status, "problem": problem.message,
                "xml": None, "stdout": "", "dir": workdir, "record": None,
                "seconds": round(time.monotonic() - t0, 1)}
    # The record is written beside the artifacts while they exist.  This gate
    # deletes its tree on the way out, so the record is verifiable DURING the
    # run and is not claimed to be archived afterwards.
    ex.write_record(record, workdir)
    return {"status": record["status"], "problem": "",
            "xml": record["result_xml"], "stdout": record["stdout"],
            "dir": workdir, "record": record,
            "seconds": round(time.monotonic() - t0, 1)}


def execution_ok(r: dict, case: str, failures: list) -> bool:
    """Did the simulator actually run and produce this invocation's artifacts?

    Counted as a check in its own right, so the gate reports execution validity
    rather than inferring it from a result document being readable.
    """
    if r["status"] in ex.RAN_SUCCESSFULLY and r["xml"] is not None:
        return True
    failures.append(f"{case}: execution not verified [{r['status']}] {r['problem']}")
    return False


def verify_inputs(kv, case: str, expected: dict, observed: dict, failures: list) -> int:
    """T9d-1: check WHICH bytes went in, before any result is believed.

    Reported per category, so a failure names the input that moved rather than
    only reporting that the run no longer matches.  Returns the number of checks
    made so the gate's count stays honest.
    """
    labels = {"ssdconfig_sha256": "SSD configuration content",
              "trace_sha256": "input trace content",
              "workload_identity_sha256": "workload identity",
              "physical_digest": "PhysicalConfigDigest"}
    made = 0
    for field_name, label in labels.items():
        if field_name not in expected:
            continue
        made += 1
        want, have = expected[field_name], observed.get(field_name)
        if have is None:
            failures.append(f"{case}.{field_name}: {label} unavailable from the run")
        elif str(want) != str(have):
            failures.append(f"{case}.{field_name}: {label} mismatch - "
                            f"baseline {want!r}, observed {have!r}")
    return made


def main() -> int:
    ap = argparse.ArgumentParser(description="fast frozen-characterization sentinel")
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    ap.add_argument("--skip-moe", action="store_true")
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    if not binary.is_file():
        print(f"error: no such binary: {binary}", file=sys.stderr)
        return 2

    kv = load("kv_rt", HERE / "run_tests.py")
    failures, checks = [], 0
    root = Path(tempfile.mkdtemp(prefix="mqsim-fastgate-"))
    print("=" * 74)
    print(f"binary  : {binary}")
    print(f"SHA-256 : {hashlib.sha256(binary.read_bytes()).hexdigest()}")
    print("=" * 74)
    try:
        # ---- 1. IOFlowKVSession: the whole frozen baseline is one run --------
        base = json.loads((HERE / "baselines" / "kvsession.json").read_text())
        kvsession_xml = kv.kvsession_xml()
        r = run(binary, kvsession_xml, root, "kvsession", kv.SSDCONFIG,
                required=("kvsession.requests.csv", "kvsession.layers.csv",
                          "kvsession.sessions.csv"))
        print(f"  [run] kvsession: {r['seconds']}s")
        checks += 1
        if execution_ok(r, "kvsession", failures):
            checks += verify_inputs(kv, "kvsession", base.get("inputs", {}), {
                "ssdconfig_sha256": kv.file_sha256(kv.SSDCONFIG),
                "workload_identity_sha256": kv.workload_identity(kvsession_xml),
                "physical_digest": kv.physical_digest(r["xml"]),
            }, failures)
            gen, serv = kv.summary_line(r["stdout"]) or (-1, -2)
            d = r["dir"]
            reqs = kv.read_csv(d / "kvsession.requests.csv")
            lays = kv.read_csv(d / "kvsession.layers.csv")
            sess = kv.read_csv(d / "kvsession.sessions.csv")
            # The same derivations run_tests.py records, so the digests are
            # comparable field-for-field rather than merely "a hash of something".
            got = {
                "generated": gen, "serviced": serv, "requests": len(reqs),
                "request_lbas_sha256": kv.sha("\n".join(
                    f"{q['logical_session_id']},{q['layer_id']},{q['request_id']},"
                    f"{q['lba']},{q['size_bytes']}" for q in reqs)),
                "layer_sequence_sha256": kv.sha("\n".join(
                    f"{x['logical_session_id']},{x['layer_id']},{x['layer_issue_time_ns']},"
                    f"{x['first_completion_ns']},{x['last_completion_ns']}" for x in lays)),
                "sessions": [{k: s[k] for k in ("logical_session_id", "prefix_base_lba",
                                                "arrival_time_ns", "ttft_ns")} for s in sess],
            }
            for k in ("generated", "serviced", "requests",
                      "request_lbas_sha256", "layer_sequence_sha256", "sessions"):
                checks += 1
                if base[k] != got[k]:
                    failures.append(f"kvsession.{k}: baseline {base[k]!r}, observed {got[k]!r}")
            checks += 1
            if str(base["requests"]) != str(field(r["xml"], "Request_Count")):
                failures.append("kvsession.Request_Count: baseline "
                                f"{base['requests']!r}, observed {field(r['xml'], 'Request_Count')!r}")

        # ---- 2. IOFlowKvGen: the PRIMARY configuration ----------------------
        base = json.loads((HERE / "baselines" / "kvgen.json").read_text())
        kvgen_xml = kv.kvgen_xml(limit=6, max_io=1024)
        r = run(binary, kvgen_xml, root, "kvgen", kv.SSDCONFIG)
        print(f"  [run] kvgen (primary): {r['seconds']}s")
        checks += 1
        if execution_ok(r, "kvgen", failures):
            gen, serv = kv.summary_line(r["stdout"]) or (-1, -2)
            checks += verify_inputs(kv, "kvgen", base.get("inputs", {}), {
                "ssdconfig_sha256": kv.file_sha256(kv.SSDCONFIG),
                "workload_identity_sha256": kv.workload_identity(kvgen_xml),
                "physical_digest": kv.physical_digest(r["xml"]),
            }, failures)
            primary = ["request_count", "read_request_count", "write_request_count",
                       "bytes_transferred", "ops_generated", "ops_submitted",
                       "ops_completed", "ops_pending_at_end", "trim_requested",
                       "block_refs", "blocks_written",
                       "complete_write_first_per_block", "result_xml_sha256",
                       # The trace's CONTENT identity.  The result-document hash no
                       # longer sees the trace's absolute path, so this is what makes a
                       # different logical workload fail the gate -- including an edited
                       # trace whose numbers happened not to move.
                       "trace_sha256"]
            tag = {"request_count": "Request_Count", "read_request_count": "Read_Request_Count",
                   "write_request_count": "Write_Request_Count",
                   "bytes_transferred": "Bytes_Transferred",
                   "ops_generated": "Ops_Generated", "ops_submitted": "Ops_Submitted",
                   "ops_completed": "Ops_Completed",
                   "ops_pending_at_end": "Ops_Pending_At_End",
                   "trim_requested": "Trim_Requested", "block_refs": "Block_Refs",
                   "blocks_written": "Blocks_Written",
                   "complete_write_first_per_block": "CompleteWrite_FirstPerBlock"}
            for k in primary:
                checks += 1
                want = base.get(k)
                if k == "result_xml_sha256":
                    # Path-independent by contract: see kv.normalize_result_xml.
                    have = kv.sha(kv.normalize_result_xml(r["xml"]))
                elif k == "trace_sha256":
                    have = kv.file_sha256(kv.TRACE)
                else:
                    have = field(r["xml"], tag[k])
                if str(want) != str(have):
                    failures.append(f"kvgen.{k}: baseline {want!r}, observed {have!r}")
            for name, want, have in (("kvgen.generated", base["generated"], gen),
                                     ("kvgen.serviced", base["serviced"], serv)):
                checks += 1
                if str(want) != str(have):
                    failures.append(f"{name}: baseline {want!r}, observed {have!r}")

        # ---- 3. IOFlowMoe: the primary fixture ------------------------------
        if not args.skip_moe:
            moe = load("moe_rt", REPO / "tests" / "moe" / "run_tests.py")
            mall = json.loads((REPO / "tests" / "moe" / "baselines" / "moe.json").read_text())
            mbase = mall["tiny"]
            moe_xml = moe.moe_xml(trace=moe.TRACES / "moe_tiny.jsonl")
            r = run(binary, moe_xml, root, "moe_tiny", moe.SSDCONFIG)
            print(f"  [run] moe (primary): {r['seconds']}s")
            checks += 1
            if execution_ok(r, "moe", failures):
                # The MoE baseline binds each case to its own trace, so the
                # expectation is looked up by case rather than assumed shared.
                minputs = mall.get("inputs", {})
                trace_name = minputs.get("case_trace", {}).get("tiny")
                checks += verify_inputs(kv, "moe.tiny", {
                    "ssdconfig_sha256": minputs.get("ssdconfig_sha256"),
                    "trace_sha256": minputs.get("trace_sha256", {}).get(trace_name),
                    "workload_identity_sha256":
                        minputs.get("workload_identity_sha256", {}).get("tiny"),
                    "physical_digest": minputs.get("physical_digest"),
                }, {
                    "ssdconfig_sha256": kv.file_sha256(moe.SSDCONFIG),
                    "trace_sha256": kv.file_sha256(moe.TRACES / trace_name),
                    "workload_identity_sha256": kv.workload_identity(moe_xml),
                    "physical_digest": kv.physical_digest(r["xml"]),
                }, failures)
                for k, want in sorted(mbase.items()):
                    checks += 1
                    have = field(r["xml"], k)
                    if str(want) != str(have):
                        failures.append(f"moe.tiny.{k}: baseline {want!r}, observed {have!r}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 74)
    if failures:
        for f in failures:
            print(f"  FAIL   {f}")
        print(f"  {checks} checks, {len(failures)} FAILED")
        print("  -> a frozen characterization moved. ESCALATE: run the full")
        print("     tests/kv/run_tests.py and tests/moe/run_tests.py before deciding.")
        return 1
    print(f"  PASS   {checks} frozen-characterization checks, all byte-identical")
    print("  NOTE   sentinel only: kvgen_reuse / kvgen_split / kvgen_tier /")
    print("         kvgen_batch1 / kvgen_sched / the drain fixtures did NOT run.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
