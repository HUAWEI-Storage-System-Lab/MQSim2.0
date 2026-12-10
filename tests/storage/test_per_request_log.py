#!/usr/bin/env python3
"""Per-request completion log: one row per completed host request.

WHY IT EXISTS.  The built-in response-time log is averaged over a period, so it
cannot answer "when did THIS request finish".  Every question of the form "what
was the latency of the request that touched LBA X" needs a per-request record,
and the base flows - trace and synthetic - had none.  The KV and MoE flows
already emit their own per-request CSVs; this fills the gap for everything else.

DEFAULT OFF.  `Enable_PerRequest_Logging` defaults to false, and the checks below
assert that with it off the simulator writes no such file and produces a
byte-identical result document.  That is the whole contract of instrumentation:
disabled must equal current behaviour.

WHAT A ROW MEANS.  Times are nanoseconds, the simulator's own unit.
`device_response_ns` is completion minus enqueue; `end_to_end_ns` is completion
minus arrival plus the host completion-check delay, so end-to-end is normally the
larger of the two.  `type` is READ, WRITE or TRIM - a deallocate is named rather
than folded into WRITE, because Read_Request_Count and Write_Request_Count count
it as neither.
"""
from __future__ import annotations

import argparse
import csv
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
SECTORS_PER_PAGE = 32
W, R, T = 0, 1, 2


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def workload_xml(trace_name: str) -> str:
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_Trace_Based>
			<Priority_Class>HIGH</Priority_Class>
			<Stream_Details>
				<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
				<Channel_IDs>0,1,2,3</Channel_IDs><Chip_IDs>0,1</Chip_IDs>
				<Die_IDs>0,1</Die_IDs><Plane_IDs>0,1</Plane_IDs>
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


def run(binary: Path, root: Path, name: str, ops, enabled: bool) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = (REPO / "ssdconfig.xml").read_text()
    # Static wear levelling is held OFF for stabilization and regression runs
    # while the N-64 convergence problem is open.  Forced here rather than in
    # the configuration itself because this harness starts from the root
    # ssdconfig.xml, which is a user-facing example and is left untouched.
    cfg = re.sub(r"<Static_Wearleveling_Enabled>\w+</Static_Wearleveling_Enabled>",
                 "<Static_Wearleveling_Enabled>false</Static_Wearleveling_Enabled>", cfg)
    # The flag lives in the host parameter set, beside the period-averaged one.
    cfg = cfg.replace("<Enable_ResponseTime_Logging>",
                      f"<Enable_PerRequest_Logging>{'true' if enabled else 'false'}"
                      f"</Enable_PerRequest_Logging>\n\t\t\t<Enable_ResponseTime_Logging>", 1)
    (d / "ssdconfig.xml").write_text(cfg)
    t, rows = 0, []
    for lba, size, ty in ops:
        t += 100
        rows.append(f"{t} 0 {lba} {size} {ty}")
    (d / "t.trace").write_text("\n".join(rows) + "\n")
    (d / "workload.xml").write_text(workload_xml("t.trace"))
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=1800, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    res = d / "workload_scenario_1.xml"
    logs = sorted(d.glob("*.requests.csv"))
    return {"rc": p.returncode, "out": p.stdout + p.stderr, "dir": d,
            "xml": res.read_text() if res.exists() else "", "logs": logs}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-reqlog-"))
    P = SECTORS_PER_PAGE
    try:
        # Eight writes, two reads, three deallocates: all three types, and a
        # count no ambiguity can explain away.
        ops = [(i * P, P, W) for i in range(8)]
        ops += [(0, P, R), (P, P, R)]
        ops += [(2 * P, P, T), (3 * P, P, T), (4 * P, P, T)]
        expect = len(ops)

        off = run(binary, root, "off", ops, enabled=False)
        on = run(binary, root, "on", ops, enabled=True)

        r.check(off["rc"] == 0 and on["rc"] == 0,
                "per-request log: the fixture runs with logging off and on",
                f"off rc={off['rc']}, on rc={on['rc']}")

        # ---- default-off contract -------------------------------------------
        r.check(not off["logs"],
                "DISABLED writes no per-request file at all",
                f"found {[p.name for p in off['logs']]}")
        r.check(off["xml"] and off["xml"] == on["xml"],
                "DISABLED and ENABLED produce a byte-identical result document, so the "
                "logging changes no simulated behaviour", "")

        # ---- the log itself --------------------------------------------------
        if r.check(len(on["logs"]) == 1,
                   "ENABLED writes exactly one per-request file, for the one flow",
                   f"{[p.name for p in on['logs']]}"):
            path = on["logs"][0]
            r.check(path.name.endswith(".flow0.requests.csv"),
                    "the file is named for the flow index, not the flow ID - a trace flow's "
                    "ID carries the trace path and would not open", path.name)
            rows = list(csv.DictReader(path.read_text().splitlines()))
            r.check(len(rows) == expect,
                    f"one row per completed request: {expect} expected",
                    f"{len(rows)} rows")
            types = [q["type"] for q in rows]
            r.check(types.count("READ") == 2 and types.count("WRITE") == 8
                    and types.count("TRIM") == 3,
                    "every request type is named, and a deallocate is TRIM rather than "
                    "being folded into WRITE", f"{ {t: types.count(t) for t in set(types)} }")
            # Internal consistency, per row.
            bad_order = [q for q in rows
                         if not (int(q["arrival_ns"]) <= int(q["enqueue_ns"])
                                 <= int(q["completion_ns"]))]
            r.check(not bad_order,
                    "each row is internally consistent: arrival <= enqueue <= completion",
                    f"{len(bad_order)} rows out of order")
            bad_dev = [q for q in rows
                       if int(q["device_response_ns"])
                       != int(q["completion_ns"]) - int(q["enqueue_ns"])]
            r.check(not bad_dev,
                    "device_response_ns equals completion minus enqueue",
                    f"{len(bad_dev)} rows disagree")
            bad_e2e = [q for q in rows
                       if int(q["end_to_end_ns"]) < int(q["device_response_ns"])]
            r.check(not bad_e2e,
                    "end_to_end_ns is never smaller than device_response_ns",
                    f"{len(bad_e2e)} rows disagree")
            # No request logged twice, none missing: the LBAs the trace names must
            # each appear exactly as often as they were issued.
            issued = {}
            for lba, _, _ in ops:
                issued[lba] = issued.get(lba, 0) + 1
            logged = {}
            for q in rows:
                lba = int(q["lba"])
                logged[lba] = logged.get(lba, 0) + 1
            r.check(issued == logged,
                    "every issued LBA appears exactly as many times as it was issued - no "
                    "duplicate and no missing terminal record",
                    f"issued {sorted(issued.items())} vs logged {sorted(logged.items())}")
            r.check(all(int(q["sectors"]) == P for q in rows),
                    "the sector count is recorded", "")

        # ---- determinism -----------------------------------------------------
        again = run(binary, root, "again", ops, enabled=True)
        if on["logs"] and again["logs"]:
            r.check(on["logs"][0].read_text() == again["logs"][0].read_text(),
                    "two runs of the same fixture produce a byte-identical log", "")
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
