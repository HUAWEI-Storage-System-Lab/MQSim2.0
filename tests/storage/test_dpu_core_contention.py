#!/usr/bin/env python3
"""M3 DPU/HostFTL execution model -- the finite-core compute-contention model.

Until this milestone, DpuRequestEngine::OnRequestReadyToBackend split, resolved
and dispatched every fragment of a host request in zero simulated time: no
notion of "the DPU's own processing capacity" existed at all, independent of
how many backend SSDs or how much NAND bandwidth was configured. Backend
scaling (see test_dpu_backend_scaling.py) was, and remains, correctly
unlimited-in-principle; DPU compute was unlimited by omission, not by design.

DPU_Core_Count / DPU_Processing_Time_Per_Fragment_ns (DPUParameterSet) add a
real, finite-core, nonpreemptive queueing model upstream of dispatch: each
fragment's own HostFTL compute (page-decomposition bookkeeping + the
placement policy's own Resolve()) is charged against the soonest-free of N
cores before that fragment reaches the backend. DPU_Core_Count==0 (the
default, and the only value every configuration before this milestone could
have had) disables the model entirely -- dispatch stays byte-identical to
every prior release.

Four properties, each independently checked:

  A  disabled (0, the default) is byte-identical to every pre-M3 run
  B  one slow core measurably throttles throughput below backend-limited
     capacity, and the engine's own Fragments_Queued_For_Core counter
     confirms contention actually happened, not merely that it was configured
  C  abundant cores (no meaningful ceiling at this concurrency) behave like
     the disabled case, with zero fragments ever queued -- the model does not
     invent a bottleneck where the configured capacity does not require one
  D  a deliberately undersized DPU core budget caps AGGREGATE throughput even
     as backend count increases -- the DPU, not the backends, is the
     bottleneck, which is the direct, observable form of "DPU resource
     contention" this milestone's own contract asks for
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


def _inject_dpu_param(cfg: str, tag: str, value) -> str:
    pattern = rf"<{tag}>[^<]*</{tag}>"
    replacement = f"<{tag}>{value}</{tag}>"
    if re.search(pattern, cfg):
        return re.sub(pattern, replacement, cfg)
    return cfg.replace("</DPU_Parameter_Set>", f"\t{replacement}\n\t\t</DPU_Parameter_Set>", 1)


def run(binary: Path, root: Path, name: str, *, devices: int, mode: str = "JBOF",
        depth: int = 64, requests: int = 4000, core_count=None, per_fragment_ns=None,
        timeout: int = 2400) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{mode}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    if core_count is not None:
        cfg = _inject_dpu_param(cfg, "DPU_Core_Count", core_count)
    if per_fragment_ns is not None:
        cfg = _inject_dpu_param(cfg, "DPU_Processing_Time_Per_Fragment_ns", per_fragment_ns)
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
        return {"rc": "TIMEOUT", "iops": 0.0, "out": "", "xml": ""}

    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""

    def element(tag):
        m = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", xml)
        return float(m.group(1)) if m else 0.0

    engine_attrs = {}
    m = re.search(r"<DPU\.RequestEngine\b([^>]*)>", xml)
    if m:
        engine_attrs = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))

    return {
        "rc": rc,
        "iops": element("IOPS"),
        "response": element("Device_Response_Time"),
        "engine_attrs": engine_attrs,
        "out": out,
        "xml": xml,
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
    root = Path(tempfile.mkdtemp(prefix="mqsim-dpu-core-"))
    try:
        # ---- A. disabled is byte-identical to omitting the parameter entirely
        baseline_implicit = run(binary, root, "baseline_implicit", devices=2, requests=2000)
        baseline_explicit = run(binary, root, "baseline_explicit", devices=2, requests=2000,
                                 core_count=0, per_fragment_ns=0)
        r.check(baseline_implicit["rc"] == 0 and baseline_explicit["rc"] == 0,
                "A setup: both baseline runs complete",
                f"implicit rc={baseline_implicit['rc']} explicit rc={baseline_explicit['rc']}")
        r.check(baseline_implicit["xml"] == baseline_explicit["xml"],
                "A. DPU_Core_Count=0 (explicit) is byte-identical to omitting it -- the model "
                "introduces no behavior change when disabled")
        r.check(baseline_implicit["engine_attrs"].get("DPU_Core_Count") == "0",
                "A. the engine reports its own core count (0) in the result document",
                f"{baseline_implicit['engine_attrs']}")
        r.check(baseline_implicit["engine_attrs"].get("Fragments_Queued_For_Core") == "0",
                "A. zero fragments were ever queued for a core when the model is disabled")

        # ---- B. one slow core measurably throttles throughput, and the
        # engine's own counter confirms real contention occurred. ------------
        one_core = run(binary, root, "one_slow_core", devices=4, requests=3000,
                       core_count=1, per_fragment_ns=50000)
        r.check(one_core["rc"] == 0, "B setup: one-slow-core run completes", f"rc={one_core['rc']}")
        r.check(int(one_core["engine_attrs"].get("Fragments_Queued_For_Core", "0")) > 0,
                "B. the engine's own Fragments_Queued_For_Core counter confirms contention "
                "actually happened, not merely that the model was configured",
                f"{one_core['engine_attrs']}")
        four_backend_baseline = run(binary, root, "four_backend_baseline", devices=4, requests=3000)
        r.check(four_backend_baseline["rc"] == 0, "B setup: 4-backend baseline completes")
        r.check(one_core["iops"] < four_backend_baseline["iops"] * 0.5,
                "B. a single slow DPU core throttles throughput well below the same geometry's "
                "own backend-limited capacity -- the DPU, modeled directly, is the bottleneck",
                f"one-core={one_core['iops']:.0f} IOPS vs baseline={four_backend_baseline['iops']:.0f} IOPS")

        # ---- C. abundant cores behave like the disabled case -- no invented
        # bottleneck when the configured capacity does not require one. ------
        many_cores = run(binary, root, "many_cores", devices=2, requests=2000,
                         core_count=4096, per_fragment_ns=50000)
        r.check(many_cores["rc"] == 0, "C setup: many-cores run completes", f"rc={many_cores['rc']}")
        r.check(int(many_cores["engine_attrs"].get("Fragments_Queued_For_Core", "0")) == 0,
                "C. with far more cores than concurrently-outstanding fragments, none is ever "
                "queued -- the model does not throttle when configured capacity is abundant",
                f"{many_cores['engine_attrs']}")

        # ---- D. a deliberately undersized DPU core budget caps AGGREGATE
        # throughput as backend count increases -- the direct, observable
        # form of "DPU resource contention", independent of NAND/backend
        # scaling (which test_dpu_backend_scaling.py already covers). --------
        capped = {}
        for devices in (1, 4):
            res = run(binary, root, f"capped{devices}", devices=devices, requests=3000,
                      core_count=2, per_fragment_ns=80000)
            if r.check(res["rc"] == 0, f"D setup: {devices}-backend capped run completes",
                       f"rc={res['rc']}"):
                capped[devices] = res
        if 1 in capped and 4 in capped:
            speedup = capped[4]["iops"] / capped[1]["iops"] if capped[1]["iops"] else 0
            r.check(speedup < 1.3,
                    "D. with a 2-core DPU budget, going from 1 to 4 backends does NOT scale "
                    "aggregate throughput the way test_dpu_backend_scaling.py shows an "
                    "uncapped DPU doing -- the DPU's own fixed compute capacity is the "
                    "binding constraint, not the backends",
                    f"1 backend={capped[1]['iops']:.0f} IOPS, 4 backends={capped[4]['iops']:.0f} "
                    f"IOPS, x{speedup:.2f}")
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
