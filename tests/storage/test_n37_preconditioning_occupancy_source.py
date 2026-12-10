#!/usr/bin/env python3
"""N-37: initial occupancy is a property of the device, not of the workload.

The locked Stage 6B.3 rule is that `Initial_Occupancy_Percentage = X` means X% of
the device's usable logical address space is populated before the workload runs --
independent of the workload's access pattern, its working set, and whether it will
ever touch a preconditioned LPA.

`FTL::PerformPrecondition` obeyed that rule for synthetic flows and broke it for
trace flows.  A trace seeded the selection from its OWN accessed LPAs -- the
addresses it both reads and writes first, then the rest of its reads, then its
writes -- and only then topped the set up to the target with a cursor walk.  The
COUNT was therefore always right, which is why the contract oracle never caught
it; the COMPOSITION was a function of the trace's access locality.  The same trace
consequently produced one initial state on a standalone SSD and a different one in
an enclosure, whose `DPUDevice::PerformPreconditioning` already selects uniformly
over the aggregate namespace.

The repair routes both standalone paths through one helper,
`FTL::selectPreconditioningLpasUniformly`, so the rule has a single
implementation.  The trace histogram that drives the Step 4 CMT warm-up and the
Step 1-3 distribution classification is unchanged and still read from the trace:
those are properties of the workload and legitimately depend on it.

WHAT THIS TEST PINS -- the invariant, not the symptom:
  A  0% populates nothing, for a trace and for a synthetic flow alike;
  B  a small nonzero occupancy populates exactly the half-up target;
  C  a percentage that does not divide the capacity still rounds half-up, with no
     silent undershoot;
  D  at one capacity and one occupancy, a trace and a synthetic flow select the
     IDENTICAL set -- the N-37 invariant, and the one that used to fail;
  E  occupancy does not move with Working_Set_Percentage;
  F  the same seed selects the same set twice.

The selected-set digest, not the count, is the witness: the count was already
correct before the repair.
"""
from __future__ import annotations

import argparse
import os
import shutil
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import test_preconditioning_contract as H  # noqa: E402

P = 32  # sectors per page on the oracle's geometry


def narrow_trace(distinct_lpas: int = 5, requests: int = 40) -> str:
    """A trace that touches only a handful of distinct LPAs.

    Far fewer than any meaningful occupancy target, so a selection seeded from the
    trace's own addresses is maximally different from a uniform one.
    """
    rows, t = [], 0
    for i in range(requests):
        t += 100
        rows.append(f"{t} 0 {(i % distinct_lpas) * P} {P} {i % 2}")
    return "\n".join(rows) + "\n"


class Result:
    def __init__(self) -> None:
        self.passed: list[tuple[str, str]] = []
        self.failed: list[tuple[str, str]] = []

    def check(self, ok: bool, what: str, detail: str = "") -> bool:
        (self.passed if ok else self.failed).append((what, detail))
        return ok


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
    root = Path(tempfile.mkdtemp(prefix="n37-"))
    try:
        def cell(name, *, occupancy, working_set=50, seed=1, trace=None):
            return H.run(binary, root, name, occupancy=occupancy,
                         working_set=working_set, seed=seed, trace=trace)

        # ---- A: zero occupancy populates nothing -------------------------------
        for label, tr in (("trace", narrow_trace()), ("synthetic", None)):
            z = cell(f"a-zero-{label}", occupancy=0, trace=tr)
            if r.check(z["rc"] == 0 and z["summary"] is not None,
                       f"A ({label}): a 0% device starts cleanly",
                       f"rc={z['rc']} {z['error'][:140]}"):
                s = z["summary"]
                r.check(s["target"] == 0 and s["selected"] == 0 and s["mapped"] == 0,
                        f"A ({label}): 0% populates no logical page",
                        f"target {s['target']} selected {s['selected']} mapped {s['mapped']}")

        # ---- B: a small nonzero occupancy hits the exact target -----------------
        b = cell("b-small", occupancy=10, trace=narrow_trace())
        if r.check(b["rc"] == 0 and b["summary"] is not None,
                   "B: a 10% trace device starts cleanly",
                   f"rc={b['rc']} {b['error'][:140]}"):
            s = b["summary"]
            want = expected_target(s["capacity"], 10)
            r.check(s["target"] == want and s["selected"] == want and s["mapped"] == want,
                    "B: 10% populates exactly 10% of usable logical capacity",
                    f"capacity {s['capacity']} want {want} target {s['target']} "
                    f"selected {s['selected']} mapped {s['mapped']}")

        # ---- C: rounding is half-up, never a silent undershoot ------------------
        # The percentage is chosen so that half-up and truncation DISAGREE on this
        # geometry -- otherwise the case would pass against either policy and pin
        # nothing.  (capacity * percent) mod 100 >= 50 is what makes them differ.
        c = cell("c-rounding", occupancy=1, trace=narrow_trace())
        if r.check(c["rc"] == 0 and c["summary"] is not None,
                   "C: a 1% trace device starts cleanly",
                   f"rc={c['rc']} {c['error'][:140]}"):
            s = c["summary"]
            half_up = expected_target(s["capacity"], 1)
            truncated = s["capacity"] * 1 // 100
            if r.check(half_up > truncated,
                       "C: the chosen percentage really does distinguish half-up from truncation",
                       f"capacity {s['capacity']} half-up {half_up} truncated {truncated}"):
                r.check(s["target"] == half_up and s["selected"] == half_up,
                        "C: a percentage that does not divide the capacity rounds half-up, "
                        "with no silent undershoot",
                        f"want {half_up} got {s['target']}/{s['selected']}")

        # ---- D: THE N-37 INVARIANT ---------------------------------------------
        # Same device, same occupancy, same seed: a trace flow and a synthetic flow
        # must select the IDENTICAL set.  Before the repair the counts matched and
        # the digests did not.
        d_trace = cell("d-trace", occupancy=40, trace=narrow_trace())
        d_synth = cell("d-synthetic", occupancy=40)
        if r.check(d_trace["summary"] is not None and d_synth["summary"] is not None,
                   "D: both the trace and the synthetic device start cleanly",
                   f"trace rc={d_trace['rc']} synthetic rc={d_synth['rc']}"):
            ts, ss = d_trace["summary"], d_synth["summary"]
            r.check(ts["capacity"] == ss["capacity"],
                    "D: both see the same usable logical capacity",
                    f"{ts['capacity']} vs {ss['capacity']}")
            r.check(ts["target"] == ss["target"] and ts["selected"] == ss["selected"],
                    "D: both populate the same number of logical pages",
                    f"{ts['target']}/{ts['selected']} vs {ss['target']}/{ss['selected']}")
            r.check(ts["digest"] == ss["digest"],
                    "D: and they select the IDENTICAL set -- occupancy does not depend "
                    "on the workload's access pattern",
                    f"trace digest {ts['digest']} vs synthetic digest {ss['digest']}")

        # ---- E: occupancy is not derived from the working set --------------------
        e_small = cell("e-ws10", occupancy=40, working_set=10, trace=narrow_trace())
        e_large = cell("e-ws90", occupancy=40, working_set=90, trace=narrow_trace())
        if r.check(e_small["summary"] is not None and e_large["summary"] is not None,
                   "E: both working-set sizes start cleanly",
                   f"rc={e_small['rc']} / {e_large['rc']}"):
            a, b2 = e_small["summary"], e_large["summary"]
            r.check(a["selected"] == b2["selected"] and a["digest"] == b2["digest"],
                    "E: a 10% and a 90% working set give the same initial state",
                    f"{a['selected']}/{a['digest']} vs {b2['selected']}/{b2['digest']}")

        # ---- F: deterministic for a fixed seed ----------------------------------
        f1 = cell("f-rep1", occupancy=40, seed=7, trace=narrow_trace())
        f2 = cell("f-rep2", occupancy=40, seed=7, trace=narrow_trace())
        if r.check(f1["summary"] is not None and f2["summary"] is not None,
                   "F: both repeats start cleanly", f"rc={f1['rc']} / {f2['rc']}"):
            r.check(f1["summary"]["digest"] == f2["summary"]["digest"],
                    "F: the same seed selects the same set",
                    f"{f1['summary']['digest']} vs {f2['summary']['digest']}")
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
