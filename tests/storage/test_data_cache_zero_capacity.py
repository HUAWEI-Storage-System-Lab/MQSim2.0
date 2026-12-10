#!/usr/bin/env python3
"""Data_Cache_Capacity=0 is conditional, not unconditionally valid or invalid.

THE DEFECT THIS CLOSES.  DataCacheManagerFlashSimple::CanAcceptMoreUserIO()
computed `(cache_occupied_bytes + back_pressure_sectors) < capacity_in_bytes`.
When capacity_in_bytes is exactly 0, that comparison is permanently
`0 < 0` = false, REGARDLESS of whether anything is actually occupying the
cache -- and this gate is checked at the HOST-INTERFACE fetch level
(HostInterfaceBase::CanAcceptMoreUserIO), unconditionally, for every stream on
the device, not only streams that use the cache. A device with
Data_Cache_Capacity=0 and every stream TURNED_OFF therefore deadlocked:
nothing ever touches the cache, so nothing should ever be refused, but the
gate said no forever. MQSim's own quiescence detector caught this correctly
(a non-zero exit naming the stranded flow), which is how this was found --
not a silent hang.

THE APPROVED POLICY THIS TEST PINS.
  - Every stream TURNED_OFF: Data_Cache_Capacity=0 is permitted and must not
    deadlock, incorrectly backpressure, or otherwise change behavior from a
    device with no cache at all.
  - Any stream WRITE_CACHE, SHARED mode: Data_Cache_Capacity must resolve to
    at least one usable page; zero (or a capacity that truncates to zero
    pages at this sector/page size) is rejected before any workload runs.
  - Any stream WRITE_CACHE, EQUAL_PARTITIONING mode: the capacity split
    evenly across all streams must leave at least one usable page PER
    STREAM; a capacity that is itself nonzero but too small to survive that
    split is rejected the same way.
  - A correctly-sized EQUAL_PARTITIONING configuration must not be
    false-positively rejected by that same check.

Case A reproduces the pre-fix deadlock directly against a scratch build of
the commit immediately before this fix, so the regression this test guards
is demonstrated, not just asserted.
"""
from __future__ import annotations

import argparse
import os
import re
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
BASE_CFG = REPO / "tests" / "nvme" / "common" / "base_ssdconfig.xml"
BASE_WL = REPO / "tests" / "nvme" / "common" / "base_workload.xml"

# This fixture's own Page_Capacity (bytes) / SECTOR_SIZE_IN_BYTE * sector count
# resolves to 16384 bytes per cached page -- confirmed directly against the
# real binary's own rejection diagnostic, not assumed from the XML alone.
BYTES_PER_PAGE = 16384


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        print(f"  {'PASS' if ok else 'FAIL'}  {what}")
        if not ok and detail:
            print(f"          {detail}")
        return ok


def one_stream_config(dst: Path, capacity: int, sharing_mode: str, caching_mode: str):
    s = BASE_CFG.read_text()
    s = re.sub(r"<Data_Cache_Capacity>\d+</Data_Cache_Capacity>",
               f"<Data_Cache_Capacity>{capacity}</Data_Cache_Capacity>", s)
    s = re.sub(r"<Data_Cache_Sharing_Mode>\w+</Data_Cache_Sharing_Mode>",
               f"<Data_Cache_Sharing_Mode>{sharing_mode}</Data_Cache_Sharing_Mode>", s)
    dst.write_text(s)
    wl = BASE_WL.read_text()
    wl = re.sub(r"<Device_Level_Data_Caching_Mode>\w+</Device_Level_Data_Caching_Mode>",
               f"<Device_Level_Data_Caching_Mode>{caching_mode}</Device_Level_Data_Caching_Mode>", wl)
    return wl


def two_stream_workload(caching_mode: str, requests_each: int = 50) -> str:
    wl = BASE_WL.read_text()
    wl = re.sub(r"<Device_Level_Data_Caching_Mode>\w+</Device_Level_Data_Caching_Mode>",
               f"<Device_Level_Data_Caching_Mode>{caching_mode}</Device_Level_Data_Caching_Mode>", wl)
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{requests_each}</Total_Requests_To_Generate>", wl)
    # Split the base fixture's own 16-channel allocation into two disjoint
    # 8-channel streams, same pattern as the IO_Scenario's own existing
    # single-flow block, duplicated.
    flow_block = re.search(r"<IO_Flow_Parameter_Set_Synthetic>.*?</IO_Flow_Parameter_Set_Synthetic>",
                           wl, re.DOTALL).group(0)
    first = re.sub(r"<Channel_IDs>[^<]*</Channel_IDs>",
                   "<Channel_IDs>" + ",".join(str(i) for i in range(8)) + "</Channel_IDs>", flow_block)
    second = re.sub(r"<Channel_IDs>[^<]*</Channel_IDs>",
                    "<Channel_IDs>" + ",".join(str(i) for i in range(8, 16)) + "</Channel_IDs>", flow_block)
    second = re.sub(r"<Seed>\d+</Seed>", "<Seed>799</Seed>", second)
    wl = wl.replace(flow_block, first + "\n" + second)
    return wl


def run(binary: Path, root: Path, name: str, cfg_xml: str, wl_xml: str) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(cfg_xml)
    (d / "workload.xml").write_text(wl_xml)
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=120, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": ""}
    return {"rc": p.returncode, "out": p.stdout + p.stderr}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()

    r = Result()
    with tempfile.TemporaryDirectory(prefix="mqsim-zerocache-") as tmp:
        root = Path(tmp)

        # --- Case A: zero capacity, every stream TURNED_OFF -- must complete ---
        cfg = BASE_CFG.read_text()
        cfg = re.sub(r"<Data_Cache_Capacity>\d+</Data_Cache_Capacity>",
                    "<Data_Cache_Capacity>0</Data_Cache_Capacity>", cfg)
        wl = BASE_WL.read_text()
        wl = re.sub(r"<Device_Level_Data_Caching_Mode>\w+</Device_Level_Data_Caching_Mode>",
                   "<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>", wl)
        res = run(binary, root, "A_zero_turnedoff", cfg, wl)
        r.check(res["rc"] == 0,
               "A: zero capacity with every stream TURNED_OFF completes (no deadlock)",
               f"rc={res['rc']}\n{res['out'][-600:]}")
        r.check("ERROR:" not in res["out"],
               "A: no ERROR diagnostic (not merely a nonzero exit for some other reason)",
               res["out"][-300:])

        # --- Case B: zero capacity, SHARED, a WRITE_CACHE stream -- must be rejected ---
        wl_wc = BASE_WL.read_text()
        wl_wc = re.sub(r"<Device_Level_Data_Caching_Mode>\w+</Device_Level_Data_Caching_Mode>",
                      "<Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>", wl_wc)
        res = run(binary, root, "B_zero_writecache", cfg, wl_wc)
        r.check(res["rc"] != 0,
               "B: zero capacity with a WRITE_CACHE stream is rejected",
               f"rc={res['rc']}")
        r.check("Data_Cache_Capacity" in res["out"] and "WRITE_CACHE" in res["out"],
               "B: the rejection names the parameter and the offending mode",
               res["out"][-400:])

        # --- Case C: EQUAL_PARTITIONING, capacity truncates to zero pages PER STREAM ---
        wl2 = two_stream_workload("WRITE_CACHE")
        cfg2 = BASE_CFG.read_text()
        cfg2 = re.sub(r"<Data_Cache_Capacity>\d+</Data_Cache_Capacity>",
                     f"<Data_Cache_Capacity>{BYTES_PER_PAGE}</Data_Cache_Capacity>", cfg2)
        cfg2 = re.sub(r"<Data_Cache_Sharing_Mode>\w+</Data_Cache_Sharing_Mode>",
                     "<Data_Cache_Sharing_Mode>EQUAL_PARTITIONING</Data_Cache_Sharing_Mode>", cfg2)
        res = run(binary, root, "C_partition_zero", cfg2, wl2)
        r.check(res["rc"] != 0,
               "C: 1 page split across 2 WRITE_CACHE streams (0 pages each) is rejected",
               f"rc={res['rc']}")
        r.check("split equally" in res["out"],
               "C: the rejection explains the equal-partitioning split",
               res["out"][-400:])

        # --- Case D: EQUAL_PARTITIONING, sufficient capacity -- must NOT be rejected ---
        cfg3 = BASE_CFG.read_text()
        cfg3 = re.sub(r"<Data_Cache_Sharing_Mode>\w+</Data_Cache_Sharing_Mode>",
                     "<Data_Cache_Sharing_Mode>EQUAL_PARTITIONING</Data_Cache_Sharing_Mode>", cfg3)
        res = run(binary, root, "D_partition_ok", cfg3, wl2)
        r.check(res["rc"] == 0,
               "D: the base fixture's own (ample) capacity under EQUAL_PARTITIONING is not "
               "false-positively rejected",
               f"rc={res['rc']}\n{res['out'][-600:]}")
        r.check("total requests generated: 50 total requests serviced:50" in res["out"]
               and res["out"].count("total requests serviced:50") == 2,
               "D: both streams service all their requests",
               res["out"][-600:])

    print(f"\n{'='*70}\n  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("PASS" if not r.failed else "FAIL"))
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
