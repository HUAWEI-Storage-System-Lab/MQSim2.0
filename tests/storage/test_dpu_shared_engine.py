#!/usr/bin/env python3
"""JBOF and SplitFTLSimple run on the same DPU request engine.

Stage 6B.7 converged two execution architectures into one: a shared page splitter,
a shared fan-out/join, a shared physical construction path, and one argument of
difference -- which placement policy the engine is handed.

WHY THIS IS NOT PROVED BY READING THE SOURCE.  "Both call the same function" is
exactly the kind of claim that survives a refactor which quietly reintroduces a
second path.  So the engine reports what it actually did -- policy name, page
size, host requests seen, fragments produced, parent completions emitted -- into
the result document, and this file compares the two modes' numbers against each
other and against the splitter's arithmetic.

Only `DpuRequestEngine` emits that element. Its presence under both external mode
names is therefore an observation that both went through it, not an inference.

WHAT CHANGED FOR SplitFTLSimple, and why these numbers are new.  Before this
stage it forwarded a whole host request to the single backend that the request's
FIRST sector selected, striping at a hard-coded 4 KiB.  It now splits at every
page boundary like JBOF, at the configured DPU logical page.  Its old per-request
behaviour is not a baseline this file should reproduce -- it was the defect.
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

GEOMETRY = {
    "Flash_Channel_Count": 4,
    "Chip_No_Per_Channel": 1,
    "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 128,
    "Page_No_Per_Block": 512,
}
PAGE_BYTES = 16384
SECTOR = 512
K = PAGE_BYTES // SECTOR
W, R, T = 0, 1, 2
MODES = ("JBOF", "SplitFTLSimple")


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def expected_fragments(start: int, length: int, k: int) -> int:
    """The splitter's own arithmetic, computed here independently."""
    count, lba, remaining = 0, start, length
    while remaining > 0:
        take = min(remaining, k - (lba % k))
        count += 1
        lba += take
        remaining -= take
    return count


def workload_xml(occupancy: int = 0) -> str:
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_Trace_Based>
			<Priority_Class>HIGH</Priority_Class>
			<Stream_Details>
				<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
				<Channel_IDs>0,1,2,3</Channel_IDs><Chip_IDs>0</Chip_IDs>
				<Die_IDs>0</Die_IDs><Plane_IDs>0,1</Plane_IDs>
				<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>
				<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
				<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
				<Host_Request_Submission_Delay>1000</Host_Request_Submission_Delay>
			</Stream_Details>
			<File_Path>t.trace</File_Path>
			<Percentage_To_Be_Executed>100</Percentage_To_Be_Executed>
			<Relay_Count>1</Relay_Count>
			<Time_Unit>MICROSECOND</Time_Unit>
			<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
			<FDPPlacementHandle>0</FDPPlacementHandle>
		</IO_Flow_Parameter_Set_Trace_Based>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def run(binary: Path, root: Path, name: str, ops, *, mode: str, devices: int,
        occupancy: int = 0, timeout: int = 900) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{mode}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    cfg = cfg.replace("</DPU_Parameter_Set>",
                      f"\t<JBOF_Logical_Page_Size>{PAGE_BYTES}</JBOF_Logical_Page_Size>\n\t\t</DPU_Parameter_Set>", 1)
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 f"<Enabled_Preconditioning>{'true' if occupancy > 0 else 'false'}</Enabled_Preconditioning>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)

    rows, t = [], 0
    for lba, size, op in ops:
        t += 200
        rows.append(f"{t} 0 {lba} {size} {op}")
    (d / "t.trace").write_text("\n".join(rows) + "\n")
    (d / "workload.xml").write_text(workload_xml(occupancy))

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "engine": None, "devices": []}

    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    engine = None
    m = re.search(r"<DPU\.RequestEngine\b([^>]*)>", xml)
    if m:
        attrs = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))
        engine = {"policy": attrs.get("Policy"),
                  "blocks_per_page": int(attrs.get("Blocks_Per_Page", 0)),
                  "host_requests": int(attrs.get("Host_Requests", 0)),
                  "fragments": int(attrs.get("Fragments", 0)),
                  "parent_completions": int(attrs.get("Parent_Completions", 0))}
    per_device = []
    for section in re.finditer(r"<(SSDDevice_\d+)\.FTL\b([^>]*)>", xml):
        a = dict(re.findall(r'(\w+)="([^"]*)"', section.group(2)))
        per_device.append((section.group(1),
                           int(a.get("Issued_UserIO_Flash_Read_Transaction", 0)),
                           int(a.get("Issued_UserIO_Flash_Program_Transaction", 0))))
    n = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    return {"rc": rc, "out": out, "engine": engine, "devices": per_device,
            "generated": int(n.group(1)) if n else None,
            "served": int(n.group(2)) if n else None}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-dpu-shared-"))
    try:
        # ---- both modes reach the shared engine at all ----------------------
        N = 4
        probe_ops = [(0, K, W)]
        engines = {}
        for mode in MODES:
            res = run(binary, root, f"probe_{mode}", probe_ops, mode=mode, devices=N)
            if not r.check(res["rc"] == 0, f"{mode}: constructs and runs", f"rc={res['rc']}"):
                continue
            if r.check(res["engine"] is not None,
                       f"{mode}: the shared DPU request engine reported itself -- only "
                       f"DpuRequestEngine emits this element, so both modes reaching it is "
                       f"observed, not inferred", res["out"][-160:]):
                engines[mode] = res["engine"]

        if len(engines) == len(MODES):
            r.check(engines["JBOF"]["blocks_per_page"] == engines["SplitFTLSimple"]["blocks_per_page"] == K,
                    "both modes decompose at the SAME configured logical page -- one page-size "
                    "notion, not two", f"{ {m: e['blocks_per_page'] for m, e in engines.items()} }")
            r.check(engines["JBOF"]["policy"] != engines["SplitFTLSimple"]["policy"],
                    "the two modes are distinguishable by policy name, so the shared engine has "
                    "not collapsed them into one configuration",
                    f"{ {m: e['policy'] for m, e in engines.items()} }")

        # ---- the splitter is shared: identical fragment counts --------------
        # Same request pattern, both modes.  If either had its own decomposition
        # the fragment counts would differ from the arithmetic computed here.
        cases = [
            ("A. inside one page",              1,      1),
            ("B. exactly one page",             K,      K),
            ("C. mid-page to a boundary",       K // 2, K // 2),
            ("D. boundary, three pages",        0,      3 * K),
            ("E. mid-page, two pages",          K // 2, K),
            ("F. more pages than backends",     0,      6 * K),
            ("G. past the last backend",        3 * K,  2 * K),
        ]
        for label, start, length in cases:
            expected = expected_fragments(start, length, K)
            observed = {}
            for mode in MODES:
                for op, op_name in ((W, "WRITE"), (R, "READ"), (T, "TRIM")):
                    res = run(binary, root, f"s{mode}{op}{label[0]}", [(start, length, op)],
                              mode=mode, devices=N)
                    if not r.check(res["rc"] == 0 and res["engine"] is not None,
                                   f"{mode} {op_name} {label}: runs and reports",
                                   f"rc={res['rc']}"):
                        continue
                    e = res["engine"]
                    r.check(e["fragments"] == expected,
                            f"{mode} {op_name} {label}: the shared splitter produced {expected} "
                            f"fragment(s), matching the arithmetic computed independently here",
                            f"reported {e['fragments']}")
                    r.check(e["host_requests"] == 1 and e["parent_completions"] == 1,
                            f"{mode} {op_name} {label}: one host request in, exactly one parent "
                            f"completion out -- no early and no duplicate completion",
                            f"{e}")
                    r.check(res["generated"] == res["served"] == 1,
                            f"{mode} {op_name} {label}: the host saw exactly one completion",
                            f"generated {res['generated']}, serviced {res['served']}")
                    observed[(mode, op_name)] = e["fragments"]
            same = len(set(observed.values())) <= 1
            r.check(same,
                    f"{label}: JBOF and SplitFTLSimple produce the SAME fragment count for READ, "
                    f"WRITE and TRIM alike -- one splitter, one operation-independent decomposition",
                    f"{observed}")

        # ---- every page resolved independently: the SplitFTL cross-page fix --
        # Six pages over four backends must touch four distinct devices.  Before
        # this stage SplitFTLSimple would have sent the whole request to one.
        for mode in MODES:
            res = run(binary, root, f"cross_{mode}", [(0, 6 * K, W)], mode=mode, devices=N)
            if r.check(res["rc"] == 0, f"{mode}: the six-page request runs", f"rc={res['rc']}"):
                busy = sum(1 for d in res["devices"] if d[1] + d[2] > 0)
                r.check(busy == N,
                        f"{mode}: a six-page request reaches all {N} backends, so every page was "
                        f"resolved independently rather than the first page deciding for the rest",
                        f"{res['devices']}")

        # ---- 1/2/4/6 backends, both modes ------------------------------------
        for devices in (1, 2, 4, 6):
            for mode in MODES:
                ops = [(i * K, K, W) for i in range(devices * 2)]
                res = run(binary, root, f"n{devices}_{mode}", ops, mode=mode, devices=devices)
                if not r.check(res["rc"] == 0 and res["engine"] is not None,
                               f"{mode}, {devices} backend(s): constructs and reports",
                               f"rc={res['rc']}"):
                    continue
                r.check(res["engine"]["host_requests"] == res["engine"]["parent_completions"] == len(ops),
                        f"{mode}, {devices} backend(s): every host request produced exactly one "
                        f"parent completion", f"{res['engine']}")
                r.check(len(res["devices"]) == devices,
                        f"{mode}, {devices} backend(s): exactly {devices} backends exist",
                        f"{len(res['devices'])}")

        # ---- preconditioning reaches both names through the shared builder ----
        # This asserted a refusal until Stage 6B.11 implemented aggregate enclosure
        # preconditioning.  What it checks now is the property the convergence was
        # for: both external names get preconditioning from the SAME code, so
        # neither can acquire it or lose it independently of the other.
        for mode in MODES:
            ok = run(binary, root, f"p0_{mode}", [(0, K, R)], mode=mode, devices=2, occupancy=0)
            r.check(ok["rc"] == 0, f"{mode}: 0% occupancy starts normally", f"rc={ok['rc']}")
            good = run(binary, root, f"p40_{mode}", [(0, K, R)], mode=mode, devices=2, occupancy=40)
            r.check(good["rc"] == 0 and "Preconditioned enclosure" in good["out"],
                    f"{mode}: >0% occupancy preconditions against the aggregate namespace -- the "
                    f"shared builder gives both names the same preconditioning path",
                    good["out"][-200:])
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
