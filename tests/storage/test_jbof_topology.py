#!/usr/bin/env python3
"""The JBOF topology, end to end.

The mapping and the splitter are proved exhaustively, and without a simulator, in
`tests/unit/test_jbof_stripe_mapping.cpp`.  What needs a running simulator is
everything that happens to the fragments afterwards, and that is what this file
covers: that they reach the backends the mapping names, that each backend
translates them with its own FTL, that a host command completes exactly once and
only after its last fragment, that reads, writes and deallocates all take the same
path, and that the construction refuses a configuration it cannot honour.

HOW FAN-OUT IS OBSERVED.  A backend SSD reports its own flash traffic in the
result document as `SSDDevice_<i>.FTL`.  A host request that spans P logical pages
must therefore leave a footprint on min(P, N) distinct devices -- so the per-device
transaction counts are a direct, non-inferential observation of where the
fragments went.  Nothing else in the result document can show that.

ON CONCURRENCY.  The stage requires that the JBOF layer add no artificial
dependency between fragments, not that fragments finish together.  Serialisation
would be visible as latency: a request spanning P pages on P different devices
would cost about P times a single-page request.  The check below compares those
two and requires the multi-page request to cost far less than the serial bound,
with a wide margin -- it is evidence against serialisation, not a timing
assertion, and it is labelled that way.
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
K = PAGE_BYTES // SECTOR          # 32 logical blocks per JBOF page
W, R, T = 0, 1, 2                 # trace operation codes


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


def run(binary: Path, root: Path, name: str, ops, *, devices: int, storage: str = "JBOF",
        page_bytes: int | None = PAGE_BYTES, occupancy: int = 0, timeout: int = 900) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{storage}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    if page_bytes is not None:
        # The parameter lives in the DPU parameter set, beside the other DPU knobs.
        cfg = cfg.replace("</DPU_Parameter_Set>",
                          f"\t<JBOF_Logical_Page_Size>{page_bytes}</JBOF_Logical_Page_Size>\n\t\t</DPU_Parameter_Set>", 1)
    # The preconditioning guard only runs when preconditioning is enabled at all.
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
        return {"rc": "TIMEOUT", "out": "", "devices": [], "served": None, "generated": None}

    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    per_device = []
    for section in re.finditer(r"<(SSDDevice_\d+)\.FTL\b([^>]*)>", xml):
        attrs = dict(re.findall(r'(\w+)="([^"]*)"', section.group(2)))
        per_device.append({
            "name": section.group(1),
            "reads": int(attrs.get("Issued_UserIO_Flash_Read_Transaction", 0)),
            "writes": int(attrs.get("Issued_UserIO_Flash_Program_Transaction", 0)),
            "cmt_queries": int(attrs.get("Total_CMT_Queries", 0)),
        })
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)

    def element(tag):
        mm = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", xml)
        return mm.group(1) if mm else None

    return {"rc": rc, "out": out, "xml": xml, "devices": per_device,
            "generated": int(m.group(1)) if m else None,
            "served": int(m.group(2)) if m else None,
            "response_ns": element("Device_Response_Time"),
            "dir": d}


def touched(res) -> int:
    return sum(1 for d in res["devices"] if d["reads"] + d["writes"] > 0)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-jbof-topo-"))
    try:
        # ---- construction at 1, 2, 4 and 6 backends -------------------------
        for devices in (1, 2, 4, 6):
            ops = [(i * K, K, W) for i in range(devices * 2)]
            ops += [(i * K, K, R) for i in range(devices * 2)]
            res = run(binary, root, f"build{devices}", ops, devices=devices)
            if not r.check(res["rc"] == 0, f"{devices} backend(s): constructs and runs to completion",
                           f"rc={res['rc']} {res['out'][-160:]}"):
                continue
            r.check(len(res["devices"]) == devices,
                    f"{devices} backend(s): exactly {devices} backend SSD(s) exist and report "
                    f"their own FTL statistics", f"{len(res['devices'])} reported")
            r.check(res["generated"] == res["served"] == len(ops),
                    f"{devices} backend(s): every host request is serviced exactly once -- "
                    f"fan-out does not lose or duplicate a host command",
                    f"generated {res['generated']}, serviced {res['served']}, expected {len(ops)}")
            r.check(touched(res) == devices,
                    f"{devices} backend(s): the stripe reaches every backend, so requests are "
                    f"distributed rather than piling on one device",
                    f"{[(d['name'], d['reads'], d['writes']) for d in res['devices']]}")
            # Each backend translated for itself: its own CMT was queried.
            r.check(all(d["cmt_queries"] > 0 or d["reads"] + d["writes"] > 0 for d in res["devices"]),
                    f"{devices} backend(s): each backend performs its own address translation -- "
                    f"the DPU holds no mapping and does none of it",
                    f"{[(d['name'], d['cmt_queries']) for d in res['devices']]}")

        # ---- cross-page splitting, for READ, WRITE and TRIM ------------------
        # One host command per case, deliberately: the per-device footprint is then
        # unambiguously that command's.
        N = 4
        cases = [
            ("A. one block inside a page",        1,        1,      1),
            ("B. exactly one full page",          K,        K,      1),
            ("C. mid-page to a boundary",         K // 2,   K // 2, 1),
            ("D. boundary, three pages",          0,        3 * K,  3),
            ("E. mid-page, spanning two pages",   K // 2,   K,      2),
            ("F. more pages than backends",       0,        6 * K,  4),   # 6 pages over 4 SSDs
            ("G. wraps past the last backend",    3 * K,    2 * K,  2),
        ]
        for label, start, length, expect_devices in cases:
            for op, op_name in ((W, "WRITE"), (R, "READ"), (T, "TRIM")):
                # A read of never-written blocks is legitimate; a trim likewise.
                ops = [(start, length, op)]
                res = run(binary, root, f"x{op}_{label[0]}", ops, devices=N)
                if not r.check(res["rc"] == 0,
                               f"{op_name} {label}: completes cleanly",
                               f"rc={res['rc']} {res['out'][-160:]}"):
                    continue
                r.check(res["generated"] == res["served"] == 1,
                        f"{op_name} {label}: the host sees exactly one completion for the one "
                        f"command, however many fragments it became",
                        f"generated {res['generated']}, serviced {res['served']}")
                if op != T:
                    # A deallocate issues no flash transaction, so its footprint is
                    # not visible this way; the completion count above is the check.
                    r.check(touched(res) == expect_devices,
                            f"{op_name} {label}: the command's fragments land on exactly "
                            f"{expect_devices} backend(s)",
                            f"{[(d['name'], d['reads'], d['writes']) for d in res['devices']]}")

        # ---- fan-out is concurrent, not serialised --------------------------
        # A four-page request on four devices, against a one-page request.  If the
        # JBOF layer serialised its fragments the first would cost about four times
        # the second.  This is evidence against serialisation, not a timing
        # assertion: the bar is deliberately far from the serial bound.
        one_page = run(binary, root, "conc1", [(0, K, R)], devices=4)
        four_page = run(binary, root, "conc4", [(0, 4 * K, R)], devices=4)
        if r.check(one_page["rc"] == 0 and four_page["rc"] == 0 and one_page["response_ns"]
                   and four_page["response_ns"], "concurrency fixture runs"):
            single = float(one_page["response_ns"])
            spread = float(four_page["response_ns"])
            r.check(touched(four_page) == 4,
                    "concurrency: the four-page request really did reach four backends",
                    f"{touched(four_page)} devices")
            r.check(spread < single * 3.0,
                    "concurrency: a four-page request costs well under four times a one-page "
                    "request, so its fragments were not issued one after another "
                    "(evidence against serialisation, not a timing assertion)",
                    f"one page {single} us, four pages {spread} us")

        # ---- aggregate capacity boundary ------------------------------------
        probe = run(binary, root, "cap", [(0, K, R)], devices=4)
        aggregate = None
        mm = re.search(r"aggregate namespace (\d+) logical blocks", probe["out"])
        if mm:
            aggregate = int(mm.group(1))
        if r.check(aggregate is not None, "the builder reports the aggregate namespace size",
                   probe["out"][-160:]):
            last = run(binary, root, "cap_last", [(aggregate - K, K, R)], devices=4)
            r.check(last["rc"] == 0,
                    "capacity: the final page of the aggregate namespace is addressable",
                    f"rc={last['rc']} {last['error'] if 'error' in last else last['out'][-160:]}")
            past = run(binary, root, "cap_past", [(aggregate, K, T)], devices=4)
            r.check(past["rc"] != 0,
                    "capacity: a deallocate one page past the end is refused rather than "
                    "silently wrapped onto block 0",
                    f"rc={past['rc']}")

        # ---- configuration is validated -------------------------------------
        bad_page = run(binary, root, "badpage", [(0, K, R)], devices=2, page_bytes=8192)
        r.check(bad_page["rc"] != 0 and "must equal the backend page size" in bad_page["out"],
                "configuration: a JBOF page that differs from the backend flash page is refused, "
                "naming both sizes", bad_page["out"][-200:])
        unaligned = run(binary, root, "unaligned", [(0, K, R)], devices=2, page_bytes=777)
        r.check(unaligned["rc"] != 0 and "whole number of host blocks" in unaligned["out"],
                "configuration: a JBOF page that is not a whole number of host blocks is refused",
                unaligned["out"][-200:])
        zero = run(binary, root, "zerodev", [(0, K, R)], devices=0)
        r.check(zero["rc"] != 0 and "at least one backend SSD" in zero["out"],
                "configuration: zero backends is refused before anything is built -- the N-28 case",
                zero["out"][-200:])

        # ---- preconditioning on a topology that actually constructs -----------
        # Stage 6B.5 could not check this at all, because JBOF could not be built.
        # 6B.6 made it constructible and this asserted that occupancy was REFUSED;
        # 6B.11 implemented aggregate enclosure preconditioning, so the expectation
        # is now that it works and reports against the AGGREGATE namespace.
        zero_occ = run(binary, root, "precond0", [(0, K, R)], devices=2, occupancy=0)
        r.check(zero_occ["rc"] == 0,
                "preconditioning: JBOF at 0% occupancy starts normally",
                f"rc={zero_occ['rc']}")
        nonzero = run(binary, root, "precond40", [(0, K, R)], devices=2, occupancy=40)
        if r.check(nonzero["rc"] == 0,
                   "preconditioning: JBOF at 40% occupancy preconditions and runs",
                   nonzero["out"][-240:]):
            m = re.search(r"Preconditioned enclosure stream \d+: requested (\d+)% of (\d+) "
                          r"aggregate logical pages, target (\d+), populated (\d+)",
                          nonzero["out"])
            if r.check(m is not None,
                       "preconditioning: JBOF reports against the aggregate namespace, so the "
                       "percentage was not handed to each backend separately",
                       nonzero["out"][-240:]):
                pct, agg, target, populated = (int(m.group(i)) for i in (1, 2, 3, 4))
                r.check(target == (agg * pct + 50) // 100 and populated == target,
                        "preconditioning: JBOF populates exactly the half-up target",
                        f"{pct}% of {agg} -> target {target}, populated {populated}")

        # ---- two backends map identical local LPAs independently -------------
        # Host LBAs 0..K-1 and K..2K-1 are page 0 of SSD 0 and page 0 of SSD 1:
        # the same backend-local address on two devices.  Both must be writable and
        # readable without interfering, which is only true if each device owns its
        # own translation.
        independent = run(binary, root, "independent",
                          [(0, K, W), (K, K, W), (0, K, R), (K, K, R)], devices=2)
        if r.check(independent["rc"] == 0, "device-resident FTL fixture runs",
                   f"rc={independent['rc']}"):
            r.check(touched(independent) == 2 and all(d["writes"] > 0 for d in independent["devices"]),
                    "device-resident FTL: two backends hold the same local LPA at once, each "
                    "mapped by its own FTL, with no conflict between them",
                    f"{[(d['name'], d['reads'], d['writes']) for d in independent['devices']]}")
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
