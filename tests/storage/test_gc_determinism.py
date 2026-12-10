#!/usr/bin/env python3
"""GC-pressure determinism and no-lost-I/O regression (Stage 5G).

Two device-side defects were fixed in Stage 5G and both are only reachable when
user I/O collides with garbage collection.  The repository's own
ssdconfig.xml + workload-simple.xml never reaches either path - measured: zero
enqueues on the overfull-plane wait list - which is why both survived every
earlier stage.  This fixture does reach them.

  A. NO LOST I/O.  Releasing a GC LPA barrier used to call a handler that
     returns immediately for USERIO and then delete the transaction, leaving a
     dangling pointer in the owning request's list.  Measured before the fix:
     "generated 5005, serviced 4973" - 32 requests lost, and the run died at
     5005 of the 8000/30000 requested.

     The request count matters: at 8000 requests this configuration is
     deterministic even WITHOUT the fix below, so the fixture would have been
     vacuous. 30000 is the depth at which the wait list actually accumulates
     several waiters and the ordering diverges.

  B. DETERMINISM.  The overfull-plane wait list was a std::set keyed by POINTER,
     so re-service order followed heap addresses and varied between runs.
     Measured before the fix: four runs of this configuration produced FOUR
     distinct result-file hashes.

The determinism check is the reason this runs the simulator several times: one
run cannot observe a run-to-run difference.
"""
from __future__ import annotations

import argparse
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
FIX = HERE / "fixtures"
RUNS = int(os.environ.get("MQSIM_GC_DET_RUNS", "3"))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    ap.add_argument("--runs", type=int, default=RUNS)
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    root = Path(tempfile.mkdtemp(prefix="mqsim-gcdet-"))
    hashes, failures = [], []
    try:
        for i in range(a.runs):
            d = root / f"run{i}"
            d.mkdir(parents=True)
            shutil.copy(FIX / "gc_pressure.ssdconfig.xml", d / "ssdconfig.xml")
            shutil.copy(FIX / "gc_pressure.workload.xml", d / "workload.xml")
            # This fixture's own workload.xml declares
            # Total_Requests_To_Generate=30000 (the exact fixed-request-count
            # target this test's own correctness check below already
            # hardcodes as `want`) -- passed through as completion_target so
            # a live viewer sees a real percentage of this fixed workload's
            # actual total, not an inferred or fabricated one.
            want = 30000
            p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d,
                                 timeout=1800, label=f"{_MqsimPath(__file__).stem}:main",
                                 completion_target=want)
            m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)",
                          p.stdout)
            if p.returncode != 0 or not m:
                failures.append(f"run {i}: exit {p.returncode}, no completion summary")
                continue
            gen, serv = int(m.group(1)), int(m.group(2))
            if gen != want:
                failures.append(f"run {i}: generated {gen}, expected the full {want} - the "
                                "workload stopped early, which is how lost I/O presents")
            if gen != serv:
                failures.append(f"run {i}: generated {gen} but serviced {serv} - "
                                f"{gen - serv} host requests were lost at a GC barrier")
            res = d / "workload_scenario_1.xml"
            hashes.append(hashlib.sha256(res.read_bytes()).hexdigest() if res.exists() else None)
            print(f"  run {i}: generated {gen}, serviced {serv}, "
                  f"result {hashes[-1][:16] if hashes[-1] else 'ABSENT'}")
        if len(set(hashes)) > 1:
            failures.append(f"{len(set(hashes))} distinct result hashes across {a.runs} runs - "
                            "the simulation is not reproducible")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 70)
    for f in failures:
        print(f"  FAIL   {f}")
    if failures:
        print("RESULT: FAIL")
        return 1
    print(f"  PASS   {a.runs} runs, all {hashes[0][:16]}, 30000/30000 serviced every time")
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
