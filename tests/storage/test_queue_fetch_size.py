#!/usr/bin/env python3
"""Queue_Fetch_Size belongs to the device whose host interface consumes the queue.

Q-03 was not "the shipped value is 1".  It was that ONE parameter governed two
unrelated consumers: the enclosure builder passed the backend SSDs'
`Queue_Fetch_Size` to the DPU's own host interface, so setting a backend's window
silently throttled the enclosure frontend, and the single shipped value of 1
applied to both.

The repair is ownership plus defaults:

    DPU_Parameter_Set.Queue_Fetch_Size   default 2048   the DPU's host-facing window
    SSD_Parameter_Set.Queue_Fetch_Size   default  256   that SSD's own window

An explicit 1 remains entirely valid on either -- the defect was 1 as an
unintended shipped default, never 1 as a deliberate choice.  Zero is refused,
because a consumer that may never have a command in progress is a stopped device
rather than a slow one.

HOW OWNERSHIP IS OBSERVED.  The DPU host interface reports its own effective
window into the result document, so "the frontend used the DPU value" is read
back rather than inferred.  The backend side is observed behaviourally: an SSD
window of 1 throttles the backends measurably while the DPU window is held
constant, and vice versa.  Throughput is never used on its own as proof of a
configuration value.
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


def run(binary: Path, root: Path, name: str, *, mode: str, devices: int = 2,
        ssd_fetch: int | str | None = None, dpu_fetch: int | str | None = None,
        io_queue_depth: int | None = None, requests: int = 800, depth: int = 64,
        timeout: int = 1200) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{mode}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    if io_queue_depth is not None:
        cfg = re.sub(r"<IO_Queue_Depth>\d+</IO_Queue_Depth>",
                     f"<IO_Queue_Depth>{io_queue_depth}</IO_Queue_Depth>", cfg)
    # The SSD window lives in the device parameter set, where it already is.
    if ssd_fetch is None:
        cfg = re.sub(r"\s*<Queue_Fetch_Size>\d+</Queue_Fetch_Size>", "", cfg, count=1)
    else:
        cfg = re.sub(r"<Queue_Fetch_Size>\d+</Queue_Fetch_Size>",
                     f"<Queue_Fetch_Size>{ssd_fetch}</Queue_Fetch_Size>", cfg, count=1)
    # The DPU window lives in the DPU parameter set.
    if dpu_fetch is not None:
        cfg = cfg.replace("</DPU_Parameter_Set>",
                          f"\t<Queue_Fetch_Size>{dpu_fetch}</Queue_Fetch_Size>\n\t\t</DPU_Parameter_Set>", 1)
    (d / "ssdconfig.xml").write_text(cfg)

    wl = BASE_WL.read_text()
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", wl)
    wl = re.sub(r"<Average_No_of_Reqs_in_Queue>\d+</Average_No_of_Reqs_in_Queue>",
                f"<Average_No_of_Reqs_in_Queue>{depth}</Average_No_of_Reqs_in_Queue>", wl)
    wl = re.sub(r"<Synthetic_Generator_Type>\w+</Synthetic_Generator_Type>",
                "<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>", wl)
    wl = re.sub(r"<Read_Percentage>\d+</Read_Percentage>", "<Read_Percentage>100</Read_Percentage>", wl)
    wl = re.sub(r"<Working_Set_Percentage>\d+</Working_Set_Percentage>",
                "<Working_Set_Percentage>100</Working_Set_Percentage>", wl)
    wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0,1,2,3</Channel_IDs>", wl)
    wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>", wl)
    wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", "<Die_IDs>0</Die_IDs>", wl)
    wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>", wl)
    (d / "workload.xml").write_text(wl)

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "dpu_fetch": None, "iops": 0.0}

    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    # WriteAttributeString emits a child ELEMENT, not an inline attribute, so the
    # DPU's reported window appears as <Queue_Fetch_Size>N</Queue_Fetch_Size>
    # inside the DPU host-interface block.
    m = re.search(r"<Queue_Fetch_Size>(\d+)</Queue_Fetch_Size>", xml)
    iops = re.search(r"<IOPS>([\d.]+)</IOPS>", xml)
    return {"rc": rc, "out": out, "xml": xml,
            "dpu_fetch": int(m.group(1)) if m else None,
            "iops": float(iops.group(1)) if iops else 0.0}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-qfs-"))
    try:
        # ---- defaults -------------------------------------------------------
        for mode in ("JBOF", "SplitFTLSimple"):
            res = run(binary, root, f"def_{mode}", mode=mode, ssd_fetch=None, dpu_fetch=None)
            if r.check(res["rc"] == 0, f"{mode}: an enclosure with neither value configured runs",
                       f"rc={res['rc']}"):
                r.check(res["dpu_fetch"] == 2048,
                        f"{mode}: the DPU frontend defaults to 2048, read back from its own "
                        f"reported effective window", f"reported {res['dpu_fetch']}")

        # ---- explicit DPU values override, and do not come from the SSD -----
        for dpu in (1, 512, 2048):
            res = run(binary, root, f"dpu{dpu}", mode="JBOF", ssd_fetch=256, dpu_fetch=dpu)
            if r.check(res["rc"] == 0, f"DPU={dpu}: runs", f"rc={res['rc']}"):
                r.check(res["dpu_fetch"] == dpu,
                        f"DPU={dpu}: the frontend uses the DPU value, not the SSD's 256",
                        f"reported {res['dpu_fetch']}")

        # ---- the independence matrix ----------------------------------------
        # The DPU's reported window must follow the DPU column and ignore the SSD
        # column entirely.  Changing the SSD side must not move it.
        matrix = [(1, 1), (2048, 1), (1, 256), (2048, 256)]
        observed = {}
        for dpu, ssd in matrix:
            res = run(binary, root, f"m{dpu}_{ssd}", mode="JBOF", ssd_fetch=ssd, dpu_fetch=dpu)
            if not r.check(res["rc"] == 0, f"matrix DPU={dpu} SSD={ssd}: runs", f"rc={res['rc']}"):
                continue
            observed[(dpu, ssd)] = res
            r.check(res["dpu_fetch"] == dpu,
                    f"matrix DPU={dpu} SSD={ssd}: the DPU window is {dpu} regardless of the SSD "
                    f"value -- one side does not mutate the other",
                    f"reported {res['dpu_fetch']}")
        # And the SSD side is observable behaviourally: with the DPU window held
        # wide, narrowing the SSD window must still change what the backends do.
        if (2048, 1) in observed and (2048, 256) in observed:
            narrow = observed[(2048, 1)]["iops"]
            wide = observed[(2048, 256)]["iops"]
            r.check(wide != narrow,
                    "the SSD window is live: with the DPU window fixed at 2048, changing the SSD "
                    "window from 1 to 256 changes backend behaviour -- so the backends are using "
                    "the SSD value, not the DPU's",
                    f"SSD=1 {narrow:.0f} IOPS vs SSD=256 {wide:.0f} IOPS")

        # ---- explicit 1 stays valid on both sides ---------------------------
        one = run(binary, root, "one_one", mode="JBOF", ssd_fetch=1, dpu_fetch=1)
        if r.check(one["rc"] == 0,
                   "explicit 1 on BOTH sides is accepted, not warned about or clamped -- the defect "
                   "was 1 as an unintended default, never 1 as a deliberate choice",
                   f"rc={one['rc']}"):
            r.check(one["dpu_fetch"] == 1, "explicit DPU=1 is honoured exactly",
                    f"reported {one['dpu_fetch']}")
        single_one = run(binary, root, "single_one", mode="SingleSSD", devices=1, ssd_fetch=1)
        r.check(single_one["rc"] == 0,
                "explicit SSD=1 on a standalone SSD is accepted too", f"rc={single_one['rc']}")

        # ---- zero is refused on both sides ----------------------------------
        # The SSD-side field is bounds-checked at XML-parse time
        # (DeviceParameterSet.cpp's ParseBoundedUInt16, allowZero=false) and
        # never reaches the builder's own semantic check at all, so its
        # refusal message is the generic range-check text, not the DPU
        # path's "could never have a command in progress" (DPUParameterSet
        # parses Queue_Fetch_Size with no bounds check, so 0 reaches that
        # semantic check unobstructed). Both paths correctly refuse 0 with a
        # non-zero exit and an explicit ERROR; only the message text differs
        # by design, not by defect -- confirmed by reading both parse sites.
        zero_ssd = run(binary, root, "zero_ssd", mode="SingleSSD", devices=1, ssd_fetch=0)
        r.check(zero_ssd["rc"] != 0 and "positive integer representable in 16 bits" in zero_ssd["out"],
                "SSD Queue_Fetch_Size = 0 is refused explicitly, not silently turned into 1 or the "
                "default", zero_ssd["out"][-160:])
        zero_dpu = run(binary, root, "zero_dpu", mode="JBOF", ssd_fetch=256, dpu_fetch=0)
        r.check(zero_dpu["rc"] != 0 and "could never have a command in progress" in zero_dpu["out"],
                "DPU Queue_Fetch_Size = 0 is refused explicitly", zero_dpu["out"][-160:])

        # ---- a window larger than the queue is legal, and not clamped -------
        big = run(binary, root, "big", mode="JBOF", ssd_fetch=2048, dpu_fetch=2048,
                  io_queue_depth=256)
        if r.check(big["rc"] == 0,
                   "a fetch window of 2048 with a submission queue of 256 is legal -- the two are "
                   "independent parameters", f"rc={big['rc']}"):
            r.check(big["dpu_fetch"] == 2048,
                    "and is NOT clamped to the queue depth: the reported window is still 2048, so "
                    "the window simply is not the binding constraint",
                    f"reported {big['dpu_fetch']}")

        # ---- device scoping holds at 1, 2, 4 and 6 backends -----------------
        for devices in (1, 2, 4, 6):
            res = run(binary, root, f"scope{devices}", mode="JBOF", devices=devices,
                      ssd_fetch=256, dpu_fetch=2048)
            if r.check(res["rc"] == 0, f"{devices} backend(s): runs", f"rc={res['rc']}"):
                r.check(res["dpu_fetch"] == 2048,
                        f"{devices} backend(s): the single DPU window stays 2048 -- it is neither "
                        f"divided among backends nor multiplied by them",
                        f"reported {res['dpu_fetch']}")

        # ---- standalone SSD is unaffected by any DPU value -------------------
        standalone = run(binary, root, "standalone", mode="SingleSSD", devices=1,
                         ssd_fetch=256, dpu_fetch=1)
        r.check(standalone["rc"] == 0,
                "a standalone SSD runs normally even with a DPU value present in the file -- the "
                "DPU parameter cannot reach a device that has no DPU in front of it",
                f"rc={standalone['rc']}")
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
