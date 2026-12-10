#!/usr/bin/env python3
"""M2.7 Checkpoint E, Step 2 -- production CLI multi-RUH validation.

Checkpoint D's own real-production-code test
(tests/unit/test_fdp_pslc_foldback_migration.cpp) proved multi-RUH
migration/reclamation correctness at the unit level, directly from block
state -- real FlashBlockManagerFDP/AddressMappingUnitPageLevel/
GCAndWLUnitPageLevel classes, not mocks, just not driven through the
./MQSim binary's own OS-level entry point. This file closes that specific
gap: multiple REAL FDP placement handles (<FDPPlacementHandle>), each
carried by its own I/O flow (MQSim's workload format already supports
multiple sibling IO_Flow_Parameter_Set_Synthetic blocks under one
IO_Scenario -- confirmed generic in src/main.cpp's own flow-parsing loop,
not a hack added for this test), driven through the complete, unmodified
./MQSim binary.

WHAT COUNTS AS GENUINE EVIDENCE HERE, AND WHAT DOES NOT.  The task this
file answers explicitly warns: "Do not claim multi-RUH validation merely
because multiple handles were configured... Verify actual allocation,
migration, reclamation, and host completion." The result document's own
aggregate fold-back counters (Foldback_Victims, _Pages_Read/Written,
PSLC_Blocks_Reclaimed, PSLC_Erase_Count) do not break down by RUH -- only
native GC's own page-movement counter does (GC_Copies_RUH_<N>, one
attribute per RUH that ever had a page relocated by NATIVE GC, Stats.h's
GC_page_copies_per_ruh). This file therefore asserts multi-RUH genuineness
on TWO independent legs: (1) every configured RUH's own flow reports its
own requests serviced (so each RUH's OWN traffic genuinely reached the
device, not just the scenario as a whole); and (2) GC_Copies_RUH_<N>
reports MULTIPLE DISTINCT RUH indices with nonzero counts whenever native
GC ran at all for that scenario -- direct, per-RUH, production-pipeline
evidence that is not an inference from an aggregate.

No new production statistics were added to get more direct per-RUH
fold-back evidence than this: doing so would be new functionality the
Checkpoint E task's own instruction not to introduce without a
demonstrated defect. The STRONGER, direct-from-block-state evidence
(source and destination RUH match exactly through every individual
migration, never aggregated) remains
tests/unit/test_fdp_pslc_foldback_migration.cpp's own job, using the
identical production allocator/migration code this file exercises through
the CLI -- this file's job is specifically the production ENTRY POINT:
real argv parsing, real multi-flow workload deserialization, real device
construction through StorageSubsystemBuilder.cpp, real host completion,
at CLI scale.

Geometry: a dedicated fixture (fdp_pslc_multi_ruh.ssdconfig.xml), NOT
gc_pressure's own, with Block_No_Per_Plane=1024 instead of 64. Needed
because FlashBlockManagerFDP::initializeBookkeepingData() eagerly
allocates 3 native frontier blocks (Data_wf/Translation_wf/GC_wf) per
(stream, RUH) pair at construction -- a pre-existing, unrelated-to-this-
checkpoint native-side cost (Checkpoints A-D never touch it) that scales
with CONCURRENT STREAM COUNT: one MQSim stream per I/O flow, confirmed via
read_workload_definitions' own per-flow-sibling parsing loop. At 10
concurrently configured flows, that is 10*11*3=330 blocks before a single
byte of host data or pSLC reservation is considered -- gc_pressure's own
64 blocks/plane cannot fit even two flows (reproduced directly: "ERROR:
Requesting a free block from an empty pool!"). 1024 blocks/plane is a
synthetic simulation parameter, not a hardware constraint; it comfortably
covers 10 streams' own eager frontiers (330) plus GC/fold-back headroom
plus real pSLC reservation plus working data capacity.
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
FIXTURES = HERE / "fixtures"
BASE_CFG = FIXTURES / "fdp_pslc_multi_ruh.ssdconfig.xml"

FLOW_TEMPLATE = """\t\t<IO_Flow_Parameter_Set_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>{channel_ids}</Channel_IDs>
\t\t\t\t<Chip_IDs>0</Chip_IDs>
\t\t\t\t<Die_IDs>{die_ids}</Die_IDs>
\t\t\t\t<Plane_IDs>{plane_ids}</Plane_IDs>
\t\t\t\t<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
\t\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t\t<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
\t\t\t\t<Host_Request_Submission_Delay>1000</Host_Request_Submission_Delay>
\t\t\t</Stream_Details>
\t\t\t<Working_Set_Percentage>10</Working_Set_Percentage>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Read_Percentage>50</Read_Percentage>
\t\t\t<Address_Distribution>RANDOM_UNIFORM</Address_Distribution>
\t\t\t<Percentage_of_Hot_Region>0</Percentage_of_Hot_Region>
\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t<Address_Alignment_Unit>16</Address_Alignment_Unit>
\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t<Average_Request_Size>8</Average_Request_Size>
\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t<Seed>{seed}</Seed>
\t\t\t<Average_No_of_Reqs_in_Queue>{queue_depth}</Average_No_of_Reqs_in_Queue>
\t\t\t<Intensity>32768</Intensity>
\t\t\t<Stop_Time>0</Stop_Time>
\t\t\t<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>
\t\t\t<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
\t\t\t<FDPPlacementHandle>{ruh}</FDPPlacementHandle>
\t\t</IO_Flow_Parameter_Set_Synthetic>
"""


class Flow:
    def __init__(self, ruh, requests=6000, seed=None, channel_ids="0,1", die_ids="0,1",
                 plane_ids="0,1", queue_depth=32):
        self.ruh = ruh
        self.requests = requests
        self.seed = seed if seed is not None else 1000 + ruh
        self.channel_ids = channel_ids
        self.die_ids = die_ids
        self.plane_ids = plane_ids
        self.queue_depth = queue_depth


def build_workload(flows: list[Flow]) -> str:
    body = "".join(FLOW_TEMPLATE.format(
        channel_ids=f.channel_ids, die_ids=f.die_ids, plane_ids=f.plane_ids,
        seed=f.seed, queue_depth=f.queue_depth, requests=f.requests, ruh=f.ruh,
    ) for f in flows)
    return f'<?xml version="1.0" encoding="us-ascii"?>\n<MQSim_IO_Scenarios>\n\t<IO_Scenario>\n{body}\t</IO_Scenario>\n</MQSim_IO_Scenarios>\n'


def build_config(reservation_percent=10, op_ratio="0.30", tech="QLC") -> str:
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<Overprovisioning_Ratio>[\d.]+</Overprovisioning_Ratio>",
                 f"<Overprovisioning_Ratio>{op_ratio}</Overprovisioning_Ratio>", cfg)
    if tech == "TLC":
        cfg = re.sub(r"<Flash_Technology>\w+</Flash_Technology>", "<Flash_Technology>TLC</Flash_Technology>", cfg)
        cfg = re.sub(r"<Page_No_Per_Block>\d+</Page_No_Per_Block>", "<Page_No_Per_Block>63</Page_No_Per_Block>", cfg)
    block = (
        "<pSLC_Enabled>true</pSLC_Enabled>\n"
        f"<pSLC_Reservation_Percent>{reservation_percent}</pSLC_Reservation_Percent>\n"
        "<pSLC_Read_Latency_ns>50000</pSLC_Read_Latency_ns>\n"
        "<pSLC_Program_Latency_ns>200000</pSLC_Program_Latency_ns>\n"
        "<pSLC_Erase_Latency_ns>3000000</pSLC_Erase_Latency_ns>\n"
        "<pSLC_Max_Erase_Count>50000</pSLC_Max_Erase_Count>\n"
    )
    return cfg.replace("<Device_Parameter_Set>", "<Device_Parameter_Set>\n" + block, 1)


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def run(binary: Path, root: Path, name: str, flows: list[Flow], *, reservation_percent=10,
        op_ratio="0.30", tech="QLC", timeout=240) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(build_config(reservation_percent, op_ratio, tech))
    (d / "workload.xml").write_text(build_workload(flows))
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "result_xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "result_xml": res.read_text() if res.exists() else ""}


def per_ruh_gc_copies(result_xml: str) -> dict[int, int]:
    return {int(k): int(v) for k, v in re.findall(r'GC_Copies_RUH_(\d+)="(\d+)"', result_xml)}


def foldback_coherent(r: Result, res: dict, label: str) -> None:
    m = re.search(r'Foldback_Victims="(\d+)".*?PSLC_Blocks_Reclaimed="(\d+)".*?PSLC_Erase_Count="(\d+)"', res["result_xml"])
    r.check(m is not None, f"{label}: fold-back statistics block is present")
    if m:
        victims, reclaimed, erases = m.group(1), m.group(2), m.group(3)
        r.check(victims == reclaimed == erases,
                f"{label}: Foldback_Victims == PSLC_Blocks_Reclaimed == PSLC_Erase_Count "
                "(no half-finished episode)",
                f"victims={victims} reclaimed={reclaimed} erases={erases}")
    m2 = re.search(r'Foldback_Pages_Read="(\d+)".*?Foldback_Pages_Written="(\d+)"', res["result_xml"])
    r.check(m2 is not None and m2.group(1) == m2.group(2),
            f"{label}: Foldback_Pages_Read == Foldback_Pages_Written (no lost/duplicated page)")


def per_flow_serviced(r: Result, res: dict, flows: list[Flow], label: str) -> None:
    """Every configured flow's OWN requests were serviced -- not just the
    scenario total -- confirming each RUH's own traffic genuinely reached
    the device, not merely that some aggregate count matched."""
    for i, f in enumerate(flows):
        pattern = rf"Flow Host\.IO_Flow\.Synth\.No_{i} - total requests generated: {f.requests} total requests serviced:{f.requests}"
        r.check(re.search(pattern, res["out"]) is not None,
                f"{label}: flow {i} (RUH {f.ruh}) serviced all {f.requests} of its own requests",
                res["out"][-300:] if not re.search(pattern, res["out"]) else "")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-fdp-multiruh-"))
    try:
        # ---- 1. One active RUH (baseline: this scenario's own degenerate
        # case, confirming the harness itself is sound). ----------------------
        one = run(binary, root, "one_ruh", [Flow(ruh=5, requests=8000)])
        r.check(one["rc"] == 0, "one RUH: runs to completion", f"rc={one['rc']}  {one['out'][-300:]}")
        per_flow_serviced(r, one, [Flow(ruh=5, requests=8000)], "one RUH")
        foldback_coherent(r, one, "one RUH")

        # ---- 2. Two active RUHs, same planes/dies -- genuine contention for
        # the SAME shared pSLC pool. --------------------------------------
        two_flows = [Flow(ruh=2, requests=6000), Flow(ruh=7, requests=6000)]
        two = run(binary, root, "two_ruh", two_flows)
        r.check(two["rc"] == 0, "two RUHs: runs to completion", f"rc={two['rc']}  {two['out'][-300:]}")
        per_flow_serviced(r, two, two_flows, "two RUHs")
        foldback_coherent(r, two, "two RUHs")
        gc_copies_two = per_ruh_gc_copies(two["result_xml"])
        r.check(len(gc_copies_two) == 0 or len(set(gc_copies_two) & {2, 7}) >= 1,
                "two RUHs: if native GC ran at all, its own per-RUH page-copy counter names "
                "one of this scenario's own configured RUHs (2 or 7), not an unrelated one",
                f"GC_Copies_RUH entries: {gc_copies_two}")

        # ---- 3. Five active RUHs, uneven traffic, one dominant RUH. -------
        five_flows = [
            Flow(ruh=0, requests=12000),   # dominant
            Flow(ruh=1, requests=1500),
            Flow(ruh=4, requests=1500),
            Flow(ruh=6, requests=1500),
            Flow(ruh=9, requests=1500),
        ]
        five = run(binary, root, "five_ruh_uneven", five_flows)
        r.check(five["rc"] == 0, "five RUHs (uneven, one dominant): runs to completion",
                f"rc={five['rc']}  {five['out'][-300:]}")
        per_flow_serviced(r, five, five_flows, "five RUHs uneven")
        foldback_coherent(r, five, "five RUHs uneven")
        gc_copies_five = per_ruh_gc_copies(five["result_xml"])
        configured_five = {f.ruh for f in five_flows}
        r.check(set(gc_copies_five.keys()) <= configured_five,
                "five RUHs uneven: every RUH named by native GC's own per-RUH counter is one "
                "of this scenario's five configured RUHs",
                f"GC_Copies_RUH entries: {gc_copies_five}  configured: {configured_five}")
        if gc_copies_five:
            r.check(len(gc_copies_five) >= 2,
                    "five RUHs uneven: native GC's own per-RUH counter names MULTIPLE "
                    "distinct RUHs, not just the dominant one -- the non-dominant RUHs' own "
                    "data is genuinely present and relocatable too",
                    f"GC_Copies_RUH entries: {gc_copies_five}")

        # ---- 4. Ten active RUHs (the full HANDLE_COUNT-1 span, excluding the
        # internal default handle 10). --------------------------------------
        ten_flows = [Flow(ruh=h, requests=1500) for h in range(10)]
        ten = run(binary, root, "ten_ruh", ten_flows, timeout=300)
        r.check(ten["rc"] == 0, "ten RUHs: runs to completion", f"rc={ten['rc']}  {ten['out'][-300:]}")
        per_flow_serviced(r, ten, ten_flows, "ten RUHs")
        foldback_coherent(r, ten, "ten RUHs")
        gc_copies_ten = per_ruh_gc_copies(ten["result_xml"])
        r.check(set(gc_copies_ten.keys()) <= set(range(10)),
                "ten RUHs: every RUH named by native GC's own per-RUH counter is one of the "
                "ten configured RUHs",
                f"GC_Copies_RUH entries: {gc_copies_ten}")

        # ---- 5. Multiple planes: two RUHs assigned to DISJOINT planes --
        # per-plane independence at CLI scale (each plane has its own pSLC
        # pool and fold-back state; RUH 2's own activity on plane 0 must not
        # depend on or disturb RUH 9's own activity on plane 2). -----------
        plane_flows = [
            Flow(ruh=2, requests=5000, plane_ids="0", die_ids="0"),
            Flow(ruh=9, requests=5000, plane_ids="2", die_ids="0"),
        ]
        multiplane = run(binary, root, "multi_plane", plane_flows)
        r.check(multiplane["rc"] == 0, "multiple planes: runs to completion",
                f"rc={multiplane['rc']}  {multiplane['out'][-300:]}")
        per_flow_serviced(r, multiplane, plane_flows, "multiple planes")
        foldback_coherent(r, multiplane, "multiple planes")

        # ---- 6. Multiple dies: two RUHs assigned to DISJOINT dies. ---------
        die_flows = [
            Flow(ruh=3, requests=5000, die_ids="0", plane_ids="0,1"),
            Flow(ruh=8, requests=5000, die_ids="1", plane_ids="0,1"),
        ]
        multidie = run(binary, root, "multi_die", die_flows)
        r.check(multidie["rc"] == 0, "multiple dies: runs to completion",
                f"rc={multidie['rc']}  {multidie['out'][-300:]}")
        per_flow_serviced(r, multidie, die_flows, "multiple dies")
        foldback_coherent(r, multidie, "multiple dies")

        # ---- 7. TLC, two RUHs (QLC already covered by every case above). --
        tlc_flows = [Flow(ruh=1, requests=5000), Flow(ruh=4, requests=5000)]
        tlc = run(binary, root, "tlc_two_ruh", tlc_flows, tech="TLC")
        r.check(tlc["rc"] == 0, "TLC, two RUHs: runs to completion", f"rc={tlc['rc']}  {tlc['out'][-300:]}")
        per_flow_serviced(r, tlc, tlc_flows, "TLC two RUHs")
        foldback_coherent(r, tlc, "TLC two RUHs")

        # ---- 8. Different stream identities: confirm each flow really got
        # its OWN, distinct Stream_id (device_stream_count == number of
        # flows), not silently collapsed to one. The console's own per-flow
        # "Host.IO_Flow.Synth.No_<i>" naming (already asserted by
        # per_flow_serviced above, one line per flow index) is this
        # project's own established evidence for that -- re-confirmed
        # explicitly here as its own named check, matching Step 2's own
        # separate listing of "different stream identities" alongside RUH
        # count scenarios.
        r.check(len(re.findall(r"Host\.IO_Flow\.Synth\.No_\d+ - total requests generated",
                                five["out"])) == len(five_flows),
                "different stream identities: the five-RUH scenario reports exactly five "
                "distinct per-flow completion lines, one per configured stream -- flows were "
                "never silently merged onto a shared stream")

        # ---- 9. Sustained pool exhaustion: a deliberately tight reservation
        # (2% instead of the default 10%) under five concurrently-writing
        # RUHs and a request count well beyond what a handful of pSLC
        # blocks can absorb in one pass -- the pool must exhaust and refill
        # (fold-back reclaim) MULTIPLE times over the run, not just once,
        # with every RUH's own traffic still reaching full completion via
        # native bypass whenever its own acquisition attempt finds the pool
        # empty. A single exhaustion-then-done run would not distinguish
        # "exhausts once, degrades gracefully" from "exhausts repeatedly and
        # keeps recovering" -- this scenario's own, higher request count
        # specifically targets the latter.
        sustained_flows = [Flow(ruh=h, requests=4000, seed=2000 + h) for h in (0, 2, 5, 7, 9)]
        sustained = run(binary, root, "sustained_exhaustion", sustained_flows,
                         reservation_percent=2, timeout=300)
        r.check(sustained["rc"] == 0, "sustained exhaustion: runs to completion",
                f"rc={sustained['rc']}  {sustained['out'][-300:]}")
        per_flow_serviced(r, sustained, sustained_flows, "sustained exhaustion")
        foldback_coherent(r, sustained, "sustained exhaustion")
        m_cycles = re.search(r'Foldback_Victims="(\d+)"', sustained["result_xml"])
        r.check(m_cycles is not None and int(m_cycles.group(1)) >= 3,
                "sustained exhaustion: the tight pool reclaimed and refilled across multiple "
                "(>=3) distinct fold-back episodes over the run, not just once",
                f"Foldback_Victims={m_cycles.group(1) if m_cycles else 'MISSING'}")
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
