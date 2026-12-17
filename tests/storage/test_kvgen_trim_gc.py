#!/usr/bin/env python3
"""KvGen deallocates reach the FTL: evicted chunks become invalid and GC never copies them.

WHAT IS CHECKED, END TO END.  A KvGen flow writes many more KV chunks than the
device can hold, and its cache evicts them.  Each evicted chunk is deallocated
on the device (Trim_On_Evict, the default).  If the deallocate really invalidates
the chunk's physical page, garbage collection reclaims those pages without
copying anything and the run completes; if it did not, the FTL would still hold
every evicted chunk as valid data.

  arm TRIM     the default.  Every eviction becomes a deallocate, every
               deallocate completes, the run writes ~3x the device's physical
               capacity, GC runs, and GC copies exactly zero pages (WAF 1.000).
  arm CONTROL  identical except <Trim_On_Evict>false</Trim_On_Evict>.  The same
               evicted chunks stay valid in the FTL, so GC finds no block with
               anything to reclaim, and the device stops accepting writes before
               it has written one device's worth of pages (the capacity stall of
               docs/SUPPORT_AND_LIMITATIONS.md item 11).
  arm SPLIT    a chunk of 147,456 sectors is longer than one NVMe deallocate can
               name (65,535, the 16-bit NLB field), so each evicted chunk becomes
               exactly three device commands: 65,535 + 65,535 + 16,386.

One chunk is one flash page (Block_Tokens 32 x Bytes_Per_Token 512 = 16 KiB =
Page_Capacity) and Alloc_Granularity is a page, so a deallocate never names part
of a page.  GREEDY victim selection keeps the arms independent of RGA's sampling.

The trace-flow counterpart (TRIM M in test_nvme_trim.py) checks the FTL alone
with hand-written deallocates; this file checks the path a KvGen eviction takes.
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import re
import shutil
import sys
import tempfile
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
NLB_MAX = 65535

# The GC arms: 400 requests x 64 unique one-page chunks = 25,600 page writes on a
# device of 8,192 physical pages, with a cache of 0.02 GB (~1,220 chunks) above it.
REQUESTS, CHUNKS = 400, 64
PHYSICAL_PAGES = 1 * 1 * 1 * 2 * 64 * 64          # ch x chip x die x plane x blocks x pages


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def field(xml, tag):
    m = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", xml or "")
    return m.group(1) if m else None


def attr(xml, name):
    m = re.search(name + r'="([^"]*)"', xml or "")
    return m.group(1) if m else None


def num(v, default=-1):
    try:
        return int(float(v))
    except (TypeError, ValueError):
        return default


def gc_device(path: Path) -> None:
    s = (REPO / "tests" / "storage" / "fixtures" / "gc_pressure.ssdconfig.xml").read_text()
    for k, v in (("Flash_Channel_Count", 1), ("Chip_No_Per_Channel", 1),
                 ("Die_No_Per_Chip", 1), ("Plane_No_Per_Die", 2),
                 ("NVMeFDPEnabled", "false"), ("GC_Block_Selection_Policy", "GREEDY"),
                 ("Static_Wearleveling_Enabled", "false")):
        s, n = re.subn(rf"<{k}>[^<]*</{k}>", f"<{k}>{v}</{k}>", s)
        assert n == 1, k
    path.write_text(s)


def gc_trace(path: Path) -> None:
    with path.open("w") as f:
        for i in range(REQUESTS):
            ids = list(range(i * CHUNKS, (i + 1) * CHUNKS))
            f.write(json.dumps({"timestamp": i * 0.02, "input_length": 32 * CHUNKS,
                                "output_length": 0, "hash_ids": ids}) + "\n")


def kvgen_workload(trace: str, *, planes: str, trim: bool | None, block_tokens: int,
                   bytes_per_token: int | None, retain_gb: float, alloc: int,
                   limit: int = 0, caching: str = "TURNED_OFF",
                   channels: str = "0", chips: str = "0", dies: str = "0") -> str:
    extra = ""
    if bytes_per_token:
        extra += f"\n\t\t\t<Bytes_Per_Token>{bytes_per_token}</Bytes_Per_Token>"
    if limit:
        extra += f"\n\t\t\t<Limit>{limit}</Limit>"
    if trim is not None:
        extra += f"\n\t\t\t<Trim_On_Evict>{'true' if trim else 'false'}</Trim_On_Evict>"
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_KvGen>
			<Priority_Class>HIGH</Priority_Class>
			<Stream_Details>
				<Device_Level_Data_Caching_Mode>{caching}</Device_Level_Data_Caching_Mode>
				<Channel_IDs>{channels}</Channel_IDs><Chip_IDs>{chips}</Chip_IDs>
				<Die_IDs>{dies}</Die_IDs><Plane_IDs>{planes}</Plane_IDs>
				<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
				<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
				<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
				<Host_Request_Submission_Delay>1000</Host_Request_Submission_Delay>
			</Stream_Details>
			<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
			<FDPPlacementHandle>0</FDPPlacementHandle>
			<Trace>{trace}</Trace>
			<Trace_Format>MOONCAKE</Trace_Format>
			<Block_Tokens>{block_tokens}</Block_Tokens>
			<Time_Scale>1.0</Time_Scale>
			<Retain_GB>{retain_gb}</Retain_GB>
			<Eviction>LRU</Eviction>
			<Alloc_Granularity>{alloc}</Alloc_Granularity>
			<Max_IO_Sectors>1024</Max_IO_Sectors>
			<Fs_Model>none</Fs_Model>
			<Max_Concurrent_Requests>4</Max_Concurrent_Requests>{extra}
		</IO_Flow_Parameter_Set_KvGen>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def run(binary: Path, d: Path, name: str) -> dict:
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d,
                        timeout=1800, label=f"{Path(__file__).stem}:{name}:run")
    res = d / "workload_scenario_1.xml"
    out = (p.stdout or "") + (p.stderr or "")
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    return {"rc": p.returncode, "out": out, "xml": res.read_text() if res.exists() else "",
            "gen": int(m.group(1)) if m else -1, "serv": int(m.group(2)) if m else -2}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-kvgen-trim-gc-"))
    try:
        # ---- TRIM and CONTROL ------------------------------------------------
        arms = {}
        for name, trim in (("trim", None), ("control", False)):
            d = root / name
            d.mkdir()
            gc_device(d / "ssdconfig.xml")
            gc_trace(d / "t.jsonl")
            (d / "workload.xml").write_text(kvgen_workload(
                "t.jsonl", planes="0,1", trim=trim, block_tokens=32, bytes_per_token=512,
                retain_gb=0.02, alloc=16384))
            arms[name] = run(binary, d, name)

        t = arms["trim"]
        x = t["xml"]
        writes = REQUESTS * CHUNKS
        evicted = num(field(x, "Blocks_Evicted"))
        user_pg = num(attr(x, "Issued_UserIO_Flash_Program_Transaction"))
        gc_pg = num(attr(x, "Issued_GC_Flash_Program_Transaction"))
        gc_runs = num(attr(x, "Total_GC_Executions"))
        r.check(t["rc"] == 0 and t["gen"] == t["serv"],
                "TRIM: the run completes and every host command is serviced",
                f"rc={t['rc']} generated={t['gen']} serviced={t['serv']}")
        r.check(num(field(x, "Ops_Submitted")) == writes and num(field(x, "Ops_Completed")) == writes,
                f"TRIM: all {writes} chunk writes are submitted and completed",
                f"{field(x, 'Ops_Submitted')}/{field(x, 'Ops_Completed')}")
        r.check(evicted > writes // 2,
                "TRIM: the cache evicts most of what it writes (the premise of the test)",
                f"Blocks_Evicted={evicted}")
        r.check(num(field(x, "Trim_Requested")) == evicted,
                "TRIM: every evicted chunk is deallocated", f"{field(x, 'Trim_Requested')} vs {evicted}")
        r.check(num(field(x, "Trim_Issued")) == evicted and num(field(x, "Trim_Split")) == 0,
                "TRIM: a one-page chunk is one deallocate command, never split",
                f"issued={field(x, 'Trim_Issued')} split={field(x, 'Trim_Split')}")
        r.check(num(field(x, "Trim_Completed")) == evicted,
                "TRIM: every deallocate completes", f"{field(x, 'Trim_Completed')} vs {evicted}")
        r.check(num(field(x, "Request_Count")) == writes + evicted
                and num(field(x, "Write_Request_Count")) == writes
                and num(field(x, "Read_Request_Count")) == 0,
                "TRIM: Request_Count counts the deallocates; the write counter does not",
                f"Request_Count={field(x, 'Request_Count')} Write={field(x, 'Write_Request_Count')}")
        r.check(user_pg == writes and writes > 3 * PHYSICAL_PAGES,
                "TRIM: the device programs every chunk, about three times its own physical "
                "capacity", f"programs={user_pg} physical pages={PHYSICAL_PAGES}")
        r.check(gc_runs > 0, "TRIM: garbage collection ran, so the next checks are not vacuous",
                f"Total_GC_Executions={gc_runs}")
        r.check(gc_pg == 0 and float(attr(x, "Average_Page_Movement_For_GC") or "nan") == 0.0,
                "TRIM: GC copied zero pages -- every deallocated page was invalid in the FTL",
                f"GC programs={gc_pg} avg movement={attr(x, 'Average_Page_Movement_For_GC')}")
        if user_pg > 0:
            waf = (user_pg + gc_pg) / user_pg
            r.check(waf == 1.0, "TRIM: write amplification is exactly 1.000", f"WAF={waf:.3f}")

        c = arms["control"]
        cx = c["xml"]
        census = re.search(r"full_with_garbage=(\d+) full_all_valid_no_garbage=(\d+)", c["out"])
        c_pg = num(attr(cx, "Issued_UserIO_Flash_Program_Transaction"))
        r.check(num(field(cx, "Trim_Requested")) == 0 and num(field(cx, "Trim_Issued")) == 0,
                "CONTROL: with Trim_On_Evict=false no deallocate is issued",
                f"requested={field(cx, 'Trim_Requested')} issued={field(cx, 'Trim_Issued')}")
        r.check(c["rc"] != 0 and 0 <= c["serv"] < c["gen"],
                "CONTROL: the same workload without deallocates cannot complete",
                f"rc={c['rc']} generated={c['gen']} serviced={c['serv']}")
        r.check(bool(census) and int(census.group(1)) == 0 and int(census.group(2)) > 0,
                "CONTROL: GC finds no block with an invalid page -- the evicted chunks are "
                "still valid in the FTL", census.group(0) if census else "no block census printed")
        r.check(0 < c_pg < PHYSICAL_PAGES,
                "CONTROL: it stops before writing one device's worth of pages",
                f"programs={c_pg} physical pages={PHYSICAL_PAGES}")

        # ---- SPLIT --------------------------------------------------------------
        # The KV characterization fixture: 512-token chunks of qwen3-8b, 147,456
        # sectors each, on the frozen KV device, with the per-request log on.
        d = root / "split"
        d.mkdir()
        cfg = (REPO / "tests" / "kv" / "ssdconfig-frozen-reference.xml").read_text()
        cfg = cfg.replace("<Enable_ResponseTime_Logging>",
                          "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>\n\t\t\t"
                          "<Enable_ResponseTime_Logging>", 1)
        (d / "ssdconfig.xml").write_text(cfg)
        (d / "workload.xml").write_text(kvgen_workload(
            str(REPO / "tests" / "kvgen" / "traces" / "conversation_trace.jsonl"),
            planes="0,1,2,3", trim=None, block_tokens=512, bytes_per_token=None,
            retain_gb=1.0, alloc=4096, limit=6, caching="WRITE_CACHE",
            channels=",".join(str(i) for i in range(16)), chips="0,1", dies="0,1"))
        s = run(binary, d, "split")
        sx = s["xml"]
        req = num(field(sx, "Trim_Requested"))
        r.check(s["rc"] == 0 and req > 0, "SPLIT: the run completes and evicts",
                f"rc={s['rc']} Trim_Requested={req}")
        r.check(num(field(sx, "Trim_Split")) == req and num(field(sx, "Trim_Issued")) == 3 * req,
                "SPLIT: every 147,456-sector trim becomes exactly three commands",
                f"requested={req} split={field(sx, 'Trim_Split')} issued={field(sx, 'Trim_Issued')}")
        r.check(num(field(sx, "Trim_Completed")) == 3 * req,
                "SPLIT: and all of them complete", f"{field(sx, 'Trim_Completed')}")
        logs = sorted(d.glob("*.requests.csv"))
        sizes = Counter()
        if r.check(len(logs) == 1, "SPLIT: the per-request log is written", str(logs)):
            with logs[0].open() as f:
                rows = [row for row in csv.reader(f) if row and row[-1] == "TRIM"]
            sizes = Counter(int(row[-2]) for row in rows)
        r.check(sizes == Counter({NLB_MAX: 2 * req, 147456 - 2 * NLB_MAX: req}),
                "SPLIT: each command names at most 65,535 sectors and the three cover the "
                "chunk exactly (65,535 + 65,535 + 16,386)", str(dict(sizes)))
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 72)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    print("=" * 72)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}   skipped 0")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
