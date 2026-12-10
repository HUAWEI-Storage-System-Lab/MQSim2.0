#!/usr/bin/env python3
"""N-52: a frontier taken by a one-shot seal must carry its FDP reclaim identity.

WHAT WENT WRONG.  `getAFreeBlock` hands back a block whose `reclaimGroupId` and
`reclaimUnitId` are the `INVALID_VALUE` that `Erase()` restores, and every path
that takes a write frontier is expected to stamp the real identity on it.  Ten of
`FlashBlockManagerFDP`'s twelve frontier-allocation paths do.  Two inside
`SealOneShotWordline` did not -- the `GC_wf` and `Translation_wf` replacements set
`Stream_id` and nothing else -- so a live frontier could stay at 0xFFFF.

Why that matters: garbage collection reads a victim block's identity back out to
place the relocated copy (`GCAndWLUnitBase` copies it into the migration write's
`fdpPlacementIdentifier`), and `FlashBlockManagerFDP::AllocateBlockPageForGcWrite`
then feeds it to `managementId`, which indexes the per-handle frontier arrays --
eleven entries per stream -- with it.  `validateFDPInfo` is what stands between
0xFFFF and that indexing.

WHY A PRE-FIX BINARY CANNOT FAIL THIS HARNESS.  On canonical workloads the bad
identity is *produced* but not *consumed*: the block is created late and is not
subsequently chosen as a GC victim, so `validateFDPInfo` never sees it and every
reported figure looks ordinary.  Measured on the accepted tree, handle 1 and
handle 2 at 8000 requests each create exactly one such frontier and still exit 0.
There is therefore nothing here for a result document to reveal, and this harness
pins the post-fix invariant rather than reproducing a pre-fix failure.

The differential that does distinguish the trees is the unit test,
tests/unit/test_oneshot_replacement_block_type.cpp, whose identity assertions
fail against a pre-fix source root for `GC_wf` and `Translation_wf` and pass for
`Data_wf`, which already set identity.

WHY THESE CELLS.  Handle 1 and handle 2 at 8000 requests are the two canonical
cells measured to reach the defective replacement at all.  The other handles and
depths are carried as controls: they must keep completing with their placement
untouched.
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

# Everything that means an invalid or mis-scoped FDP identity reached a consumer,
# plus the neighbouring guards this defect sits between.
FORBIDDEN = (
    ("No FDP placement identifier found",
     "a write reached FDP allocation with no reclaim identity"),
    ("The RUH value is higher than the maximum acceptable value",
     "a reclaim unit handle outside the handle space reached FDP allocation"),
    ("greater than the allowed maximum value",
     "a host request's RUH or RGI was out of range"),
    ("Inconsistency in the global translation directory",
     "a data block was read as a translation block"),
    ("Out-of-range MVPN",
     "the translation-directory range guard fired"),
    ("while that LPA is held by a garbage-collection barrier",
     "a foreground write allocated while GC held that LPA's barrier"),
    ("Inconsistency in the global mapping table",
     "a page that was never programmed reached the mapping table"),
    ("disagrees with the sum over its blocks",
     "block and plane invalid-page accounting diverged"),
)


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def make_config(dst: Path, mode: str | None = None):
    s = BASE_CFG.read_text()
    for k, v in GEO.items():
        s = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", s)
    if mode:
        s = re.sub(r"<NVMeFDPMode>[^<]*</NVMeFDPMode>", f"<NVMeFDPMode>{mode}</NVMeFDPMode>", s)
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


def run(binary: Path, root: Path, name: str, handle: int, requests: int, mode=None) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    make_config(d / "ssdconfig.xml", mode)
    make_workload(d / "workload.xml", handle, requests)
    # stdin closed: PRINT_ERROR waits on std::cin.get() before exiting.
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3000, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    out = p.stdout + p.stderr
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    sec = {}
    fm = re.search(r"<([\w.]*\.FTL)\b([^>]*)>", xml)
    if fm:
        sec = dict(re.findall(r'(\w+)="([^"]*)"', fm.group(2)))
    return {"rc": p.returncode, "out": out, "sec": sec,
            "generated": int(m.group(1)) if m else -1,
            "serviced": int(m.group(2)) if m else -1}


def movements(sec) -> int:
    ex = int(sec.get("Total_GC_Executions", "0"))
    return 0 if ex == 0 else round(ex * float(sec["Average_Page_Movement_For_GC"]))


def ruh_counts(sec):
    return {int(k.rsplit("_", 1)[1]): int(v)
            for k, v in sec.items() if k.startswith("GC_Copies_RUH_")}


def check_cell(r: Result, res: dict, label: str, requests: int, handle: int,
               allow_default_ruh: bool = True):
    r.check(res["rc"] == 0, f"{label}: the run completes", f"rc={res['rc']}")
    for needle, why in FORBIDDEN:
        r.check(needle not in res["out"], f"{label}: {why}", "")
    r.check(res["generated"] == requests and res["serviced"] == requests,
            f"{label}: every one of the {requests} requests is generated and serviced",
            f"generated {res['generated']}, serviced {res['serviced']}")
    sec = res["sec"]
    if sec:
        counts = ruh_counts(sec)
        r.check(sum(counts.values()) + int(sec.get("GC_Copies_No_RUH", 0)) == movements(sec),
                f"{label}: per-handle GC copies reconcile with the independent movement total",
                f"{counts} vs {movements(sec)}")
        # The identity a seal-replaced frontier now carries is the handle it
        # serves, so GC copies land under that handle.  DEFAULT_RUH_ (10) may also
        # appear, and since N-54 it may do so for either of TWO distinct reasons,
        # which this set deliberately does not try to tell apart:
        #
        #   * under INITIALLY_ISOLATED the design lets garbage collection
        #     co-locate explicit-write survivors into the internal handle;
        #   * under any mode, a page allocated for a read of an unmapped LPA is
        #     born on the DEFAULT_RUH_ frontier -- a read carries no FDP placement
        #     identity -- and since N-54 those pages are live, so GC cleans them
        #     and files the survivors under the handle they really belong to.
        #     Before N-54 they were never mapped and so never collected.
        #
        # Conflating those two would be a real loss, and an aggregate set cannot
        # separate them, so it is not asked to: tests/unit/test_ruh_copy_provenance.cpp
        # checks the explicit and synthetic populations separately and is what
        # rules out leakage in either direction.
        allowed = {handle, 10}
        r.check(set(counts) <= allowed,
                f"{label}: GC copies are attributed only to {sorted(allowed)} -- no cross-RUH "
                "leakage from a frontier that had no identity",
                f"handles seen {sorted(counts)}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    a = ap.parse_args()
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-n52-"))
    try:
        # The two canonical cells measured to reach the defective replacement.
        for handle in (1, 2):
            res = run(binary, root, f"repro_h{handle}_8000", handle, 8000)
            check_cell(r, res, f"handle {handle} / 8000 requests", 8000, handle)
            r.check(int(res["sec"].get("Total_GC_Executions", "0")) > 0,
                    f"handle {handle} / 8000 requests: garbage collection runs, so a GC write "
                    "frontier is actually taken and later read back",
                    f"Total_GC_Executions={res['sec'].get('Total_GC_Executions')}")

        # Controls: handles and depths that do not reach it must keep working.
        for handle, requests in ((0, 8000), (3, 8000), (1, 12000)):
            res = run(binary, root, f"ctl_h{handle}_{requests}", handle, requests)
            check_cell(r, res, f"control handle {handle} / {requests} requests", requests, handle)

        # The other isolation mode, whose GC seal branch is not reached at all.
        res = run(binary, root, "initially_isolated", 1, 12000, mode="INITIALLY_ISOLATED")
        check_cell(r, res, "INITIALLY_ISOLATED handle 1 / 12000 requests", 12000, 1)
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
