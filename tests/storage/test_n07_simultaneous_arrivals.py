#!/usr/bin/env python3
"""Requests that arrive at the same instant are all serviced, exactly once each.

N-07 was a type/naming mismatch, not data loss: the host software request queues
were declared `std::unordered_map<sim_time_type, HostIORequest*>` while being
keyed by the uint16_t command identifier.  Read literally that declaration says
two requests arriving at one instant cannot both be outstanding.  They can, and
they must be, and this is the system-level statement of that contract.

The cell is built so the claim is not vacuous.  A trace flow takes its arrival
times from the trace file, so the timestamps are chosen rather than emergent:
each flow issues GROUPS bursts of PER requests that share one timestamp exactly,
and the two flows use the same timestamps, so ties occur both within a flow and
across flows.  The checks below first prove the ties are there -- distinct
arrival instants must be far fewer than requests, and the largest tie group must
be PER -- and only then assert that nothing was lost.

Evidence comes from the per-request log, which writes one row per completion.
Row count is therefore the serviced count, and a request that was dropped,
merged into a sibling or completed twice shows up as a row count that disagrees
with Request_Count, or as an LBA that appears other than once.

Exercises the host IOFlow request queue end to end.  It does not reach the
device's own queues, which are separately covered.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

SECTORS_PER_PAGE = 8
GROUPS = 12          # bursts per flow
PER = 4              # requests sharing one arrival instant
FLOWS = 2

TRACE_FLOW = """		<IO_Flow_Parameter_Set_Trace_Based>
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
			<File_Path>{trace}</File_Path>
			<Percentage_To_Be_Executed>100</Percentage_To_Be_Executed>
			<Relay_Count>1</Relay_Count>
			<Time_Unit>MICROSECOND</Time_Unit>
			<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
			<FDPPlacementHandle>0</FDPPlacementHandle>
		</IO_Flow_Parameter_Set_Trace_Based>
"""


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok

    def report(self):
        for what, _ in self.passed:
            print(f"  PASS   {what}")
        for what, detail in self.failed:
            print(f"  FAIL   {what}")
            if detail:
                print(f"           {detail}")
        print("=" * 74)
        print(f"  passed {len(self.passed)}   failed {len(self.failed)}")
        print("RESULT: " + ("PASS" if not self.failed else "FAIL"))
        return 0 if not self.failed else 1


def workload_xml(traces) -> str:
    return ('<?xml version="1.0" encoding="us-ascii"?>\n<MQSim_IO_Scenarios>\n\t<IO_Scenario>\n'
            + "".join(TRACE_FLOW.format(trace=t) for t in traces)
            + "\t</IO_Scenario>\n</MQSim_IO_Scenarios>\n")


def build_traces():
    """One trace per flow; GROUPS bursts of PER requests sharing a timestamp."""
    traces, rows_per, lbas_per = [], [], []
    for f in range(FLOWS):
        rows, lbas = [], []
        for g in range(GROUPS):
            t = 100 * (g + 1)                      # microseconds, shared by the burst
            for k in range(PER):
                lba = (f * 1000 + g * PER + k) * SECTORS_PER_PAGE
                rows.append(f"{t} 0 {lba} {SECTORS_PER_PAGE} {0 if k % 2 else 1}")
                lbas.append(lba)
        traces.append(f"f{f}.trace")
        rows_per.append(rows)
        lbas_per.append(lbas)
    return traces, rows_per, lbas_per


def run(binary: Path, d: Path, traces, rows_per) -> dict:
    d.mkdir(parents=True, exist_ok=True)
    cfg = (REPO / "ssdconfig.xml").read_text()
    # Static wear levelling is held OFF for stabilization and regression runs
    # while the N-64 convergence problem is open.  Forced here rather than in
    # the configuration itself because this harness starts from the root
    # ssdconfig.xml, which is a user-facing example and is left untouched.
    cfg = re.sub(r"<Static_Wearleveling_Enabled>\w+</Static_Wearleveling_Enabled>",
                 "<Static_Wearleveling_Enabled>false</Static_Wearleveling_Enabled>", cfg)
    # One row per completion is what makes "serviced exactly once" observable.
    cfg = cfg.replace("<Enable_ResponseTime_Logging>",
                      "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>\n\t\t\t"
                      "<Enable_ResponseTime_Logging>", 1)
    (d / "ssdconfig.xml").write_text(cfg)
    for t, rows in zip(traces, rows_per):
        (d / t).write_text("\n".join(rows) + "\n")
    (d / "workload.xml").write_text(workload_xml(traces))
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=1800, label=f"{_MqsimPath(__file__).stem}:run")
    res = d / "workload_scenario_1.xml"
    return {"rc": p.returncode,
            "out": p.stdout + p.stderr,
            "xml": res.read_text() if res.exists() else "",
            "logs": sorted(d.glob("*.requests.csv"))}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()

    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-n07-"))
    traces, rows_per, lbas_per = build_traces()
    expected = GROUPS * PER

    first = run(binary, root / "run1", traces, rows_per)
    if not r.check(first["rc"] == 0, "the simultaneous-arrival cell runs to completion",
                   f"rc={first['rc']} {first['out'][-600:]}"):
        return r.report()

    generated = [int(m) for m in re.findall(r"<Request_Count>(\d+)</Request_Count>", first["xml"])]
    r.check(generated[:FLOWS] == [expected] * FLOWS,
            f"each of the {FLOWS} flows generated all {expected} of its requests",
            f"Request_Count per flow = {generated[:FLOWS]}")
    r.check(len(first["logs"]) == FLOWS,
            f"each flow wrote its own per-request log", f"logs={[l.name for l in first['logs']]}")

    all_instants = []
    for index, log in enumerate(first["logs"]):
        rows = log.read_text().strip().split("\n")[1:]
        arrivals = [row.split(",")[0] for row in rows]
        lbas = [int(row.split(",")[5]) for row in rows]
        groups = Counter(arrivals)
        all_instants += arrivals

        # The cell has to actually contain ties before "no request is lost to a
        # tie" means anything.
        r.check(len(groups) == GROUPS and max(groups.values()) == PER,
                f"flow {index}: the cell really does tie requests -- {expected} requests "
                f"land on {GROUPS} arrival instants, {PER} to an instant",
                f"distinct instants={len(groups)} largest group={max(groups.values()) if groups else 0}")

        r.check(len(rows) == expected,
                f"flow {index}: every request it generated was serviced -- one completion row each",
                f"serviced rows={len(rows)} expected={expected}")
        # Each flow's trace addresses are mapped into that flow's own slice of the
        # device, so the logged address is the issued one plus a per-flow base.
        # Comparing both sequences relative to their own minimum is offset-blind
        # and still says "these are the addresses that were issued, all of them,
        # and nothing else".
        issued = sorted(lbas_per[index])
        serviced = sorted(lbas)
        r.check(serviced and [x - serviced[0] for x in serviced] == [x - issued[0] for x in issued],
                f"flow {index}: the serviced requests are exactly the ones issued, no address "
                f"dropped and none invented",
                f"serviced {len(serviced)} addresses spanning "
                f"{(serviced[-1] - serviced[0]) if serviced else 0}, issued {len(issued)} "
                f"spanning {issued[-1] - issued[0]}")
        duplicated = [lba for lba, n in Counter(lbas).items() if n != 1]
        r.check(not duplicated,
                f"flow {index}: no request completed twice",
                f"addresses with other than one completion: {duplicated[:8]}")

    r.check(len(set(all_instants)) == GROUPS,
            "the two flows arrive on the SAME instants, so ties span flows as well as sit "
            "inside one",
            f"distinct instants across both flows={len(set(all_instants))}")

    second = run(binary, root / "run2", traces, rows_per)
    r.check(second["rc"] == 0, "a second identical run also completes")
    r.check(first["xml"] == second["xml"],
            "two runs of the simultaneous-arrival cell produce a byte-identical result document")
    for a_log, b_log in zip(first["logs"], second["logs"]):
        r.check(a_log.read_text() == b_log.read_text(),
                f"two runs produce a byte-identical {a_log.name.split('.')[-3]} request log")

    return r.report()


if __name__ == "__main__":
    sys.exit(main())
