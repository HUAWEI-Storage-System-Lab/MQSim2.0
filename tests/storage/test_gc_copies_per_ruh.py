#!/usr/bin/env python3
"""GC page copies attributed to the reclaim unit handle of the block cleaned.

WHAT THE STATISTIC IS.  Every valid page that garbage collection physically
copies out of a victim block is counted once, against the FDP reclaim unit handle
that the VICTIM block was written under - not the frontier the page lands on.
It answers "whose placement stream's blocks is GC having to clean survivors out
of", which no existing statistic answers.

WHAT A RUH IS HERE.  The block field is spelled `reclaimUnitId`, but the value
stored in it is the reclaim unit HANDLE: FlashBlockManagerFDP assigns it from
the write frontier's handle, and AddressMappingUnitPageLevel stores
`fdpPlacementIdentifier.placementHandle` into it.  The handle space is fixed in
FlashBlockManagerFDP as private members with no ssdconfig element: NRG_ = 1,
NRUH_ = 11, MAXPIDS_ = 9 (the largest a host write may name), DEFAULT_RUH_ = 10
(internal).  A block that never went through an FDP frontier keeps
FDPPlacementIdentifierType::INVALID_VALUE and is counted separately.

WHY THESE CHECKS AND NOT "the counter went up".  Two independent predictions are
available without trusting the new code:

  * Total_GC_Executions x Average_Page_Movement_For_GC is Total_page_movements_for_gc,
    computed by a counter this feature does not touch.  The per-handle values
    plus the no-handle value must equal it exactly.
  * Under PERSISTENTLY_ISOLATED the handle that appears must be the one the
    workload declares in <FDPPlacementHandle>, because GC writes survivors back
    to the victim's own handle.  Changing the workload's handle must move the
    whole count to the new key and leave the old key absent.

MULTI-DEVICE.  The original implementation
(an earlier implementation, commit ae9fb6a) held this in a process-global
`static unsigned long Stats::GC_page_copies_per_ruh[16]`, so every device in a
SplitFTL configuration incremented one array and each then reported the sum over
all of them as its own.  The two-device check below is the regression for that:
each device's per-handle total must equal that same device's own
Total_page_movements_for_gc, which cannot hold for both devices at once if the
storage is shared.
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

# One channel, one chip, one die, two planes: the smallest shape from the
# gc_pressure geometry that still drives the free block pool under the GC
# threshold, which needs >= 64 blocks per plane (threshold 0.05 x 64 = 3).
GEO = {"Flash_Channel_Count": 1, "Chip_No_Per_Channel": 1,
       "Die_No_Per_Chip": 1, "Plane_No_Per_Die": 2}
REQUESTS = 8000


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def make_config(dst: Path, geo=GEO, fdp="true", mode=None, devices=1, storage=None,
                pages_per_block=None, dpu_cache=None):
    s = BASE_CFG.read_text()
    for k, v in geo.items():
        s = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", s)
    if pages_per_block:
        s = re.sub(r"<Page_No_Per_Block>\d+</Page_No_Per_Block>",
                   f"<Page_No_Per_Block>{pages_per_block}</Page_No_Per_Block>", s)
    if dpu_cache:
        # The DPU's own write cache comes first in the file; at its default 1 GiB
        # it absorbs the whole workload and the backend devices never fill.
        s = s.replace("<Data_Cache_Capacity>1073741824</Data_Cache_Capacity>",
                      f"<Data_Cache_Capacity>{dpu_cache}</Data_Cache_Capacity>", 1)
    s = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>",
               f"<NVMeFDPEnabled>{fdp}</NVMeFDPEnabled>", s)
    if mode:
        s = re.sub(r"<NVMeFDPMode>[^<]*</NVMeFDPMode>", f"<NVMeFDPMode>{mode}</NVMeFDPMode>", s)
    s = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
               f"<SSD_Device_Count>{devices}</SSD_Device_Count>", s)
    if storage:
        s = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{storage}</StorageType>", s)
    dst.write_text(s)


def make_workload(dst: Path, geo=GEO, handle=1, requests=REQUESTS):
    w = BASE_WL.read_text()
    w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", w)
    w = re.sub(r"<FDPPlacementHandle>\d+</FDPPlacementHandle>",
               f"<FDPPlacementHandle>{handle}</FDPPlacementHandle>", w)
    # The flow must name hardware the shrunken device actually has, or MQSim
    # rejects the scenario before any of this is reachable.
    for tag, n in (("Channel_IDs", geo["Flash_Channel_Count"]),
                   ("Chip_IDs", geo["Chip_No_Per_Channel"]),
                   ("Die_IDs", geo["Die_No_Per_Chip"]),
                   ("Plane_IDs", geo["Plane_No_Per_Die"])):
        w = re.sub(rf"<{tag}>[^<]*</{tag}>",
                   f"<{tag}>" + ",".join(str(i) for i in range(n)) + f"</{tag}>", w)
    dst.write_text(w)


def run(binary: Path, root: Path, name: str, **kw) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    make_config(d / "ssdconfig.xml", geo=kw.get("geo", GEO), fdp=kw.get("fdp", "true"),
                mode=kw.get("mode"), devices=kw.get("devices", 1), storage=kw.get("storage"),
                pages_per_block=kw.get("pages_per_block"), dpu_cache=kw.get("dpu_cache"))
    make_workload(d / "workload.xml", geo=kw.get("geo", GEO), handle=kw.get("handle", 1),
                  requests=kw.get("requests", REQUESTS))
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3000, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    res = d / "workload_scenario_1.xml"
    return {"rc": p.returncode, "out": p.stdout + p.stderr,
            "xml": res.read_text() if res.exists() else ""}


def ftl_sections(xml: str):
    """One dict of attributes per FTL element, in document order. Each backend SSD
    reports its own, so index 0 is device 0."""
    out = []
    for m in re.finditer(r"<([\w.]*\.FTL)\b([^>]*)>", xml):
        attrs = dict(re.findall(r'(\w+)="([^"]*)"', m.group(2)))
        out.append({"name": m.group(1), **attrs})
    return out


def ruh_counts(sec: dict):
    return {int(k.rsplit("_", 1)[1]): int(v)
            for k, v in sec.items() if k.startswith("GC_Copies_RUH_")}


def movements(sec: dict) -> int:
    """Total_page_movements_for_gc, recovered from two attributes this feature
    does not write, so it is an independent figure."""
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
    root = Path(tempfile.mkdtemp(prefix="mqsim-ruh-"))
    try:
        # ---- Part 6: attribution follows the declared handle -----------------
        # Handles 1, 2, 7 and 8 are used rather than the whole 0..9 range: the
        # others currently abort this fixture inside the GC barrier with
        # "Inconsistency in the global mapping table when locking an LPA",
        # reproduced identically on the pre-F12 binary and therefore not this
        # feature's doing. It is quarantined explicitly further down so that the
        # day it is fixed, this file says so.
        seen = {}
        for h in (1, 2, 7, 8):
            res = run(binary, root, f"h{h}", handle=h)
            secs = ftl_sections(res["xml"])
            if not r.check(res["rc"] == 0 and len(secs) == 1,
                           f"RUH: the single-device fixture runs at placement handle {h}",
                           f"rc={res['rc']}, sections={len(secs)}"):
                continue
            sec = secs[0]
            counts, moved = ruh_counts(sec), movements(sec)
            seen[h] = counts.get(h)
            r.check(int(sec.get("Total_GC_Executions", 0)) > 0 and moved > 0,
                    f"RUH: garbage collection ran at handle {h}, so the attribution is not "
                    "vacuous", f"{sec.get('Total_GC_Executions')} executions, {moved} copies")
            # Garbage collection writes a survivor back to the handle of the block
            # it was cleaned out of.  Two kinds of block carry a handle here: the
            # one this workload declares, and DEFAULT_RUH_ (10), which is where the
            # device puts a page allocated for a read of an unmapped LPA, since a
            # read carries no FDP placement identity of its own.  Since N-54 those
            # synthetic pages are live and ageing, so GC collects them too and files
            # them -- correctly -- under 10.  Before N-54 they were never mapped,
            # never invalidated and never collected, so only {h} appeared.
            #
            # This aggregate set cannot distinguish that from a genuine leak, and is
            # not asked to.  tests/unit/test_ruh_copy_provenance.cpp is the focused
            # oracle: it builds an explicit-handle block and a DEFAULT_RUH_ block
            # through the real FDP manager and proves each population's copies are
            # filed under its own handle with no leakage in either direction.
            r.check(set(counts) <= {h, 10},
                    f"RUH: every copy is attributed either to handle {h} or to DEFAULT_RUH_, "
                    "and to no other key - GC writes survivors back to the victim's own handle",
                    f"keys seen {sorted(counts)}")
            r.check(counts.get(h, 0) > 0,
                    f"RUH: the declared handle {h} actually received copies, so the "
                    "attribution is not satisfied by DEFAULT_RUH_ alone",
                    f"keys seen {sorted(counts)}")
            r.check(sum(counts.values()) + int(sec.get("GC_Copies_No_RUH", 0)) == moved,
                    f"RUH: at handle {h} the per-handle total equals executions x average, a "
                    "figure this feature does not compute",
                    f"{counts} vs {moved}")
            r.check("GC_Copies_No_RUH" not in sec,
                    f"RUH: at handle {h}, with FDP on, no copy comes from a block with no handle",
                    "")
        r.check(len(set(v for v in seen.values() if v is not None)) > 1,
                "RUH: the four handles produce DIFFERENT copy counts, so the key is reporting "
                "real per-handle traffic rather than a constant",
                f"handle -> copies {seen}")

        # ---- handle 10: the internal GC write stream -------------------------
        # DEFAULT_RUH_ = 10 is a real reclaim unit handle, not a sentinel and not
        # a "no identity" marker. Under INITIALLY_ISOLATED,
        # FlashBlockManagerFDP::AllocateBlockPageForGcWrite writes every GC
        # survivor into GC_wf[managementId(stream, DEFAULT_RGI_, DEFAULT_RUH_)]
        # and stamps each refilled frontier block reclaimUnitId = DEFAULT_RUH_.
        # Those blocks are ordinary members of the pool, so once they accumulate
        # invalid pages they become GC victims themselves and present handle 10 to
        # RecordGcPageCopy. It must be counted under its own key and NOT diverted
        # to GC_Copies_No_RUH, which belongs to INVALID_VALUE alone.
        #
        # It takes a deeper workload than the rest of this file: the GC write
        # stream has to fill blocks AND invalidate enough of them to be chosen as
        # a victim. 8000 requests is not enough (handle 10 is absent); 12000 is.
        #
        # The natural control - the same depth under PERSISTENTLY_ISOLATED, where
        # survivors go back to the victim's own handle so handle 10 cannot arise -
        # CANNOT be run: that mode hits the pre-existing "Inconsistency in the
        # global mapping table when locking an LPA" defect at >= 12000 requests on
        # this fixture. The control is therefore the 8000-request PERSISTENTLY_ISOLATED
        # runs above, which show keys {h} only. The asymmetry is the defect's doing,
        # not a choice, and it is recorded in docs/stabilization/ruh_stats.md.
        deep = 12000
        ii = run(binary, root, "iso_initial", handle=1, mode="INITIALLY_ISOLATED",
                 requests=deep)
        si = ftl_sections(ii["xml"])
        if r.check(ii["rc"] == 0 and si,
                   "RUH handle 10: INITIALLY_ISOLATED runs at the deeper workload",
                   f"rc={ii['rc']}"):
            ci = ruh_counts(si[0])
            r.check(ci.get(10, 0) > 0,
                    "RUH handle 10: the internal GC write stream is itself collected and "
                    "its copies are attributed to handle 10, so DEFAULT_RUH_ is a real "
                    "identity that reaches RecordGcPageCopy and is accepted there",
                    f"keys {sorted(ci)}, counts {ci}")
            r.check(set(ci) <= {1, 10},
                    "RUH handle 10: only the declared host handle and the internal handle "
                    "appear, which is the full domain this configuration can produce",
                    f"keys {sorted(ci)}")
            r.check("GC_Copies_No_RUH" not in si[0],
                    "RUH handle 10: it is NOT diverted to GC_Copies_No_RUH - that bucket "
                    "belongs to FDPPlacementIdentifierType::INVALID_VALUE alone", "")
            r.check("GC_Copies_Unknown_RUH" not in si[0],
                    "RUH handle 10: it is inside HANDLE_COUNT, so nothing lands in the "
                    "out-of-range counter, which is why HANDLE_COUNT must be 11 and not 10",
                    "")
            r.check(sum(ci.values()) == movements(si[0]),
                    "RUH handle 10: handles 1 and 10 together equal the run's own movement "
                    "total", f"{ci} vs {movements(si[0])}")

        # ---- Parts 9/10: a configuration with no reclaim unit handles --------
        # The bare MultiStream block manager reserves far fewer write-frontier
        # blocks than FDP on this geometry (3 vs. 33), so it needs a deeper
        # workload to reach the same GC pressure. 16000 requests reaches
        # Total_GC_Executions > 0 but every victim block GC selects happens to
        # already be almost entirely invalid, so Average_Page_Movement_For_GC
        # rounds to a movement total of exactly 0 -- GC ran, but copied
        # nothing, which cannot exercise page-copy attribution at all. 20000 is
        # the smallest request count found, by direct measurement against the
        # current binary, that reliably produces a nonzero movement total
        # (confirmed deterministic: repeated runs report identical
        # Total_GC_Executions=65, moved=12); the assertion below requires
        # moved > 0 explicitly rather than accepting GC_Executions > 0 alone,
        # so this is checked directly each run, not merely assumed from the
        # chosen request count.
        nofdp = run(binary, root, "nofdp", fdp="false", requests=20000)
        secsn = ftl_sections(nofdp["xml"])
        if r.check(nofdp["rc"] == 0 and secsn, "RUH: the non-FDP configuration runs",
                   f"rc={nofdp['rc']}"):
            sec = secsn[0]
            cn, moved = ruh_counts(sec), movements(sec)
            r.check(not cn, "RUH: with FDP disabled no copy is filed under any handle", f"{cn}")
            r.check(moved > 0 and int(sec.get("GC_Copies_No_RUH", 0)) == moved,
                    "RUH: those copies are reported as GC_Copies_No_RUH rather than vanishing "
                    "- the original implementation tested `handle < 16` and dropped exactly "
                    "these, silently, in every MULTI_STREAM and ZNS run",
                    f"no_ruh {sec.get('GC_Copies_No_RUH')} vs {moved} movements")

        # ---- Part 7: multi-device isolation ---------------------------------
        # Two backend SSDs behind one SplitFTL. The property under test is that
        # each device's FTL section reports ITS OWN per-handle copies rather than
        # a figure shared across devices: with one global array, every device
        # prints the sum, and a device's per-handle total then disagrees with its
        # own movement total. Measured on a deliberately rebuilt global-array
        # binary, device 1 reported GC_Copies_RUH_0=8 against its own movement
        # total of 0.
        #
        # N-41.  This used to require one device BUSY and one IDLE, and explained
        # the idleness as "the host FTL concatenates rather than stripes". That
        # stopped being true when 6B.7/6B.8 converged SplitFTLSimple onto the
        # shared striping engine, so both backends now receive data and both
        # collect garbage -- a deliberate production change, not a regression.
        #
        # Idleness was never the property being tested, only the arrangement that
        # happened to expose a shared counter. What detection actually needs is
        # that the per-device check not be vacuous, and with totals (a, b) a
        # shared counter reporting a + b is caught by device 0 when b > 0, by
        # device 1 when a > 0, and by both when both are non-zero. So the exact
        # necessary and sufficient condition is that SOME device collected
        # garbage -- which is what is asserted below. Requiring a specific device
        # to be idle would additionally forbid the striping the product now does.
        # Observed here: device 0 moves 6 pages and device 1 moves 28, each
        # reconciling against its own total.
        multi = run(binary, root, "two_devices", devices=2, storage="SplitFTLSimple",
                    handle=1, requests=40000, pages_per_block=32, dpu_cache=1048576)
        secsm = ftl_sections(multi["xml"])
        if r.check(multi["rc"] == 0 and len(secsm) == 2,
                   "RUH: the two-device SplitFTL configuration runs and reports two separate "
                   "FTL sections", f"rc={multi['rc']}, sections={len(secsm)}"):
            per = [(sec["name"], ruh_counts(sec), movements(sec),
                    int(sec.get("GC_Copies_No_RUH", 0))) for sec in secsm]
            for name, counts, moved, no_ruh in per:
                r.check(sum(counts.values()) + no_ruh == moved,
                        f"RUH isolation: {name} reports its OWN copies - the per-handle total "
                        "equals this device's own movement total, not the sum over devices",
                        f"{counts} + {no_ruh} vs {moved}")
            busy = [n for n, _, mv, _ in per if mv > 0]
            r.check(bool(busy),
                    "RUH isolation: at least one device collected garbage, so the per-device "
                    "checks above are not vacuous - a shared counter reporting the sum over "
                    "devices would disagree with some device's own movement total",
                    f"busy {busy}, movements {[mv for _, _, mv, _ in per]}")
            for name, counts, moved, no_ruh in per:
                if moved == 0:
                    r.check(not counts and no_ruh == 0,
                            f"RUH isolation: {name} did no GC and therefore reports NO handle "
                            "counts at all; a process-global array made it report its "
                            "neighbour's", f"{counts}, no_ruh {no_ruh}")

        # ---- Part 8: bounds and invalid handles ------------------------------
        # Nothing here can index out of bounds: the statistic is a map keyed by the
        # handle, and a block with no FDP identity is diverted to its own counter
        # before any key is formed. What is worth testing is the device's own
        # validation, which rejects an unusable handle before a statistic exists.
        for h, why in ((10, "the internal default handle, above MAXPIDS_"),
                       (11, "equal to the handle count NRUH_"),
                       (4095, "far outside the handle space")):
            bad = run(binary, root, f"bad{h}", handle=h)
            r.check(bad["rc"] != 0 and "RUH" in bad["out"],
                    f"RUH bounds: a host write naming handle {h} ({why}) is refused by the "
                    "device with a diagnostic, before any counter is touched",
                    f"rc={bad['rc']}")
            r.check(not re.search(r"Segmentation|signal 11|AddressSanitizer|abort",
                                  bad["out"], re.I),
                    f"RUH bounds: refusing handle {h} does not corrupt memory or abort", "")

        # Real coverage since Q-07 was fixed. Handle 0 is the first addressable
        # handle and handle 9 the last one a host write may name (MAXPIDS_), so both
        # belong in a bounds test, but neither could be exercised while this fixture
        # aborted in the GC barrier at those handles: sealing a partly written
        # one-shot wordline abandoned its tail and recorded that only in the plane,
        # so the block went on reporting those pages valid and the barrier read
        # NO_LPA out of one of them. These two checks used to assert that known
        # abort, to keep the gap visible; they now assert what they were always
        # meant to -- the run completes and the per-handle counts reconcile with the
        # independent movement total, exactly as for every other handle.
        for h, role in ((0, "the first addressable handle"),
                        (9, "the last handle a host write may name")):
            q = run(binary, root, f"bound{h}", handle=h)
            secq = ftl_sections(q["xml"]) if q["rc"] == 0 else []
            reconciled = (len(secq) == 1
                          and sum(ruh_counts(secq[0]).values())
                              + int(secq[0].get("GC_Copies_No_RUH", 0)) == movements(secq[0]))
            r.check(q["rc"] == 0
                    and "Inconsistency in the global mapping table" not in q["out"]
                    and reconciled,
                    f"RUH bounds: handle {h}, {role}, completes without reaching the global "
                    "mapping table with an invalid LPA, and its per-handle GC copies reconcile "
                    "with the movement total",
                    f"rc={q['rc']}, sections={len(secq)}, "
                    + (f"{ruh_counts(secq[0])} + {secq[0].get('GC_Copies_No_RUH', 0)} vs "
                       f"{movements(secq[0])}" if secq else "no FTL section"))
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
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
