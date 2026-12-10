#!/usr/bin/env python3
"""A backend SSD is dimensioned for the streams it has, not the host's flow count.

T1.  `StorageSubsystemBuilder::buildJbofOrSplitFtl` registers exactly ONE input
stream on each backend SSD -- one `CreateNewStream` call per backend, spanning the
whole backend namespace -- and every request that reaches a backend is stamped
local stream id 0, because the backend fetches through a single queue pair.  But
the backend was *built* from the host's `streamConfigs`, so with N host flows it
was configured for N streams it never registers.  Two consequences, both measured:

  * The XML reporting loop iterated the configured count and indexed
    `input_streams[1]` on a one-element vector.  JBOF and SplitFTLSimple with two
    devices and two host flows died with SIGSEGV; four devices and four flows the
    same.
  * The device's logical address space was divided among N flows while its one
    stream was handed the whole namespace, so the mapping unit could not resolve
    the upper half of its own device: JBOF with one device and two flows failed
    with "LPA out of range in GetPpa: lpa=65904993, availableLogicalPageNo=62411241".
    Each backend domain mapped 62411241 pages of a 124822481-page device.

WHAT THIS PINS.  A backend reports exactly one stream; the DPU reports one per
host flow, so upstream identity is preserved where it belongs; and the
multi-flow enclosure configurations run to completion at all.  SingleSSD is
asserted unchanged in the same breath, because the repair must not touch it.

NOT PINNED HERE.  Host-flow LBA ranges come from the process-wide
`LogicalAddressPartitioningUnit`, which this repair deliberately leaves alone;
`test_jbof_splitftl_parity` and `test_jbof_topology` own that ground.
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
REQUESTS = 150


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


def run(binary: Path, root: Path, name: str, *, mode: str, devices: int, flows: int,
        timeout: int = 1200) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{mode}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)
    (d / "workload.xml").write_text(workload(flows))
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    err = re.search(r"ERROR:.*", p.stdout + p.stderr)
    return {"rc": p.returncode, "xml": xml, "err": err.group(0)[:160] if err else "",
            "out": (p.stdout + p.stderr)[-400:]}


def streams_by_interface(xml: str) -> dict[str, list[str]]:
    """Stream_IDs reported under each host-interface element, keyed by element tag."""
    found: dict[str, list[str]] = {}
    for m in re.finditer(r"<([A-Za-z0-9_.]*HostInterface)>(.*?)</\1>", xml, re.S):
        found[m.group(1)] = re.findall(r"<Stream_ID>(\d+)</Stream_ID>", m.group(2))
    return found


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="t1-backend-streams-"))
    try:
        # ---- A. the enclosure configurations run at all ----------------------
        for mode, devices, flows in (("JBOF", 2, 2), ("SplitFTLSimple", 2, 2),
                                     ("JBOF", 4, 4), ("JBOF", 1, 2)):
            label = f"{mode} {devices}dev {flows}flow"
            got = run(binary, root, label.replace(" ", "_"), mode=mode,
                      devices=devices, flows=flows)
            if not r.check(got["rc"] == 0, f"A: {label} runs to completion",
                           f"rc={got['rc']} {got['err']} {got['out'][-200:]}"):
                continue
            r.check(got["xml"] != "", f"A: {label} produced a result document")

            by_iface = streams_by_interface(got["xml"])
            backends = {k: v for k, v in by_iface.items() if k.startswith("SSDDevice")}
            dpus = {k: v for k, v in by_iface.items() if k.startswith("DPUDevice")}

            r.check(len(backends) == devices,
                    f"B: {label} reports one host interface per backend",
                    f"backend interfaces {sorted(backends)}")
            for name, ids in sorted(backends.items()):
                r.check(ids == ["0"],
                        f"B: {label} backend {name} reports exactly its one registered stream",
                        f"reported Stream_IDs {ids}")
            for name, ids in sorted(dpus.items()):
                r.check(ids == [str(i) for i in range(flows)],
                        f"C: {label} the DPU reports one stream per host flow -- "
                        "upstream identity is preserved where it belongs",
                        f"reported Stream_IDs {ids}, expected {[str(i) for i in range(flows)]}")

        # ---- D. SingleSSD is untouched --------------------------------------
        for flows in (1, 2, 4):
            got = run(binary, root, f"single_{flows}", mode="SingleSSD", devices=1, flows=flows)
            if not r.check(got["rc"] == 0, f"D: SingleSSD with {flows} flow(s) runs to completion",
                           f"rc={got['rc']} {got['err']}"):
                continue
            by_iface = streams_by_interface(got["xml"])
            ids = next((v for k, v in by_iface.items() if k.startswith("SSDDevice")), None)
            r.check(ids == [str(i) for i in range(flows)],
                    f"D: SingleSSD with {flows} flow(s) still reports one stream per flow",
                    f"reported Stream_IDs {ids}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    for what, detail in r.passed:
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
