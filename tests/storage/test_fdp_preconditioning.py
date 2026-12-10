#!/usr/bin/env python3
"""Preconditioned pages carry real FDP placement, not INVALID_VALUE.

THE DEFECT THIS CLOSES.  Preconditioning populated the mapping table and then
recorded `FDPPlacementIdentifierType::INVALID_VALUE` for the reclaim group and
reclaim unit of every page it placed, while FlashBlockManagerFDP hard-coded
DEFAULT_RUH_/DEFAULT_RGI_ when allocating the blocks behind them.  A
preconditioned page was therefore unattributable to any reclaim unit: the device
came up holding pages that no placement stream had written, which is a state no
sequence of host writes could produce.

WHY IT IS OBSERVABLE, AND WHY THIS IS THE RIGHT OBSERVABLE.  Garbage collection
counts every valid page it copies out of a victim block against the reclaim unit
handle the victim was written under (`GC_Copies_RUH_<h>`), and counts pages from
blocks with no handle separately (`GC_Copies_No_RUH`).  That counter is written by
code this change does not touch, so it is an independent witness: if
preconditioned blocks carry no handle, their survivors land in `GC_Copies_No_RUH`
and nowhere else.  This test drives enough traffic to force GC over preconditioned
blocks and then reads where the copies were attributed.

The arithmetic identity the existing RUH test relies on is reused as a second,
independent check: the per-handle totals plus the no-handle total must equal
Total_GC_Executions x Average_Page_Movement_For_GC exactly.  A fix that invented
attributions rather than recording real ones would break that sum.

WHAT IS NOT CLAIMED.  This does not claim preconditioning reproduces an AGED
device.  There is no fabricated erase history and no invented fragmentation; N-25
covers that and remains open.  It claims only that the pages preconditioning does
place are attributable to the placement stream the workload declared, exactly as
a host write to that stream would be.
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
# The purpose-built GC-pressure fixture, shared with test_gc_copies_per_ruh.py.
# It is a small device (64 blocks x 64 pages per plane) under a concentrated
# working set, which is what makes garbage collection actually run within a
# bounded number of requests.  The generic base config does not: the same 8000
# requests against its 256 x 2048 geometry never fill anything, GC never fires,
# and every attribution check would pass vacuously.
FIXTURES = REPO / "tests" / "storage" / "fixtures"
BASE_CFG = FIXTURES / "gc_pressure.ssdconfig.xml"
BASE_WL = FIXTURES / "gc_pressure.workload.xml"

# The geometry the existing GC_Copies_RUH test established: small enough that the
# workload fills the device and garbage collection has to run, but NOT so small
# that the block pool runs dry.  FDP keeps a write frontier per (reclaim group,
# handle) pair on every plane, so a device shrunk on the block axis exhausts its
# free pool during preconditioning and fails before anything under test is
# reached -- which is what a first attempt at a 24-block plane did here.
# Blocks per plane is raised above the fixture's own 64.  FDP reserves a block
# per reclaim-unit handle for the write frontier plus the garbage-collection
# reserve -- 11 of 64 on the stock fixture -- so preconditioning to any
# meaningful occupancy does not physically fit and is (correctly) refused by the
# 6B.3 capacity guard before anything under test is reached.  Pages per block
# stays small so the concentrated working set still drives garbage collection.
GEO = {"Flash_Channel_Count": 1, "Chip_No_Per_Channel": 1,
       "Die_No_Per_Chip": 1, "Plane_No_Per_Die": 2,
       "Block_No_Per_Plane": 512}
REQUESTS = 8000

# The occupancy the attribution checks run at.  Any of 30/40/50/60/70/85 works
# here; 50 is central.
OCCUPANCY = 50

# QUARANTINED, PRE-EXISTING, NOT THIS STAGE'S DOING.  20% occupancy on this
# geometry crashes during the WORKLOAD -- not during preconditioning, which
# completes and reports its full page count first.  Under ASan/UBSan the site is
# a null NVMTransactionFlash* dereferenced in
# NVMPHYONFINVDDR2::SendCommandToChip (NVMPHYONFINVDDR2.cpp:159), reached from
# TSUBase::dispatchOneShotForChip via TSUPriorityOutOfOrder::serviceWriteTransaction,
# so the one-shot wordline dispatch path builds a transaction list holding a null
# entry.  The pre-Stage-6B.11 baseline binary (e94e2ea5) crashes identically on
# the same input, with FDP both enabled and disabled -- occupancy only changes
# the garbage-collection pressure that decides whether the path is reached.
# Recorded as an open defect; excluded here so this file tests what it claims to.
QUARANTINED_OCCUPANCIES = (20,)


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def make_config(dst: Path, occupancy: int, devices: int = 1, storage: str | None = None):
    s = BASE_CFG.read_text()
    for k, v in GEO.items():
        s = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", s)
    s = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>", "<NVMeFDPEnabled>true</NVMeFDPEnabled>", s)
    s = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
               f"<Enabled_Preconditioning>{'true' if occupancy > 0 else 'false'}"
               f"</Enabled_Preconditioning>", s)
    s = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
               f"<SSD_Device_Count>{devices}</SSD_Device_Count>", s)
    if storage:
        s = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{storage}</StorageType>", s)
    dst.write_text(s)


def make_workload(dst: Path, occupancy: int, handle: int, rgi: int = 0,
                  distribution: str = "RANDOM_UNIFORM", requests: int = REQUESTS):
    w = BASE_WL.read_text()
    w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", w)
    w = re.sub(r"<FDPPlacementHandle>\d+</FDPPlacementHandle>",
               f"<FDPPlacementHandle>{handle}</FDPPlacementHandle>", w)
    w = re.sub(r"<FDPReclaimGroupIdentifier>\d+</FDPReclaimGroupIdentifier>",
               f"<FDPReclaimGroupIdentifier>{rgi}</FDPReclaimGroupIdentifier>", w)
    w = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
               f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>", w)
    if re.search(r"<Address_Distribution>", w):
        w = re.sub(r"<Address_Distribution>\w+</Address_Distribution>",
                   f"<Address_Distribution>{distribution}</Address_Distribution>", w)
    for tag, n in (("Channel_IDs", GEO["Flash_Channel_Count"]),
                   ("Chip_IDs", GEO["Chip_No_Per_Channel"]),
                   ("Die_IDs", GEO["Die_No_Per_Chip"]),
                   ("Plane_IDs", GEO["Plane_No_Per_Die"])):
        w = re.sub(rf"<{tag}>[^<]*</{tag}>",
                   f"<{tag}>" + ",".join(str(i) for i in range(n)) + f"</{tag}>", w)
    dst.write_text(w)


def run(binary: Path, root: Path, name: str, *, occupancy: int, handle: int = 1,
        rgi: int = 0, devices: int = 1, storage: str | None = None,
        distribution: str = "RANDOM_UNIFORM") -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    make_config(d / "ssdconfig.xml", occupancy, devices, storage)
    make_workload(d / "workload.xml", occupancy, handle, rgi, distribution)
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3000, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": p.returncode, "out": p.stdout + p.stderr,
            "xml": res.read_text() if res.exists() else ""}


def ftl_sections(xml: str):
    # The lookahead must rule out a '.' continuing the tag name -- plain \b
    # treats the dot in "<...FTL.Preconditioning>" (A5.6 P6-8's nested
    # per-stream child element) as a boundary too, which used to make this
    # spuriously match that child as a second top-level FTL section.
    out = []
    for m in re.finditer(r"<([\w.]*\.FTL)(?=[\s/>])([^>]*)>", xml):
        out.append({"name": m.group(1), **dict(re.findall(r'(\w+)="([^"]*)"', m.group(2)))})
    return out


def ruh_counts(sec: dict):
    return {int(k.rsplit("_", 1)[1]): int(v)
            for k, v in sec.items() if k.startswith("GC_Copies_RUH_")}


def no_ruh(sec: dict) -> int:
    return int(sec.get("GC_Copies_No_RUH", "0"))


def movements(sec: dict) -> int:
    ex = int(sec.get("Total_GC_Executions", "0"))
    if ex == 0:
        return 0
    return round(ex * float(sec["Average_Page_Movement_For_GC"]))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-fdpprecond-"))
    try:
        # ---- the central claim, at several handles --------------------------
        # Under the default PERSISTENTLY_ISOLATED mode GC writes survivors back to
        # the victim's own handle, so every copy must be attributed to the handle
        # the workload declared -- including copies out of blocks that
        # PRECONDITIONING wrote, which is the half that used to be unattributable.
        for handle in (1, 3, 7):
            res = run(binary, root, f"h{handle}", occupancy=OCCUPANCY, handle=handle)
            if not r.check(res["rc"] == 0,
                           f"handle {handle}: a 50%-preconditioned FDP device runs",
                           f"rc={res['rc']}  {res['out'][-300:]}"):
                continue
            secs = ftl_sections(res["xml"])
            if not r.check(len(secs) == 1, f"handle {handle}: one FTL section to read",
                           f"{len(secs)} sections"):
                continue
            sec = secs[0]
            counts, none, moved = ruh_counts(sec), no_ruh(sec), movements(sec)

            if not r.check(moved > 0,
                           f"handle {handle}: garbage collection actually ran, so the attribution "
                           f"is being exercised rather than vacuously satisfied",
                           f"Total_GC_Executions={sec.get('Total_GC_Executions')}"):
                continue

            r.check(none == 0,
                    f"handle {handle}: NO copy is attributed to 'no reclaim unit handle' -- "
                    f"preconditioned blocks carry a real handle instead of INVALID_VALUE",
                    f"GC_Copies_No_RUH={none}, per-handle={counts}")
            r.check(set(k for k, v in counts.items() if v > 0) == {handle},
                    f"handle {handle}: every copy is attributed to the handle the workload "
                    f"declared and to no other key",
                    f"{counts}")
            r.check(sum(counts.values()) + none == moved,
                    f"handle {handle}: the attributed totals sum exactly to executions x average, "
                    f"a figure this code does not write -- so nothing was invented or double "
                    f"counted",
                    f"{sum(counts.values())} + {none} != {moved}")

        # ---- the handle is the workload's, not a device default --------------
        # DEFAULT_RUH_ is 10.  If preconditioning had kept falling back to it, the
        # attribution would sit at 10 regardless of what the workload declared, and
        # moving the workload's handle would not move the count.
        a1 = run(binary, root, "moveA", occupancy=OCCUPANCY, handle=2)
        a2 = run(binary, root, "moveB", occupancy=OCCUPANCY, handle=5)
        if r.check(a1["rc"] == 0 and a2["rc"] == 0, "both handle-move runs complete"):
            c1 = ruh_counts(ftl_sections(a1["xml"])[0])
            c2 = ruh_counts(ftl_sections(a2["xml"])[0])
            live1 = {k for k, v in c1.items() if v > 0}
            live2 = {k for k, v in c2.items() if v > 0}
            r.check(live1 == {2} and live2 == {5},
                    "moving the workload's placement handle moves the whole attribution with it, "
                    "so preconditioning honours the declared handle rather than DEFAULT_RUH_ (10)",
                    f"handle 2 -> {live1}, handle 5 -> {live2}")
            r.check(10 not in live1 and 10 not in live2,
                    "the internal default handle 10 never appears, so no preconditioned page was "
                    "quietly written to the device's fallback stream",
                    f"{live1} {live2}")

        # ---- an unpreconditioned run is still correct ------------------------
        # The fallback path matters too: a page with no expressed placement intent
        # must get what an unhinted host write gets, not a failure.
        zero = run(binary, root, "zero", occupancy=0, handle=1)
        if r.check(zero["rc"] == 0, "0% occupancy on an FDP device still runs normally",
                   f"rc={zero['rc']}  {zero['out'][-200:]}"):
            sec = ftl_sections(zero["xml"])[0]
            moved = movements(sec)
            if moved > 0:
                r.check(sum(ruh_counts(sec).values()) + no_ruh(sec) == moved,
                        "0% occupancy: the attribution identity still holds, so the change did "
                        "not disturb the path that has no preconditioning to attribute",
                        f"{ruh_counts(sec)} {no_ruh(sec)} != {moved}")

        # ---- occupancy still exact on an FDP device --------------------------
        # The GC-pressure fixture is deliberately small and lightly
        # overprovisioned, so the highest percentages do not physically fit.  That
        # is a 6B.3 guard doing its job, and it is asserted below rather than
        # avoided: an occupancy that cannot fit must be refused, never quietly
        # reduced to one that does.
        for pct in (30, 50, 70):
            res = run(binary, root, f"pct{pct}", occupancy=pct, handle=1)
            if not r.check(res["rc"] == 0, f"FDP at {pct}% occupancy runs",
                           f"rc={res['rc']}  {res['out'][-260:]}"):
                continue
            m = re.search(r"Preconditioned stream \d+: requested (\d+)% of (\d+) usable logical "
                          r"pages, target (\d+), selected (\d+), mapped (\d+)", res["out"])
            if r.check(m is not None, f"FDP at {pct}%: reports what it preconditioned",
                       res["out"][-260:]):
                got_pct, usable, target, selected, mapped = (int(m.group(i)) for i in range(1, 6))
                r.check(target == (usable * got_pct + 50) // 100,
                        f"FDP at {pct}%: the target is half-up exact",
                        f"target {target} of {usable} at {got_pct}%")
                r.check(selected == target and mapped == target,
                        f"FDP at {pct}%: selected and mapped both equal the target, so carrying "
                        f"placement intent did not cost or duplicate a page",
                        f"target {target} selected {selected} mapped {mapped}")
        # ---- an occupancy that does not fit is refused, not reduced -----------
        for pct in (99, 100):
            res = run(binary, root, f"over{pct}", occupancy=pct, handle=1)
            r.check(res["rc"] != 0 and "does not fit in the physical space" in res["out"],
                    f"FDP at {pct}%: refused explicitly -- this geometry has no room for it, and "
                    f"silently lowering the requested occupancy is not allowed",
                    f"rc={res['rc']}  {res['out'][-220:]}")
            r.check("Overprovisioning_Ratio" in res["out"],
                    f"FDP at {pct}%: the refusal names what to change rather than just failing",
                    res["out"][-220:])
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
