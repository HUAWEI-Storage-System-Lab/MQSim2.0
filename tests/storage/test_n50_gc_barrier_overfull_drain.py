#!/usr/bin/env python3
"""N-50: draining writes parked for an overfull plane must honour the GC LPA barrier.

WHAT WENT WRONG.  A write that cannot be placed because its plane has run out of
free pages is parked in `Write_transactions_for_overfull_planes`.  Garbage
collection later erases a block in that plane, and its completion handler calls
`AddressMappingUnitPageLevel::StartServicingWritesForOverfullPlane` to release
the parked writes.

That drain went straight to `translateLpaToPpa`, which allocates a page and
commits the new mapping.  It never asked `isLpaLockedForGc`.  But it runs from a
GC erase completion, and GC may still be migrating pages of ANOTHER block in the
same plane, holding LPA barriers for them.  A parked write to one of those LPAs
was therefore allocated, and its mapping committed, while GC was still reading
that LPA's old page.  When the GC read completed the mapping no longer named the
PPA it had been read from -- reported by `GCAndWLUnitBase` as "Inconsistency
found when moving a page for GC/WL!".  Had that assertion not been there, GC
would have gone on to write the stale copy and repoint the LPA at it, discarding
the newer host write: silent L2P corruption, plus an orphaned page.

Every other foreground write path -- `AssignPpaAndDispatch` and the CMT-arrival
release -- tests the barrier and parks the write behind the LPA instead.

WHY THE ORACLE IS AN ASSERTION IN PRODUCTION.  A barrier bypass that does not
happen to collide with an in-flight GC read leaves no trace in the result
document: the run completes and every reported figure looks ordinary.  Measured
on the accepted tree, this fixture at handle 3 / 8000 requests committed five
such bypasses and still exited 0.  So there is nothing for a harness to read.
The check therefore lives where the violation happens, in
`allocatePageInPlaneForUserWrite`, and this harness asserts that it never fires.

That also means a PRE-FIX BINARY CANNOT FAIL THIS HARNESS -- it has no such
assertion, and by construction the defect is silent.  The differential is
demonstrated instead by building the accepted tree WITH the assertion and
WITHOUT the drain fix, where this fixture aborts on the very first bypass.  That
build is recorded in the stage artifact; do not read a pass here as evidence
about a binary that predates the assertion.

WHY THESE CELLS.  Handle 3 at 8000 requests is the case N-48 first exposed, and
is the cell with the most measured bypasses on the accepted tree.  The depth set
and the handle matrix are there because the bypass count varies with both, and a
single cell would pin only one arm.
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

GEO = {"Flash_Channel_Count": 1, "Chip_No_Per_Channel": 1,
       "Die_No_Per_Chip": 1, "Plane_No_Per_Die": 2}

# Every diagnostic that means this defect, the invariant guarding it, or one of
# the neighbouring guards, has fired.  None may appear in a passing run.
FORBIDDEN = (
    ("while that LPA is held by a garbage-collection barrier",
     "a foreground write reached page allocation while GC held that LPA's barrier"),
    ("Inconsistency found when moving a page for GC/WL",
     "a GC migration found its page's mapping superseded mid-flight"),
    ("Inconsistency in the global mapping table",
     "the GC barrier reached the mapping table with a page that was never programmed"),
    ("Invalid LPA",
     "the invalid-LPA guard in front of the global mapping table fired"),
    ("disagrees with the sum over its blocks",
     "a page was invalidated in the plane record but not in the block that owns it"),
    ("ran out of free pages",
     "the plane exhausted its free pages"),
    ("Illegal operation: Unlocking an LPA",
     "a barrier was removed that had not been set"),
)


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def make_config(dst: Path):
    s = BASE_CFG.read_text()
    for k, v in GEO.items():
        s = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", s)
    dst.write_text(s)


def make_workload(dst: Path, handle: int, requests: int):
    w = BASE_WL.read_text()
    w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", w)
    w = re.sub(r"<FDPPlacementHandle>\d+</FDPPlacementHandle>",
               f"<FDPPlacementHandle>{handle}</FDPPlacementHandle>", w)
    for tag, n in (("Channel_IDs", GEO["Flash_Channel_Count"]),
                   ("Chip_IDs", GEO["Chip_No_Per_Channel"]),
                   ("Die_IDs", GEO["Die_No_Per_Chip"]),
                   ("Plane_IDs", GEO["Plane_No_Per_Die"])):
        w = re.sub(rf"<{tag}>[^<]*</{tag}>",
                   f"<{tag}>" + ",".join(str(i) for i in range(n)) + f"</{tag}>", w)
    dst.write_text(w)


def run(binary: Path, root: Path, name: str, handle: int, requests: int) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    make_config(d / "ssdconfig.xml")
    make_workload(d / "workload.xml", handle, requests)
    # stdin closed: PRINT_ERROR waits on std::cin.get() before exiting, so a run
    # that hits one would hang instead of failing.
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3000, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    out = p.stdout + p.stderr
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    sec = {}
    fm = re.search(r"<([\w.]*\.FTL)\b([^>]*)>", xml)
    if fm:
        sec = dict(re.findall(r'(\w+)="([^"]*)"', fm.group(2)))
    return {"rc": p.returncode, "out": out,
            "generated": int(m.group(1)) if m else -1,
            "serviced": int(m.group(2)) if m else -1,
            "sec": sec}


def movements(sec) -> int:
    ex = int(sec.get("Total_GC_Executions", "0"))
    return 0 if ex == 0 else round(ex * float(sec["Average_Page_Movement_For_GC"]))


def ruh_counts(sec):
    return {int(k.rsplit("_", 1)[1]): int(v)
            for k, v in sec.items() if k.startswith("GC_Copies_RUH_")}


def check_cell(r: Result, res: dict, label: str, requests: int, handle: int):
    r.check(res["rc"] == 0, f"{label}: the run completes", f"rc={res['rc']}")
    for needle, why in FORBIDDEN:
        r.check(needle not in res["out"], f"{label}: {why}", "")
    r.check(res["generated"] == requests and res["serviced"] == requests,
            f"{label}: every one of the {requests} requests is generated and serviced -- a "
            "write parked behind a barrier is released, not lost",
            f"generated {res['generated']}, serviced {res['serviced']}")
    sec = res["sec"]
    if sec:
        counts = ruh_counts(sec)
        r.check(sum(counts.values()) + int(sec.get("GC_Copies_No_RUH", 0)) == movements(sec),
                f"{label}: per-handle GC copies still reconcile with the independent movement total",
                f"{counts} vs {movements(sec)}")
        # Placement is untouched by this fix, which is what this guard is for: the
        # only handles that may appear are the one the workload declares and
        # DEFAULT_RUH_ (10).  Handle 10 is not merely tolerated -- it is where the
        # device genuinely puts a page allocated for a read of an unmapped LPA,
        # because a read transaction carries no FDP placement identity of its own.
        # Since N-54 those pages are live and ageing, so garbage collection cleans
        # them and files the survivors under the handle their block actually
        # belongs to.  Before N-54 they were never mapped, never invalidated and
        # never collected, so handle 10 could not appear here at all.
        #
        # An aggregate set cannot tell that apart from a real leak, so it is not
        # asked to: tests/unit/test_ruh_copy_provenance.cpp checks the two
        # populations separately and is what proves explicit-write pages stay under
        # their requested handle and synthetic pages stay under DEFAULT_RUH_, with
        # no leakage either way.
        r.check(set(counts) <= {handle, 10},
                f"{label}: GC copies are attributed only to the declared handle {handle} "
                "and to DEFAULT_RUH_ -- placement and RUH selection are unchanged",
                f"handles seen {sorted(counts)}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    a = ap.parse_args()
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-n50-"))
    try:
        # Headline: the cell with the most measured bypasses on the accepted tree,
        # and the one whose abort N-48 made reachable.
        head = run(binary, root, "head_h3_8000", 3, 8000)
        check_cell(r, head, "handle 3 / 8000 requests", 8000, 3)
        r.check(int(head["sec"].get("Total_GC_Executions", "0")) > 0,
                "handle 3 / 8000 requests: garbage collection actually runs, so the drain path "
                "that reaches a barrier-held LPA is exercised",
                f"Total_GC_Executions={head['sec'].get('Total_GC_Executions')}")

        # Depth: the bypass count varies with load, so one depth is not enough.
        for requests in (9000, 12000):
            res = run(binary, root, f"depth_h3_{requests}", 3, requests)
            check_cell(r, res, f"handle 3 / {requests} requests", requests, 3)

        # Every handle: each has its own bypass count on the accepted tree.
        for handle in (0, 1, 2):
            res = run(binary, root, f"h{handle}_8000", handle, 8000)
            check_cell(r, res, f"handle {handle} / 8000 requests", 8000, handle)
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
