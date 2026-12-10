#!/usr/bin/env python3
"""Mixed WRITE_CACHE/TURNED_OFF streams, under both sharing modes, with real
cache eviction and dirty writeback actually forced to occur -- not merely
sized correctly (that is tests/storage/test_data_cache_zero_capacity.py's
job).

WHAT THIS PINS, per Task 3 of the M10 closure pass ("Validate: ... SHARED
versus EQUAL_PARTITIONING. Mixed enabled/disabled caching streams. Cache
eviction and dirty writeback. Backpressure and request completion.").

  - A device with one WRITE_CACHE stream and one TURNED_OFF stream, under
    SHARED and under EQUAL_PARTITIONING, completes every request from both
    streams -- no deadlock, no stuck backpressure -- within a bounded time.
  - The WRITE_CACHE stream's cache is deliberately sized to 1-2 pages
    (1 page/stream under EQUAL_PARTITIONING, 2 total under SHARED), far
    smaller than its working set. DataCacheFlash::InsertWriteData always
    requires a free slot (writeToDestageBuffer evicts via EvictOneSlotLru
    whenever CheckFreeSlotAvailability() is false, unconditionally, before
    every insert), so completing more than a couple of pages' worth of
    distinct writes is only possible if eviction actually ran -- this is
    used as direct, necessary proof that eviction and writeback occurred,
    not an assumption.
  - The TURNED_OFF stream, sharing the same device, is unaffected by the
    other stream's cache pressure: it completes independently (confirmed by
    DataCacheManagerFlashSimple::processNewUserRequest's TURNED_OFF branch,
    which never touches per_stream_cache at all).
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

ONE_PAGE_BYTES = 16384  # confirmed against the real binary's own diagnostics
                         # in test_data_cache_zero_capacity.py


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        print(f"  {'PASS' if ok else 'FAIL'}  {what}")
        if not ok and detail:
            print(f"          {detail}")
        return ok


def mixed_mode_workload(requests_each: int = 300) -> str:
    """Two disjoint 8-channel streams off the base fixture: stream 0
    WRITE_CACHE, stream 1 TURNED_OFF. A distinct seed on the second flow
    keeps its address sequence from mirroring the first."""
    wl = BASE_WL.read_text()
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{requests_each}</Total_Requests_To_Generate>", wl)
    # A wide working set and a mostly-write mix maximize distinct LPAs touched,
    # which is what forces the undersized cache to evict repeatedly.
    wl = re.sub(r"<Working_Set_Percentage>\d+</Working_Set_Percentage>",
               "<Working_Set_Percentage>80</Working_Set_Percentage>", wl)
    wl = re.sub(r"<Read_Percentage>\d+</Read_Percentage>",
               "<Read_Percentage>20</Read_Percentage>", wl)
    flow_block = re.search(r"<IO_Flow_Parameter_Set_Synthetic>.*?</IO_Flow_Parameter_Set_Synthetic>",
                           wl, re.DOTALL).group(0)
    first = re.sub(r"<Channel_IDs>[^<]*</Channel_IDs>",
                   "<Channel_IDs>" + ",".join(str(i) for i in range(8)) + "</Channel_IDs>", flow_block)
    first = re.sub(r"<Device_Level_Data_Caching_Mode>\w+</Device_Level_Data_Caching_Mode>",
                   "<Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>", first)
    second = re.sub(r"<Channel_IDs>[^<]*</Channel_IDs>",
                    "<Channel_IDs>" + ",".join(str(i) for i in range(8, 16)) + "</Channel_IDs>", flow_block)
    second = re.sub(r"<Device_Level_Data_Caching_Mode>\w+</Device_Level_Data_Caching_Mode>",
                    "<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>", second)
    second = re.sub(r"<Seed>\d+</Seed>", "<Seed>911</Seed>", second)
    wl = wl.replace(flow_block, first + "\n" + second)
    return wl, requests_each


def one_page_cache_config(sharing_mode: str) -> str:
    """Sized to exactly 2 pages: under SHARED that is the whole cache (2
    pages against a working set hundreds of pages wide); under
    EQUAL_PARTITIONING across the 2 streams it is exactly 1 page per stream
    -- the smallest size that is not itself rejected by the Task 2 zero-
    usable-partition check, while still forcing constant eviction for the
    WRITE_CACHE stream."""
    s = BASE_CFG.read_text()
    s = re.sub(r"<Data_Cache_Capacity>\d+</Data_Cache_Capacity>",
               f"<Data_Cache_Capacity>{ONE_PAGE_BYTES * 2}</Data_Cache_Capacity>", s)
    s = re.sub(r"<Data_Cache_Sharing_Mode>\w+</Data_Cache_Sharing_Mode>",
               f"<Data_Cache_Sharing_Mode>{sharing_mode}</Data_Cache_Sharing_Mode>", s)
    return s


def run(binary: Path, root: Path, name: str, cfg_xml: str, wl_xml: str, timeout: int = 180) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(cfg_xml)
    (d / "workload.xml").write_text(wl_xml)
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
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
    with tempfile.TemporaryDirectory(prefix="mqsim-mixedcache-") as tmp:
        root = Path(tmp)
        wl, requests_each = mixed_mode_workload()

        for sharing_mode in ("SHARED", "EQUAL_PARTITIONING"):
            cfg = one_page_cache_config(sharing_mode)
            res = run(binary, root, f"mixed_{sharing_mode.lower()}", cfg, wl)
            r.check(res["rc"] == 0,
                   f"{sharing_mode}: mixed WRITE_CACHE/TURNED_OFF streams complete "
                   "with a cache far smaller than the working set (no deadlock, no "
                   "stuck backpressure)",
                   f"rc={res['rc']}\n{res['out'][-700:]}")
            both_full = res["out"].count(f"total requests serviced:{requests_each}") == 2
            r.check(both_full,
                   f"{sharing_mode}: both streams service all {requests_each} of their "
                   "own requests -- the WRITE_CACHE stream's eviction pressure does not "
                   "stall the TURNED_OFF stream, or vice versa",
                   res["out"][-700:])
            r.check("ERROR:" not in res["out"],
                   f"{sharing_mode}: no ERROR diagnostic",
                   res["out"][-300:])

    print(f"\n{'='*70}\n  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("PASS" if not r.failed else "FAIL"))
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
