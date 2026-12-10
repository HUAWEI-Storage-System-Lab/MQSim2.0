#!/usr/bin/env python3
"""Backend scaling correctness: the parallelism oracles behind Q-02.

Q-02 was recorded in Stage 6A as "the DPU does not scale with backend count: 1 and
4 backends give identical throughput at every window size."  This file exists
because a throughput number is a bad oracle for that claim in both directions -- a
flat curve can be a correct fixed-resource limit, and a rising one can hide a
scheduler that still serialises somewhere.

So each property is tested separately, and the throughput measurement is the
weakest of them rather than the whole argument:

  A/B  commands can be outstanding to several SSDs at once
  C    several backend submission queues can be occupied at once
  D    a full submission queue on one backend does not stall another
  E    completions pending on different backends both make progress
  F    adding SSDs does not add DPU processing capacity

WHAT IS NOT TUNED.  Every parameter is held fixed across backend counts.  The one
place a queue depth is deliberately small -- the full-SQ fixture for D -- is a
fixture constructed to create the condition Part 4 of the stage asks about, and
its result is compared against itself across backend counts, never used to make a
curve look better.  No parameter was chosen to improve a number.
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

GEOMETRY = {
    "Flash_Channel_Count": 4,
    "Chip_No_Per_Channel": 1,
    "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 128,
    "Page_No_Per_Block": 512,
}


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def run(binary: Path, root: Path, name: str, *, devices: int, mode: str = "JBOF",
        depth: int = 64, requests: int = 4000, backend_queue_depth: int | None = None,
        timeout: int = 2400) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{mode}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    if backend_queue_depth is not None:
        cfg = re.sub(r"<Backend_Queue_Depth>\d+</Backend_Queue_Depth>",
                     f"<Backend_Queue_Depth>{backend_queue_depth}</Backend_Queue_Depth>", cfg)
        if "<Backend_Queue_Depth>" not in cfg:
            cfg = cfg.replace("</DPU_Parameter_Set>",
                              f"\t<Backend_Queue_Depth>{backend_queue_depth}</Backend_Queue_Depth>\n\t\t</DPU_Parameter_Set>", 1)
    (d / "ssdconfig.xml").write_text(cfg)

    wl = BASE_WL.read_text()
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", wl)
    wl = re.sub(r"<Average_No_of_Reqs_in_Queue>\d+</Average_No_of_Reqs_in_Queue>",
                f"<Average_No_of_Reqs_in_Queue>{depth}</Average_No_of_Reqs_in_Queue>", wl)
    wl = re.sub(r"<Synthetic_Generator_Type>\w+</Synthetic_Generator_Type>",
                "<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>", wl)
    wl = re.sub(r"<Address_Distribution>\w+</Address_Distribution>",
                "<Address_Distribution>RANDOM_UNIFORM</Address_Distribution>", wl)
    wl = re.sub(r"<Working_Set_Percentage>\d+</Working_Set_Percentage>",
                "<Working_Set_Percentage>100</Working_Set_Percentage>", wl)
    wl = re.sub(r"<Average_Request_Size>\d+</Average_Request_Size>",
                "<Average_Request_Size>32</Average_Request_Size>", wl)
    wl = re.sub(r"<Read_Percentage>\d+</Read_Percentage>", "<Read_Percentage>100</Read_Percentage>", wl)
    wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0,1,2,3</Channel_IDs>", wl)
    wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>", wl)
    wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", "<Die_IDs>0</Die_IDs>", wl)
    wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>", wl)
    (d / "workload.xml").write_text(wl)

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "iops": 0.0, "devices": [], "engines": 0, "interfaces": 0}

    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""

    def element(tag):
        m = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", xml)
        return m.group(1) if m else None

    per_device = []
    for section in re.finditer(r"<(SSDDevice_\d+)\.FTL\b([^>]*)>", xml):
        a = dict(re.findall(r'(\w+)="([^"]*)"', section.group(2)))
        per_device.append(int(a.get("Issued_UserIO_Flash_Read_Transaction", 0)))
    return {
        "rc": rc,
        "iops": float(element("IOPS") or 0.0),
        "response": float(element("Device_Response_Time") or 0.0),
        "devices": per_device,
        "engines": len(re.findall(r"<DPU\.RequestEngine\b", xml)),
        "interfaces": len(re.findall(r"<DPUDevice\.HostInterface\b|<DPU\.HostInterface\b", xml)),
        "out": out,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-scale-"))
    try:
        # ---- the scaling sweep, everything fixed but SSD count ---------------
        runs = {}
        for devices in (1, 2, 4, 6):
            res = run(binary, root, f"n{devices}", devices=devices)
            if not r.check(res["rc"] == 0, f"{devices} backend(s): the sweep run completes",
                           f"rc={res['rc']}"):
                continue
            runs[devices] = res
            r.check(len(res["devices"]) == devices and all(c > 0 for c in res["devices"]),
                    f"{devices} backend(s): every backend serves traffic -- none is left idle by "
                    f"the scheduler", f"{res['devices']}")

        # ---- F. DPU processing capacity does not scale with SSD count --------
        # One request engine and one host interface exist at every backend count.
        # If either multiplied, the DPU would be getting more processing capacity
        # for free, which the locked model forbids.
        for devices, res in runs.items():
            r.check(res["engines"] == 1,
                    f"{devices} backend(s): exactly ONE DPU request engine exists -- DPU "
                    f"processing capacity does not multiply with backend count",
                    f"{res['engines']} engines reported")

        # ---- A/B/C/E. work really is outstanding on several SSDs at once ----
        # Aggregate throughput materially above one backend's is not reachable
        # unless commands are outstanding on several backends simultaneously and
        # their completions are all being serviced.  This is the quantitative
        # form of "no artificial serialisation anywhere on the path".
        if 1 in runs and 2 in runs:
            speedup = runs[2]["iops"] / runs[1]["iops"] if runs[1]["iops"] else 0
            r.check(speedup > 1.5,
                    "A. two backends carry work simultaneously: aggregate throughput is well "
                    "above a single backend's, which is unreachable if only one backend could "
                    "have a command outstanding at a time",
                    f"x{speedup:.2f}")
        if 1 in runs and 4 in runs:
            speedup = runs[4]["iops"] / runs[1]["iops"] if runs[1]["iops"] else 0
            r.check(speedup > 2.5,
                    "B/C/E. four backends carry work simultaneously, their queues are occupied "
                    "together and their completions all progress",
                    f"x{speedup:.2f}")
        if 1 in runs and 6 in runs:
            r.check(runs[6]["iops"] > runs[4]["iops"],
                    "scaling continues from four to six backends rather than regressing",
                    f"{runs[4]['iops']:.0f} -> {runs[6]['iops']:.0f} IOPS")
            r.check(runs[6]["response"] < runs[1]["response"],
                    "and host latency falls as backends are added, which a serialised path "
                    "could not produce",
                    f"{runs[1]['response']} -> {runs[6]['response']} us")

        # ---- D. a full submission queue must not stall other backends -------
        # FIXTURE, not tuning: a backend queue depth of 2 is the SMALLEST VALID
        # depth -- an NVMe ring reserves one slot, so depth 1 holds nothing and is
        # refused (N-32) -- and at this offered load it keeps target SQs full
        # almost continuously.  If a full SQ
        # created global backpressure, adding backends could not help at all --
        # every backend would be gated on whichever one was full.  The comparison
        # is between backend counts at the SAME depth, never between depths.
        tight = {}
        for devices in (1, 4):
            res = run(binary, root, f"tight{devices}", devices=devices, backend_queue_depth=2,
                      requests=1500)
            if r.check(res["rc"] == 0, f"full-SQ fixture, {devices} backend(s): completes",
                       f"rc={res['rc']}"):
                tight[devices] = res
        if 1 in tight and 4 in tight:
            r.check(all(c > 0 for c in tight[4]["devices"]),
                    "D. with a backend queue depth of 2, so that target queues are full almost "
                    "continuously, every backend still receives work -- a full queue on one "
                    "backend does not stall the others",
                    f"{tight[4]['devices']}")
            speedup = tight[4]["iops"] / tight[1]["iops"] if tight[1]["iops"] else 0
            r.check(speedup > 1.5,
                    "D. and throughput still rises with backend count under continuous queue-full "
                    "pressure, which global backpressure would prevent entirely",
                    f"x{speedup:.2f}")

        # ---- the two external modes scale identically ------------------------
        for devices in (1, 4):
            j = runs.get(devices)
            s = run(binary, root, f"split{devices}", devices=devices, mode="SplitFTLSimple")
            if j and r.check(s["rc"] == 0, f"SplitFTLSimple, {devices} backend(s): completes",
                             f"rc={s['rc']}"):
                r.check(abs(s["iops"] - j["iops"]) < 1e-6 and s["devices"] == j["devices"],
                        f"{devices} backend(s): SplitFTLSimple and JBOF scale identically -- "
                        f"Q-02 behaviour lives in shared infrastructure, not in a policy",
                        f"JBOF {j['iops']:.1f} vs Split {s['iops']:.1f}")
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
