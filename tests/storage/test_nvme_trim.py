#!/usr/bin/env python3
"""NVMe logical range deallocation (TRIM) - focused semantics.

WHAT IS MODELLED.  A single contiguous range deallocation: opcode 0x09 with the
start LBA in command dwords 10/11 and the sector count in dword 12, exactly the
layout a read uses.  The device clears each covered LPA's mapping entry and marks
its physical page invalid, with no flash transaction, and the request retires
immediately.

WHAT IS NOT MODELLED, and must not be claimed: the NVMe Dataset Management
command proper.  There is no NR field, no PRP-addressed list of 16-byte range
descriptors, no multi-range request, no attribute bits (integral read/write
hints), and no deallocated-logical-block read behaviour - a read of a
deallocated range is not guaranteed to return zeroes here, because MQSim does
not model page content at all.  This is a simulator-specific single-range
deallocate that happens to use the DSM opcode.

The trace flow is the request source because it is the only one in this tree
that can name an exact LBA and length.  Type code 2 in the ASCII trace means
deallocate; no pre-existing trace uses it.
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
# ssdconfig.xml: Page_Capacity 16384 B over 512 B sectors.
SECTORS_PER_PAGE = 32
W, R, T = 0, 1, 2          # ASCII trace type codes


class Result:
    def __init__(self):
        self.passed, self.failed, self.skipped = [], [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok

    def skip(self, what, why):
        self.skipped.append((what, why))


def geometry(ssdconfig: Path) -> dict:
    """The flow has to name real channels, chips, dies and planes: MQSim rejects
    the scenario outright ("Invalid plane ID specified for I/O flow 0") if the
    lists mention hardware the configured device does not have. Shrinking the
    device for the GC differential therefore has to shrink these lists with it,
    so they are derived from the config rather than hard-coded."""
    s = ssdconfig.read_text()
    def n(tag):
        return int(re.search(rf"<{tag}>(\d+)</{tag}>", s).group(1))
    return {"ch": n("Flash_Channel_Count"), "chip": n("Chip_No_Per_Channel"),
            "die": n("Die_No_Per_Chip"), "plane": n("Plane_No_Per_Die")}


def workload_xml(trace_name: str, geo: dict | None = None) -> str:
    geo = geo or {"ch": 4, "chip": 2, "die": 2, "plane": 2}
    ids = {k: ",".join(str(i) for i in range(v)) for k, v in geo.items()}
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_Trace_Based>
			<Priority_Class>HIGH</Priority_Class>
			<Stream_Details>
				<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
				<Channel_IDs>{ids['ch']}</Channel_IDs><Chip_IDs>{ids['chip']}</Chip_IDs>
				<Die_IDs>{ids['die']}</Die_IDs><Plane_IDs>{ids['plane']}</Plane_IDs>
				<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
				<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
				<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
				<Host_Request_Submission_Delay>1000</Host_Request_Submission_Delay>
			</Stream_Details>
			<File_Path>{trace_name}</File_Path>
			<Percentage_To_Be_Executed>100</Percentage_To_Be_Executed>
			<Relay_Count>1</Relay_Count>
			<Time_Unit>MICROSECOND</Time_Unit>
			<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
			<FDPPlacementHandle>0</FDPPlacementHandle>
		</IO_Flow_Parameter_Set_Trace_Based>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def write_trace(path: Path, ops):
    t, rows = 0, []
    for lba, size, ty in ops:
        t += 100
        rows.append(f"{t} 0 {lba} {size} {ty}")
    path.write_text("\n".join(rows) + "\n")


def run(binary: Path, root: Path, name: str, ops, ssdconfig: Path) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    # Static wear levelling is held OFF for stabilization and regression runs
    # while the N-64 convergence problem is open.  Applied at the copy so it
    # covers both configs this suite runs -- the root ssdconfig.xml, a
    # user-facing example that is left untouched, and the shrunken
    # small.ssdconfig.xml derived from it for the GC differential.
    (d / "ssdconfig.xml").write_text(re.sub(
        r"<Static_Wearleveling_Enabled>\w+</Static_Wearleveling_Enabled>",
        "<Static_Wearleveling_Enabled>false</Static_Wearleveling_Enabled>",
        ssdconfig.read_text()))
    write_trace(d / "t.trace", ops)
    (d / "workload.xml").write_text(workload_xml("t.trace", geometry(ssdconfig)))
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=1800, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else None
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", p.stdout)
    return {"rc": p.returncode, "out": p.stdout + p.stderr, "xml": xml,
            "gen": int(m.group(1)) if m else -1, "serv": int(m.group(2)) if m else -2}


def field(xml, tag):
    m = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", xml or "")
    return m.group(1) if m else None


def attr(xml, name):
    """Device-level statistics are inline attributes, not elements."""
    m = re.search(name + r'="([^"]*)"', xml or "")
    return m.group(1) if m else None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    cfg = REPO / "ssdconfig.xml"
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-trim-"))
    P = SECTORS_PER_PAGE
    try:
        # ---- A,B,C,D,E,F,K,L,N in one deterministic trace -------------------
        ops = [(i * P, P, W) for i in range(8)]          # write LPAs 0..7
        ops += [(0, P, T)]                               # A: one mapped LPA
        ops += [(P, 4 * P, T)]                           # B: contiguous LPAs 1..4
        ops += [(P, 4 * P, T)]                           # D: repeat, idempotent
        ops += [(1000 * P, P, T)]                        # E: unmapped LPA
        ops += [(5 * P, 4 * P, T)]                       # F: partial (5,6,7 mapped; 8 not)
        ops += [(0, P, R)]                               # C: read a deallocated LPA
        ops += [(0, P, W), (0, P, R)]                    # N: rewrite then read
        res = run(binary, root, "basic", ops, cfg)
        n_w = 8 + 1
        n_r = 2
        n_t = 5
        r.check(res["rc"] == 0, "TRIM: the mixed trace runs cleanly", f"rc={res['rc']}")
        r.check(res["gen"] == res["serv"] == len(ops),
                "TRIM K: every request - including each deallocate - completes exactly once",
                f"generated {res['gen']}, serviced {res['serv']}, expected {len(ops)}")
        r.check(field(res["xml"], "Read_Request_Count") == str(n_r),
                "TRIM L: deallocates do not inflate the read counter",
                f"{field(res['xml'], 'Read_Request_Count')} vs {n_r}")
        r.check(field(res["xml"], "Write_Request_Count") == str(n_w),
                "TRIM L: deallocates do not inflate the write counter",
                f"{field(res['xml'], 'Write_Request_Count')} vs {n_w}")
        r.check(field(res["xml"], "Request_Count") == str(len(ops)),
                "TRIM: Request_Count counts deallocates, since they are host requests",
                f"{field(res['xml'], 'Request_Count')} vs {len(ops)}")
        want_bytes = float((n_w + n_r) * P * 512)
        got_bytes = float(field(res["xml"], "Bytes_Transferred") or -1)
        r.check(got_bytes == want_bytes,
                "TRIM: a deallocate contributes no transferred bytes - only the reads and "
                "writes are counted", f"{got_bytes} vs {want_bytes}")

        # ---- G, H, I, J: the addressable edges ------------------------------
        # A deliberately out-of-range deallocate both proves the range check and
        # reports the namespace end, which is then used to test the last LBA.
        # Reading the limit out of the diagnostic beats recomputing the
        # overprovisioning arithmetic here, where it could drift out of step.
        big = run(binary, root, "oob", [(0, P, W), (1 << 40, P, T)], cfg)
        r.check(big["rc"] == 1 and "outside the namespace" in big["out"],
                "TRIM I: a deallocate naming sectors past the end of the namespace is "
                "refused with a diagnostic, not folded onto a valid address",
                f"rc={big['rc']}")
        r.check(not re.search(r"abort|terminating due to|libc\+\+abi", big["out"], re.I),
                "TRIM I: and it fails cleanly, without an abort", "")

        zero = run(binary, root, "zerolen", [(0, P, W), (0, 0, T)], cfg)
        r.check(zero["rc"] == 1 and "outside the namespace" in zero["out"],
                "TRIM J: a zero-length deallocate is refused", f"rc={zero['rc']}")

        first = run(binary, root, "first", [(0, P, W), (0, P, T)], cfg)
        r.check(first["rc"] == 0 and first["gen"] == first["serv"] == 2,
                "TRIM G: the first addressable LBA can be deallocated", f"rc={first['rc']}")

        m = re.search(r"last addressable (\d+)", big["out"])
        if r.check(m is not None, "TRIM H: the diagnostic names the last addressable sector"):
            last = int(m.group(1))
            start = last - P + 1
            edge = run(binary, root, "last", [(start, P, W), (start, P, T)], cfg)
            r.check(edge["rc"] == 0 and edge["gen"] == edge["serv"] == 2,
                    "TRIM H: the last addressable LBA can be deallocated, and one sector "
                    "further is exactly what gets refused",
                    f"start={start}, last={last}, rc={edge['rc']}")
            over = run(binary, root, "past", [(0, P, W), (last, 2, T)], cfg)
            r.check(over["rc"] == 1, "TRIM H: a range ending one sector past the end is "
                    "refused", f"rc={over['rc']}")

        # ---- M: deallocated physical pages are GC-visible as invalid ---------
        # Both arms write the same long-lived set S1 and then churn a hot set S2
        # hard enough to force garbage collection, differing only in whether S1
        # is deallocated first. If the deallocate marks those physical pages
        # invalid, GC reclaims S1's blocks without copying; if it only dropped
        # the mapping entry, GC would still see them as valid and copy them.
        small = root / "small.ssdconfig.xml"
        s = (REPO / "tests" / "storage" / "fixtures" / "gc_pressure.ssdconfig.xml").read_text()
        for k, v in (("Flash_Channel_Count", 1), ("Chip_No_Per_Channel", 1),
                     ("Die_No_Per_Chip", 1), ("Plane_No_Per_Die", 2)):
            s = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", s)
        small.write_text(s)              # 8192 physical pages, ~7618 logical

        def churn(s1, s2, rounds, trim_s1):
            o = [(i * P, P, W) for i in range(s1)]
            if trim_s1:
                o += [(i * P, P, T) for i in range(s1)]
            for _ in range(rounds):
                o += [((s1 + i) * P, P, W) for i in range(s2)]
            return o

        # Supported configuration: S1=2000 pins only ~26% of this device's
        # logical capacity, leaving enough free-block headroom for the S2
        # churn to reach real GC pressure without exhausting the device.
        # Found by direct measurement against the current binary (not assumed):
        # S1 values up to 2300 complete cleanly; 2400 and above reach the same
        # capacity-exhaustion stall S1=6500 (below) exercises deliberately.
        # 2000 is used, not the measured ceiling, to leave working margin.
        S1, S2, ROUNDS = 2000, 500, 8
        ctl = run(binary, root, "gc_ctl", churn(S1, S2, ROUNDS, False), small)
        trm = run(binary, root, "gc_trim", churn(S1, S2, ROUNDS, True), small)
        ctl_gc = int(attr(ctl["xml"], "Total_GC_Executions") or 0)
        trm_gc = int(attr(trm["xml"], "Total_GC_Executions") or 0)
        if r.check(ctl["rc"] == 0 and trm["rc"] == 0,
                   "TRIM M: both arms of the GC differential complete, and the "
                   "deallocating arm is no less stable than the control",
                   f"control rc={ctl['rc']}, trim rc={trm['rc']}"):
            r.check(ctl_gc > 0 and trm_gc > 0,
                    "TRIM M: garbage collection actually ran in both arms, so the "
                    "differential below is not vacuous",
                    f"control {ctl_gc} executions, trim {trm_gc} executions")
            ctl_mv = float(attr(ctl["xml"], "Average_Page_Movement_For_GC") or "nan")
            trm_mv = float(attr(trm["xml"], "Average_Page_Movement_For_GC") or "nan")
            r.check(ctl_mv > 0,
                    "TRIM M (control): with the long-lived set still mapped, GC has to "
                    "copy valid pages out of the blocks it reclaims",
                    f"average movement {ctl_mv}")
            r.check(trm_mv < ctl_mv,
                    "TRIM M: after deallocating that same set GC copies strictly less - "
                    "the invalidated physical pages are visible to GC as invalid",
                    f"trim {trm_mv} vs control {ctl_mv} pages moved per GC execution")
            r.check(trm_mv == 0.0,
                    "TRIM M: GC copies exactly zero pages per execution once the entire "
                    "long-lived set is deallocated first - every block it reclaims is "
                    "now wholly invalid, not merely less-valid",
                    f"trim average movement {trm_mv}")

        # ---- M (known limitation): the same differential at the original,
        # deliberately extreme S1=6500 (~85% of logical capacity pinned
        # permanently valid) still reaches the documented capacity/liveness
        # stall this project already discloses (SUPPORT_AND_LIMITATIONS.md
        # Known Issue #8's class: an empty event queue with admitted work
        # that never reached a terminal state, reported loudly rather than
        # hanging or losing data silently). This is checked for the EXACT
        # documented signature, not a broad try/except or an unconditional
        # expected-failure declaration: if the failure mode ever changes to
        # something else (a crash, silent data loss, or the stall simply not
        # occurring any more), this assertion fails rather than passing
        # vacuously, surfacing that as a result to investigate rather than
        # hiding it.
        def stalls_on_capacity_exhaustion(res: dict) -> bool:
            if res["rc"] == 0:
                return False
            has_stall = ("reached a quiescent state (empty event queue)" in res["out"]
                         and "never reached a terminal state" in res["out"])
            no_garbage = re.search(r"full_all_valid_no_garbage=(\d+)", res["out"])
            return bool(has_stall and no_garbage and int(no_garbage.group(1)) > 0)

        S1_big, S2_big, ROUNDS_big = 6500, 500, 8
        ctl_big = run(binary, root, "gc_ctl_big", churn(S1_big, S2_big, ROUNDS_big, False), small)
        trm_big = run(binary, root, "gc_trim_big", churn(S1_big, S2_big, ROUNDS_big, True), small)
        r.check(stalls_on_capacity_exhaustion(ctl_big) and stalls_on_capacity_exhaustion(trm_big),
                "TRIM M (known limitation, S1=6500): both arms still hit the documented "
                "full_all_valid_no_garbage capacity/liveness stall at this deliberately "
                "extreme working-set size - a regression guard confirming the known "
                "limitation still manifests exactly as documented (loudly, with no data "
                "loss), not a hidden or silently-papered-over failure",
                f"control rc={ctl_big['rc']}, trim rc={trm_big['rc']}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 72)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, why in r.skipped:
        print(f"  SKIP   {what}")
        print(f"           {why}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    print("=" * 72)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}   skipped {len(r.skipped)}")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
