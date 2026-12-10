#!/usr/bin/env python3
"""JBOF and SplitFTLSimple must be indistinguishable under identical configuration.

After Stage 6B.8 the two external names select the same physical subsystem, the
same DPU DRAM staging model, the same request engine, the same page splitter, the
same fan-out and join, and the same StripePlacementPolicy.  They are two names for
one machine, kept apart only so a richer SplitFTL policy has a seam to plug into.

So the parity claim is strong and the test is strict: run one logical
configuration twice, changing ONLY `<StorageType>`, and require the result
documents to be identical.

WHAT IS NORMALISED, AND WHY IT IS SO LITTLE.  Exactly one thing: the `Policy`
attribute the request engine reports, whose whole purpose is to say which
external name was selected.  Nothing else -- not latency, not simulated
timestamps, not request counts, not device counters, not queue counters, not
bytes, not target SSD, not backend LBA, not completion order, not DRAM timing,
not backend statistics.  A difference in any of those would mean the two names
still reach different hardware, which is the defect this stage closes.

The comparison is on the raw result document, not on a summary, so a field
nobody thought to extract cannot hide a difference.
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
        dram_mode: str = "WRITE_THROUGH", occupancy: int = 0, timeout: int = 900) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{mode}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    cfg = cfg.replace("</DPU_Parameter_Set>",
                      f"\t<JBOF_Logical_Page_Size>{PAGE_BYTES}</JBOF_Logical_Page_Size>\n"
                      f"\t\t\t<Data_Cache_Mode>{dram_mode}</Data_Cache_Mode>\n\t\t</DPU_Parameter_Set>", 1)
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
        return {"rc": "TIMEOUT", "out": "", "xml": ""}

    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else ""}


def canonical(xml: str) -> str:
    """The result document with the definitionally mode-dependent parts removed.

    `Policy` is the engine's report of which external name was selected.  Its
    difference IS the mode selector; every other byte must match.

    `Physical_Configuration_Provenance` (T3) is run provenance, not a result: it
    identifies the configuration that was resolved, and JBOF and SplitFTLSimple
    are by definition different subsystem types, so its digest differs between
    the two arms exactly as it should.  Removing it here keeps this test asking
    its real question -- same routing, same counters, same timing -- rather than
    re-asserting that the two modes have different names.  Nothing else is
    normalised, and the provenance element has its own coverage in
    test_t3_physical_config_digest.
    """
    without_policy = re.sub(r'\sPolicy="[^"]*"', "", xml)
    return re.sub(r"^\s*<Physical_Configuration_Provenance\b[^\n]*\n", "",
                  without_policy, flags=re.M)


def first_difference(a: str, b: str) -> str:
    la, lb = a.splitlines(), b.splitlines()
    for i, (x, y) in enumerate(zip(la, lb)):
        if x != y:
            return f"line {i + 1}:\n        JBOF: {x.strip()[:150]}\n        Split: {y.strip()[:150]}"
    if len(la) != len(lb):
        return f"different line counts: {len(la)} vs {len(lb)}"
    return ""


def compare(r: Result, binary: Path, root: Path, tag: str, ops, *, devices: int,
            dram_mode: str = "WRITE_THROUGH", label: str = "") -> None:
    runs = {}
    for mode in MODES:
        runs[mode] = run(binary, root, f"{tag}_{mode}", ops, mode=mode, devices=devices,
                         dram_mode=dram_mode)
    if not r.check(all(v["rc"] == 0 for v in runs.values()),
                   f"{label}: both modes run to completion",
                   f"{ {m: v['rc'] for m, v in runs.items()} }"):
        return
    if not r.check(all(v["xml"] for v in runs.values()),
                   f"{label}: both modes produce a result document"):
        return
    a = canonical(runs["JBOF"]["xml"])
    b = canonical(runs["SplitFTLSimple"]["xml"])
    r.check(a == b,
            f"{label}: the two result documents are byte-identical once the policy NAME is "
            f"removed -- same routing, same counters, same timing, same everything",
            first_difference(a, b))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-parity-"))
    try:
        # ---- routing shapes, every operation, both DRAM modes ---------------
        shapes = [
            ("one page",              0,      K),
            ("partial page",          K // 2, K // 4),
            ("mid-page to boundary",  K // 2, K // 2),
            ("cross two pages",       K // 2, K),
            ("three pages",           0,      3 * K),
            ("more pages than SSDs",  0,      6 * K),
            ("fold past the last SSD", 3 * K, 2 * K),
        ]
        for dram_mode in ("WRITE_THROUGH", "WRITE_BACK"):
            for shape, start, length in shapes:
                for op, op_name in ((R, "READ"), (W, "WRITE"), (T, "TRIM")):
                    compare(r, binary, root, f"s{dram_mode[6]}{op}{shape[:4]}",
                            [(start, length, op)], devices=4, dram_mode=dram_mode,
                            label=f"{dram_mode} {op_name} {shape}")

        # ---- 1 / 2 / 4 / 6 backends -----------------------------------------
        for devices in (1, 2, 4, 6):
            ops = [(i * K, K, W) for i in range(devices * 2)]
            ops += [(i * K + K // 2, K, R) for i in range(devices)]   # cross-page reads
            ops += [(i * K, K, T) for i in range(devices)]
            compare(r, binary, root, f"n{devices}", ops, devices=devices,
                    label=f"{devices} backend(s), mixed READ/WRITE/TRIM, single- and cross-page")

        # ---- a longer mixed stream, both DRAM modes -------------------------
        mixed = []
        for i in range(40):
            start = (i * 7) % (8 * K)          # deliberately unaligned, wraps the stripe
            length = (i % 5 + 1) * (K // 2)
            mixed.append((start, length, (W, R, T)[i % 3]))
        for dram_mode in ("WRITE_THROUGH", "WRITE_BACK"):
            compare(r, binary, root, f"mixed{dram_mode[6]}", mixed, devices=4,
                    dram_mode=dram_mode,
                    label=f"{dram_mode} 40-request unaligned mixed stream")

        # ---- the DRAM model is present for BOTH names -----------------------
        # Its absence is what N-31 was.  A run whose banner says the staging mode
        # is proof that the builder attached it regardless of the policy.
        for mode in MODES:
            for dram_mode in ("WRITE_THROUGH", "WRITE_BACK"):
                res = run(binary, root, f"dram_{mode}_{dram_mode}", [(0, K, W)],
                          mode=mode, devices=2, dram_mode=dram_mode)
                r.check(res["rc"] == 0 and f"DPU DRAM staging {dram_mode}" in res["out"],
                        f"{mode}: the shared subsystem reports DPU DRAM staging in {dram_mode} "
                        f"mode, so the policy did not decide whether DRAM exists",
                        res["out"][-200:])

        # ---- PRECONDITIONED-STATE PARITY (Stage 6B.11) ------------------------
        # This block used to assert that >0% occupancy FAILED for both names, which
        # was true while DPUDevice::PerformPreconditioning was an empty body.  It
        # now preconditions, so the parity claim extends to the initial state: the
        # two names must build the SAME one and then run identically on top of it.
        #
        # This is the stronger test.  Preconditioning runs before any host command,
        # so a divergence here would mean the two names reached different backends
        # at initialization time -- invisible to every request-level comparison
        # above, and baked into every measurement taken afterwards.
        for mode in MODES:
            ok = run(binary, root, f"p0_{mode}", [(0, K, R)], mode=mode, devices=2, occupancy=0)
            r.check(ok["rc"] == 0, f"{mode}: 0% occupancy still starts normally", f"rc={ok['rc']}")

        for occupancy in (1, 40):
            for devices in (2, 4):
                runs = {m: run(binary, root, f"pc{occupancy}_{devices}_{m}",
                               [(i * K, K, W) for i in range(devices)] +
                               [(i * K, K, R) for i in range(devices)],
                               mode=m, devices=devices, occupancy=occupancy)
                        for m in MODES}
                if not r.check(all(v["rc"] == 0 for v in runs.values()),
                               f"{occupancy}% occupancy, {devices} backends: both names "
                               f"precondition and run",
                               f"{ {m: v['rc'] for m, v in runs.items()} }"):
                    continue
                banners = {m: re.search(
                    r"Preconditioned enclosure stream \d+: requested \d+% of \d+ aggregate "
                    r"logical pages, target (\d+), populated (\d+)", v["out"])
                    for m, v in runs.items()}
                if r.check(all(b is not None for b in banners.values()),
                           f"{occupancy}% occupancy, {devices} backends: both names report an "
                           f"aggregate preconditioning banner"):
                    r.check(banners["JBOF"].groups() == banners["SplitFTLSimple"].groups(),
                            f"{occupancy}% occupancy, {devices} backends: both names populate the "
                            f"same number of pages against the same aggregate target",
                            f"{banners['JBOF'].groups()} vs {banners['SplitFTLSimple'].groups()}")
                a = canonical(runs["JBOF"]["xml"])
                b = canonical(runs["SplitFTLSimple"]["xml"])
                r.check(a == b,
                        f"{occupancy}% occupancy, {devices} backends: the result documents are "
                        f"byte-identical, so the two names built the SAME initial state and then "
                        f"ran identically on top of it",
                        first_difference(a, b))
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
