#!/usr/bin/env python3
"""DPU backend request flow: in-flight window and completion identity.

TWO INVARIANTS, one per DPU residual.

THE IN-FLIGHT WINDOW.  `Queue_Fetch_Size` is the DPU host interface's per-stream
admission window: `InputStreamManagerNVMe` refuses to fetch another submission
queue entry for a stream while that stream already has that many requests in
progress.  It is a *different* quantity from `DPUParameterSet::Backend_Queue_Depth`,
which sizes each backend SSD's own queue pair inside `DeviceManager` - one is
host-facing and per stream, the other is backend-facing and per device.  The
checks below pin the properties that must hold whatever the window is set to: no
request is lost, none is serviced twice, and the run terminates with nothing
outstanding.  A window of 1 is the degenerate case and is tested explicitly,
because it serialises the stream completely and is what the repository's own
ssdconfig.xml configures.

COMPLETION IDENTITY.  A backend completion must be delivered to the host queue
the request arrived on, never to a queue chosen by which backend device served
it.  `SendCompletionQueueElement` sets `cqe->SQ_ID` from `request->streamId`, and
the root complex resolves backend identity separately from
`PCIeMessage::SourceDeviceId` with a bounds check.  The multi-device runs below
would not complete cleanly if a completion were routed by device index: a DPU
serving one host flow has exactly one host node, so any request served by backend
1 or beyond would resolve past the end of that vector, which
`PCIeRootComplex::writeToMemory` now throws on rather than reading.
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
REQUESTS = 600


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def run(binary: Path, root: Path, name: str, devices: int, window: int,
        requests: int = REQUESTS, read_pct: int = 50) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    s = BASE_CFG.read_text()
    s = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
               f"<SSD_Device_Count>{devices}</SSD_Device_Count>", s)
    s = re.sub(r"<StorageType>\w+</StorageType>", "<StorageType>SplitFTLSimple</StorageType>", s)
    s = re.sub(r"<Queue_Fetch_Size>\d+</Queue_Fetch_Size>",
               f"<Queue_Fetch_Size>{window}</Queue_Fetch_Size>", s)
    (d / "ssdconfig.xml").write_text(s)
    w = BASE_WL.read_text()
    w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", w)
    w = re.sub(r"<Read_Percentage>\d+</Read_Percentage>",
               f"<Read_Percentage>{read_pct}</Read_Percentage>", w)
    (d / "workload.xml").write_text(w)
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=2400, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", p.stdout)
    devs = []
    for sec in re.finditer(r"<(SSDDevice_\d+\.FTL)\b([^>]*)>", xml):
        a = dict(re.findall(r'(\w+)="([^"]*)"', sec.group(2)))
        devs.append((sec.group(1),
                     int(a.get("Issued_UserIO_Flash_Read_Transaction", 0)),
                     int(a.get("Issued_UserIO_Flash_Program_Transaction", 0))))
    def el(tag):
        mm = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", xml)
        return mm.group(1) if mm else None
    return {"rc": p.returncode, "out": p.stdout + p.stderr, "xml": xml, "devices": devs,
            "gen": int(m.group(1)) if m else -1, "serv": int(m.group(2)) if m else -2,
            "request_count": el("Request_Count")}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-dpu-"))
    try:
        cases = [("w1d1", 1, 1), ("w1d4", 4, 1), ("w64d4", 4, 64), ("w512d4", 4, 512)]
        results = {}
        for name, devices, window in cases:
            res = run(binary, root, name, devices, window)
            results[name] = res
            tag = f"window {window}, {devices} device(s)"
            if not r.check(res["rc"] == 0, f"DPU: {tag} runs cleanly", f"rc={res['rc']}"):
                continue
            # No request lost, none serviced twice: generated == serviced == configured.
            r.check(res["gen"] == res["serv"] == REQUESTS,
                    f"DPU: {tag} - every request is serviced exactly once, none lost and "
                    f"none double-counted",
                    f"generated {res['gen']}, serviced {res['serv']}, expected {REQUESTS}")
            # Clean termination: the flow's own count agrees with the engine's.
            r.check(res["request_count"] == str(REQUESTS),
                    f"DPU: {tag} - the flow retires exactly what it generated, so nothing is "
                    f"left outstanding at termination", f"Request_Count={res['request_count']}")
            r.check(len(res["devices"]) == devices,
                    f"DPU: {tag} - one FTL section per backend device",
                    f"{len(res['devices'])} sections")

        # ---- the window is the throttle, and 1 is the degenerate case ---------
        # A window of 1 admits one request per stream at a time. It must still
        # complete every request - that is the property under test, not speed.
        if "w1d4" in results and "w512d4" in results:
            a1, a2 = results["w1d4"], results["w512d4"]
            r.check(a1["serv"] == a2["serv"] == REQUESTS,
                    "DPU window: a window of 1 and a window of 512 both retire every request - "
                    "the window throttles admission, it never drops or strands a request",
                    f"{a1['serv']} vs {a2['serv']}")

        # ---- completion identity across several backends ----------------------
        # With more than one backend, a completion routed by device index instead
        # of by stream would resolve past the end of the root complex's host-node
        # vector, which PCIeRootComplex::writeToMemory throws on.
        for name in ("w1d4", "w64d4", "w512d4"):
            res = results.get(name)
            if not res:
                continue
            r.check("out_of_range" not in res["out"]
                    and "completion identity out of range" not in res["out"],
                    f"DPU completion identity: {name} routes every completion to a resolvable "
                    "host queue - no completion is attributed by backend device index", "")

        # Work actually reaches every backend, or the multi-device cases would
        # prove nothing about completion routing.
        multi = results.get("w512d4")
        if multi:
            busy = [d for d in multi["devices"] if d[1] + d[2] > 0]
            r.check(len(busy) == 4,
                    "DPU completion identity: all four backends served traffic, so the "
                    "routing was exercised on every one of them",
                    f"{[(d[0], d[1], d[2]) for d in multi['devices']]}")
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
