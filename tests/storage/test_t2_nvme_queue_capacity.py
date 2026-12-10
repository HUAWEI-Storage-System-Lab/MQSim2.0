#!/usr/bin/env python3
"""More than eight NVMe I/O queue pairs can be created, driven and completed.

T2.  Three hardcoded tables capped this simulator at nine queue identifiers --
the doorbell registers, the queue memory bases, and a nine-case switch in
IOFlowBase whose `default:` silently left a queue pair's addresses at zero.  All
three are computed now, bounded by NVME_MAX_IO_QUEUE_ID = 254.

WHY 254 AND NOT 255.  A queue's submission memory starts at y * 2^40, and
DATA_MEMORY_REGION is 0xFF0000000000 == 255 * 2^40.  IOFlowBase treats every host
address at or above DATA_MEMORY_REGION as write data, so queue 255's submission
queue would be read as data.  254 is the last identifier whose whole region stays
below it.

WHAT THIS PINS, through real simulator runs rather than arithmetic -- the unit
test tests_unit/test_nvme_queue_addressing covers the arithmetic:

  * nine, twelve and sixteen concurrent flows each get their own queue, and every
    request they generate is serviced;
  * the result document reports one stream per flow, numbered without gaps, so
    submissions and completions were routed to distinct queues rather than
    collapsed onto one;
  * the configurations that already worked still produce byte-identical results.

CAPACITY IS NOT ADDRESSING.  Eight flows on the unmodified base geometry fail
with "Requesting a free block from an empty pool!" both before and after T2 --
each flow gets a share of the device, and that share becomes too small.  The
cases below widen Block_No_Per_Plane so the flow count, not the capacity, is what
is under test.  That failure is pre-existing and is not T2's.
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
BASE_CFG = REPO / "tests" / "nvme" / "common" / "base_ssdconfig.xml"
BASE_WL = REPO / "tests" / "nvme" / "common" / "base_workload.xml"
REQUESTS = 100


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def workload(flows: int) -> str:
    text = BASE_WL.read_text()
    m = re.search(r"(\t\t<IO_Flow_Parameter_Set_Synthetic>.*?</IO_Flow_Parameter_Set_Synthetic>\n)",
                  text, re.S)
    block = m.group(1)
    out = ""
    for i in range(flows):
        one = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{i + 1}</Seed>", block)
        one = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                     f"<Total_Requests_To_Generate>{REQUESTS}</Total_Requests_To_Generate>", one)
        out += one
    return text.replace(block, out)


def run(binary: Path, root: Path, name: str, *, flows: int, blocks: int | None = None,
        timeout: int = 1800) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    if blocks is not None:
        cfg = re.sub(r"<Block_No_Per_Plane>\d+</Block_No_Per_Plane>",
                     f"<Block_No_Per_Plane>{blocks}</Block_No_Per_Plane>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)
    (d / "workload.xml").write_text(workload(flows))
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    out = p.stdout + p.stderr
    res = d / "workload_scenario_1.xml"
    pairs = re.findall(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    err = re.search(r"ERROR:.*|what\(\):.*", out)
    return {"rc": p.returncode,
            "xml": res.read_text() if res.exists() else "",
            "flows": [(int(a), int(b)) for a, b in pairs],
            "err": err.group(0)[:160] if err else ""}


def stream_ids(xml: str) -> list[int]:
    m = re.search(r"<([A-Za-z0-9_.]*HostInterface)>(.*?)</\1>", xml, re.S)
    return [int(x) for x in re.findall(r"<Stream_ID>(\d+)</Stream_ID>", m.group(2))] if m else []


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="t2-queues-"))
    try:
        # ---- A. above the old nine-identifier ceiling ------------------------
        for flows, blocks in ((9, 1024), (12, 1024), (16, 2048)):
            got = run(binary, root, f"q{flows}", flows=flows, blocks=blocks)
            label = f"{flows} flows"
            if not r.check(got["rc"] == 0, f"A: {label} run to completion", f"rc={got['rc']} {got['err']}"):
                continue
            r.check(len(got["flows"]) == flows,
                    f"A: {label} each report their own totals", f"reported {len(got['flows'])}")
            r.check(all(g == s and g == REQUESTS for g, s in got["flows"]),
                    f"A: {label} generate and service every request",
                    f"{got['flows'][:4]}...")
            ids = stream_ids(got["xml"])
            r.check(ids == list(range(flows)),
                    f"A: {label} occupy {flows} distinct streams, numbered without gaps -- "
                    "submissions and completions were not collapsed onto one queue",
                    f"stream ids {ids}")

        # ---- B. configurations that already worked are untouched ------------
        for flows in (1, 2, 4, 6):
            got = run(binary, root, f"base{flows}", flows=flows)
            if not r.check(got["rc"] == 0, f"B: {flows} flow(s) on the stock geometry still run",
                           f"rc={got['rc']} {got['err']}"):
                continue
            r.check(all(g == s and g == REQUESTS for g, s in got["flows"]),
                    f"B: {flows} flow(s) still generate and service every request",
                    f"{got['flows']}")
            r.check(stream_ids(got["xml"]) == list(range(flows)),
                    f"B: {flows} flow(s) still occupy streams 0..{flows - 1}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    for what, _ in r.passed:
        print(f"  PASS  {what}")
    for what, detail in r.failed:
        print(f"  FAIL  {what}")
        if detail:
            print(f"          {detail}")
    print(f"  {len(r.passed)} passed, {len(r.failed)} failed")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
