#!/usr/bin/env python3
"""N-48: flash command suspension must be reachable, balanced, and never stale.

WHAT WENT WRONG.  Three things, and the first hid the other two.

  1. Six `switch` cases in the two schedulers fell through into a `return false`
     instead of reaching the suspension request they had just decided to make --
     three in `TSUOutOfOrder`, three in `TSUPriorityOutOfOrder`.  Command
     suspension was therefore configured, documented and effectively dead: every
     fixture below reports ZERO suspensions on the pre-N-48 tree, whatever the
     configuration says.

  2. With the fallthroughs fixed, the chip's active-die bookkeeping was wrong.
     `PrepareSuspend` zeroed `No_of_active_dies` rather than decrementing it, so
     a multi-die chip lost the count of every die still executing, and its
     partner restored nothing.  The caller also skipped that bookkeeping unless
     the command was still queued for transfer, which it never is once it has
     started executing -- exactly when suspension is wanted.

  3. `sendResumeCommandToChip` resumed every die of the chip rather than the ones
     actually suspended, and a garbage-collection completion re-entering the
     scheduler could ask to suspend a command that had already retired, because
     `finishCommandExecution` clears the die's command and finish event before it
     broadcasts the die as ready.  The stale request reached `FlashChip::Suspend`
     with a null finish event.

WHAT THIS HARNESS ASSERTS.  That the feature is reachable at all -- suspension
counts must be non-zero where the configuration allows it, which alone fails on
the pre-N-48 tree -- and that once reachable it is well behaved: every request
serviced, no crash, and neither of the two invariants that guard the bookkeeping
ever firing.  Those invariants are the observable proxy for balance: an
unmatched resume, or a resume of a die that was not suspended, drives
`No_of_active_dies` off and the unsigned decrement guard reports it; a stale
suspension reaching the chip trips the live-command check in `FlashChip::Suspend`.

WHY THIS MATRIX.  The defects differ by scheduler and by die count -- the
zeroing bug is invisible on a one-die chip, and resuming non-suspended dies is
only observable with more than one -- so both schedulers are crossed with one,
two and four dies, under each suspension mode the device supports.  Cells with
suspension disabled are carried alongside as the control: they must report zero.

WHERE THE GARBAGE-COLLECTION PRESSURE COMES FROM, and why it changed.  An erase
can only be suspended while an erase is running, so these cells need real GC.
The fixture now preconditions the device to 10% before the workload starts.

It did not always.  The base fixture declares an initial occupancy of 85% but
leaves `Enabled_Preconditioning` false, so that figure was never applied and the
device began EMPTY; 8000 requests at a 50% read share write far too little to
drive any plane to the threshold on their own.  What actually pushed a plane over
was a defect: before N-54 every page allocated to serve a read of an unmapped LPA
was placed in channel 0 / chip 0 / die 0 / plane 0 regardless of where the LPA
belonged and -- being mapped by nobody -- could never be invalidated.  Plane 0
accumulated permanently-valid pages (943 against ~190 in its neighbours, measured
on the 2-die cell) until its free pool starved and GC ran.  The suspensions these
cells reported were therefore a by-product of broken physical placement.

With placement corrected that concentration is gone and the artificial pressure
with it, and the multi-die ERASE cells fell to zero GC, zero erases and zero
suspensions: the fixture's premise had expired, not N-48's repair.  Ten per cent
preconditioning restores genuine pressure from ordinary device state -- all
twelve suspension-enabled cells suspend again, with more GC than before (91-130
executions per cell against 4-17), and the result no longer depends on N-54 in
either direction.  85% is not reusable here: preconditioning rejects it as not
fitting this geometry, and says so precisely.

THE HISTORICAL DIFFERENTIAL.  The designated cell is 1 die / ERASE.  Against the
pre-N-48 tree at tag stabilization/pre-n48-2026-09-30 (binary 5db1b9b1...) this
fixture drives 142 GC executions and 142 erases and still reports ZERO
suspensions, so "suspension actually happens" fails for exactly the intended
reason -- the six scheduler switch cases falling through instead of reaching the
request.  The repaired tree reports 455 on that same cell.  Multi-die cells are
not used for that comparison: without suspension the pre-N-48 binary backs its
queues up behind 10 ms erases and takes minutes per cell, which makes the
differential slow rather than clearer.
"""
from __future__ import annotations

import argparse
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
FIXTURES = HERE / "fixtures"
BASE_CFG = FIXTURES / "gc_pressure.ssdconfig.xml"
BASE_WL = FIXTURES / "gc_pressure.workload.xml"

CHANNELS, CHIPS, PLANES = 1, 1, 2
REQUESTS = 8000
# Preconditioning is switched ON and the occupancy lowered to a figure this
# geometry can actually hold.  The base fixture declares 85% but leaves
# Enabled_Preconditioning false, so the device started EMPTY and no plane ever
# approached the garbage-collection threshold on its own -- see the note on
# fixture pressure in the docstring.
OCCUPANCY = 10

# Anything that means the suspension bookkeeping or a stale request went wrong,
# plus the neighbouring guards this feature runs alongside.
FORBIDDEN = (
    ("active-die count is already zero",
     "the chip's active-die count underflowed -- suspend and resume did not balance"),
    ("whose command has already finished",
     "a stale suspension reached the chip after its command had retired"),
    ("suspending a previously suspended flash chip",
     "a die was suspended twice"),
    ("Segmentation fault", "the run crashed"),
    ("Inconsistency in the global mapping table",
     "a page that was never programmed reached the mapping table"),
    ("while that LPA is held by a garbage-collection barrier",
     "a foreground write allocated while GC held that LPA's barrier"),
    ("Inconsistency in the global translation directory",
     "a data block was read as a translation block"),
    ("No FDP placement identifier found",
     "a write reached FDP allocation with no reclaim identity"),
    ("Inconsistency found when moving a page for GC/WL",
     "a GC migration found its page's mapping superseded mid-flight"),
)


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def make_config(dst: Path, policy: str, dies: int, suspension: str):
    s = BASE_CFG.read_text()
    for k, v in (("Flash_Channel_Count", CHANNELS), ("Chip_No_Per_Channel", CHIPS),
                 ("Die_No_Per_Chip", dies), ("Plane_No_Per_Die", PLANES)):
        s = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", s)
    s = re.sub(r"<Transaction_Scheduling_Policy>[A-Z_]*</Transaction_Scheduling_Policy>",
               f"<Transaction_Scheduling_Policy>{policy}</Transaction_Scheduling_Policy>", s)
    s = re.sub(r"<CMD_Suspension_Support>[A-Z_]*</CMD_Suspension_Support>",
               f"<CMD_Suspension_Support>{suspension}</CMD_Suspension_Support>", s)
    s = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
               "<Enabled_Preconditioning>true</Enabled_Preconditioning>", s)
    dst.write_text(s)


def make_workload(dst: Path, dies: int):
    w = BASE_WL.read_text()
    w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{REQUESTS}</Total_Requests_To_Generate>", w)
    w = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
               f"<Initial_Occupancy_Percentage>{OCCUPANCY}</Initial_Occupancy_Percentage>", w)
    for tag, n in (("Channel_IDs", CHANNELS), ("Chip_IDs", CHIPS),
                   ("Die_IDs", dies), ("Plane_IDs", PLANES)):
        w = re.sub(rf"<{tag}>[^<]*</{tag}>",
                   f"<{tag}>" + ",".join(str(i) for i in range(n)) + f"</{tag}>", w)
    dst.write_text(w)


def run(binary: Path, root: Path, name: str, policy: str, dies: int, suspension: str) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    make_config(d / "ssdconfig.xml", policy, dies, suspension)
    make_workload(d / "workload.xml", dies)
    # stdin closed: PRINT_ERROR waits on std::cin.get() before exiting.
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3000, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    out = p.stdout + p.stderr
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    def stat(name_):
        mm = re.search(rf'{name_}="(\d+)"', xml)
        return int(mm.group(1)) if mm else 0
    return {"rc": p.returncode, "out": out,
            "generated": int(m.group(1)) if m else -1,
            "serviced": int(m.group(2)) if m else -1,
            "erase_susp": stat("Issued_Flash_Suspend_Erase_CMD"),
            "program_susp": stat("Issued_Flash_Suspend_Program_CMD")}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    a = ap.parse_args()
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-n48-"))
    feature_cells_with_suspension = 0
    try:
        for policy, pname in (("PRIORITY_OUT_OF_ORDER", "POO"), ("OUT_OF_ORDER", "OOO")):
            for dies in (1, 2, 4):
                for suspension in ("ERASE", "PROGRAM_ERASE", "NONE"):
                    label = f"{pname} / {dies} die{'s' if dies > 1 else ''} / {suspension}"
                    res = run(binary, root, f"{pname}_{dies}d_{suspension}", policy, dies, suspension)
                    r.check(res["rc"] == 0, f"{label}: the run completes", f"rc={res['rc']}")
                    r.check(res["generated"] == REQUESTS and res["serviced"] == REQUESTS,
                            f"{label}: every one of the {REQUESTS} requests is serviced",
                            f"generated {res['generated']}, serviced {res['serviced']}")
                    for needle, why in FORBIDDEN:
                        r.check(needle not in res["out"], f"{label}: {why}", "")
                    total = res["erase_susp"] + res["program_susp"]
                    if suspension == "NONE":
                        r.check(total == 0,
                                f"{label}: no suspension is issued when the device does not support it",
                                f"erase {res['erase_susp']}, program {res['program_susp']}")
                    else:
                        if total > 0:
                            feature_cells_with_suspension += 1
                        r.check(total > 0,
                                f"{label}: suspension actually happens -- the scheduler reaches the "
                                "request instead of falling through",
                                f"erase {res['erase_susp']}, program {res['program_susp']}")
                        if suspension == "ERASE":
                            r.check(res["program_susp"] == 0,
                                    f"{label}: only erases are suspended, as configured",
                                    f"program {res['program_susp']}")

        r.check(feature_cells_with_suspension >= 8,
                "suspension is exercised across the matrix, not in a single lucky cell",
                f"{feature_cells_with_suspension} of 12 suspension-enabled cells suspended")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 74)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    print("=" * 74)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("PASS" if not r.failed else "FAIL"))
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
