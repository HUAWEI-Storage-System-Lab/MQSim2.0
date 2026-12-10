#!/usr/bin/env python3
"""Static wear levelling must not create a second erase for a block already erasing.

N-44.  `runStaticWearleveling` called
`block_manager->GCWLStarted(wl_candidate_block_id)` -- a bare
`flash_block_ID_type` -- where `GCWLStarted(const PhysicalPageAddress&)` was
declared.  `PhysicalPageAddress`'s constructor has all default parameters and is
not `explicit`, so the integer converted silently into an address whose CHANNEL
id was the block id and whose block id was zero.  The ongoing-GC/WL mark landed
on the wrong block of the wrong plane; the real candidate stayed unmarked;
`isSafeGcWlCandidate` therefore let the same block be selected again while its
first erase was still in flight.  Two erase transactions existed for one block,
`std::set` de-duplicated the bookkeeping to a single entry, the first completion
removed it, and the second called `erase(find(...))` where `find()` returned
`end()`.  `erase(end())` is undefined: it walked the tree sentinel and faulted at
address 0x1.

Measured on the fixture below, immediately before the crash:

    staticWL candidate on plane 1, block 0
    GCWLStarted received  plane 0, block 0        <- wrong plane
    erase block=0 present=1 setsize=2             <- first completion
    erase block=0 present=0 setsize=1             <- second, find()==end() -> SIGSEGV

WHAT THIS TEST OBSERVES.  The bookkeeping itself is internal -- the result
document reports no per-plane erase set -- so the oracle is the behaviour that
bookkeeping controls: the run either survives the double completion or it does
not.  Pre-fix the fixture dies with SIGSEGV; post-fix it runs to completion.
The per-block insert/erase symmetry was proven separately with a throwaway
instrumented build and is recorded in
docs/stabilization/maintainer-review/stage6b14_n44_gc_wl.md.

STATIC WEAR LEVELLING IS DELIBERATELY LEFT ENABLED.  N-46 -- the
`Static_Wearleveling_Enabled` knob being parsed but never propagated by the
builder -- means it cannot currently be switched off anyway, but even if it
could, disabling it to make the crash disappear would test nothing.

WHY THIS FIXTURE NO LONGER REACHES STATIC WEAR LEVELLING, since N-53.  It used
to, but only by accident.  `GetMinMaxEraseDifference` returned a difference of
block INDICES rather than of erase counts, and on this fixture's 512-block
planes that number cleared the threshold of 100 on every single check: 91
spurious triggers at a true erase spread of 1, 30 of them from an unsigned wrap.
Two of those reached the migration bookkeeping and one completed, which is the
whole reason the duplicate-erase path was ever entered here.  With the spread
measured in erase counts the fixture's true spread never approaches 100, so
`Total_WL_Executions` is now 0 and this fixture no longer exercises static wear
levelling at all.  The assertion below states that explicitly rather than
letting the claim above quietly become false.

WHERE N-44's COVERAGE LIVES NOW.  `tests/unit/test_static_wl_erase_spread.cpp`
drives the real `runStaticWearleveling` over a plane whose true erase spread
does cross the threshold, and asserts that the ongoing-GC/WL mark lands on the
candidate's own block and on no neighbour -- which is exactly N-44's subject,
now reached deliberately instead of through a broken trigger.
`tests/unit/test_gc_wl_erase_bookkeeping.cpp` separately pins `GCWLStarted`
marking only the address it is given.  Everything this file asserted before is
kept unchanged: the reproducer must still run to completion, and the
completion-side erase invariant must still never fire, on every cell.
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
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
FIXTURES = HERE / "fixtures"
BASE_CFG = FIXTURES / "gc_pressure.ssdconfig.xml"
BASE_WL = FIXTURES / "gc_pressure.workload.xml"

GEO = {"Flash_Channel_Count": 1, "Chip_No_Per_Channel": 1,
       "Die_No_Per_Chip": 1, "Plane_No_Per_Die": 2,
       "Block_No_Per_Plane": 512}
REQUESTS = 8000
SEED = 1


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def run(binary: Path, root: Path, name: str, *, occupancy: int, fdp: str = "false",
        one_shot: str | None = None, timeout: int = 1800) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)

    cfg = BASE_CFG.read_text()
    # STATIC WEAR LEVELLING IS RE-ENABLED HERE, DELIBERATELY.  The shared
    # gc_pressure template now disables it while the N-64 convergence problem is
    # open (see n64_static_wl_victim_eligibility.md and the temporary-isolation
    # note), but this reproducer's whole subject is the static-WL erase path, and
    # the assertion below -- that the fixture performs NO migration because its
    # true erase spread never approaches the threshold -- only detects a trigger
    # regression while the feature is switched ON.  Taking the template's default
    # would leave that check passing for the wrong reason.
    cfg = re.sub(r"<Static_Wearleveling_Enabled>\w+</Static_Wearleveling_Enabled>",
                 "<Static_Wearleveling_Enabled>true</Static_Wearleveling_Enabled>", cfg)
    for tag, value in GEO.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    cfg = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>",
                 f"<NVMeFDPEnabled>{fdp}</NVMeFDPEnabled>", cfg)
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 f"<Enabled_Preconditioning>{'true' if occupancy > 0 else 'false'}"
                 f"</Enabled_Preconditioning>", cfg)
    if one_shot is not None:
        cfg = re.sub(r"<One_Shot_Programming_Enabled>\w+</One_Shot_Programming_Enabled>",
                     f"<One_Shot_Programming_Enabled>{one_shot}"
                     f"</One_Shot_Programming_Enabled>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)

    wl = BASE_WL.read_text()
    wl = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>", wl)
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{REQUESTS}</Total_Requests_To_Generate>", wl)
    wl = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{SEED}</Seed>", wl)
    for tag, n in (("Channel_IDs", GEO["Flash_Channel_Count"]),
                   ("Chip_IDs", GEO["Chip_No_Per_Channel"]),
                   ("Die_IDs", GEO["Die_No_Per_Chip"]),
                   ("Plane_IDs", GEO["Plane_No_Per_Die"])):
        wl = re.sub(rf"<{tag}>[^<]*</{tag}>",
                    f"<{tag}>" + ",".join(str(i) for i in range(n)) + f"</{tag}>", wl)
    (d / "workload.xml").write_text(wl)

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "wl_executions": -1}
    # Total_WL_Executions counts completed static wear-levelling migrations.  It
    # is read so the docstring's claim about whether this fixture reaches static
    # WL is an assertion rather than a comment -- see the N-53 note above.
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    m = re.search(r'Total_WL_Executions="(\d+)"', xml)
    return {"rc": rc, "out": out, "wl_executions": int(m.group(1)) if m else -1}


def crashed(r: dict) -> bool:
    return r["rc"] in (-11, 139, -6, 134)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-n44-"))
    try:
        # ---- the exact N-44 reproducer ---------------------------------------
        repro = run(binary, root, "n44", occupancy=30, fdp="false")
        r.check(not crashed(repro),
                "the N-44 reproducer (30% occupancy, FDP off) does not crash -- a second "
                "erase is no longer created for a block whose erase is in flight, so no "
                "completion reaches erase(end())",
                f"rc={repro['rc']}")
        r.check(repro["rc"] == 0,
                "the N-44 reproducer runs to completion, so nothing downstream of the "
                "former failure point is broken either",
                f"rc={repro['rc']}  {repro['out'][-200:]}")

        # The completion-side invariant must not be what saved the run: it is
        # defence in depth and firing it would mean the two guards above failed.
        r.check("no erase was recorded as being in flight" not in repro["out"],
                "the completion-side bookkeeping invariant did NOT fire -- the repair "
                "prevents the duplicate rather than catching it at completion",
                repro["out"][-240:])

        # N-53.  Stated rather than assumed: this fixture's true erase spread is
        # far below the threshold, so no static wear levelling should occur here.
        # Before N-53 the trigger fired on a block-index difference and one
        # migration completed, which is the only reason this fixture ever reached
        # the duplicate-erase path.  The deliberate coverage now lives in
        # tests/unit/test_static_wl_erase_spread.cpp; if this ever goes non-zero
        # again, the trigger has regressed, not improved.
        r.check(repro["wl_executions"] == 0,
                "the reproducer performs NO static wear-levelling migration -- its true "
                "erase spread never approaches the threshold, so a non-zero count would "
                "mean the trigger is firing on something other than erase-count spread",
                f"Total_WL_Executions={repro['wl_executions']}")

        # ---- occupancy and FDP matrix ----------------------------------------
        for occupancy in (0, 10, 30, 60):
            for fdp in ("false", "true"):
                res = run(binary, root, f"o{occupancy}_{fdp}", occupancy=occupancy, fdp=fdp)
                r.check(not crashed(res),
                        f"{occupancy}% occupancy, FDP {fdp}: no crash in the GC/WL erase path",
                        f"rc={res['rc']}  {res['out'][-160:]}")
                r.check("no erase was recorded as being in flight" not in res["out"],
                        f"{occupancy}% occupancy, FDP {fdp}: erase bookkeeping invariant holds",
                        res["out"][-200:])

        # ---- one-shot is irrelevant to N-44, and must stay that way ----------
        for one_shot in ("true", "false"):
            res = run(binary, root, f"os{one_shot}", occupancy=30, fdp="false", one_shot=one_shot)
            r.check(not crashed(res),
                    f"one-shot programming {one_shot}: no crash -- N-44 was proven "
                    f"independent of one-shot behaviour and the repair keeps it so",
                    f"rc={res['rc']}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 78)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    print("=" * 78)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
