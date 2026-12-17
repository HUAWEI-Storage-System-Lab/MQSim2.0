#!/usr/bin/env python3
"""A5.6 Phase 6: statistics and provenance.

Targeted end-to-end verification for the additive fields this stage adds.
None of these assertions touch a pre-existing field's VALUE -- that is what
the preservation gates (KV fast gate's 54 unaffected per-field checks, the
full kv/moe suites, the byte-level kvgen_old/kvgen_new diff in the final
report) are for. This file is about the NEW fields being correct.

P6-3/P6-4 (A4STAT-03).  Physical_Commands_Submitted/Completed_Read/Write and
Physical_Bytes_Serviced_Read/Write, new fields at the HostInterface layer
(InputStreamBase, shared by NVMe and SATA), counted at the one authoritative
device-side submission/completion boundary every physical command -- split
child or not -- passes through exactly once. Verified here: an unsplit
request is 1 logical request and 1 physical command; a 70000-sector request
is 1 logical request, 2 physical commands, and the same total bytes on both
the logical (IOFlowBase) and physical (HostInterface) side.

P6-5 (A4STAT-04).  Workload_Window_Observed/Start/End/Seconds and
IOPS_Workload_Window*/Bandwidth_Workload_Window*, new fields on IOFlowBase.
Verified here: the window excludes preconditioning (its start is not
simulation time zero when preconditioning ran first), MoE's window captures
compute before its first fetch (IOFlowMoe's override), and an empty/
zero-request workload reports Workload_Window_Observed=false with "N/A"
rates rather than a crash or a fabricated number.

P6-8.  SSDDevice.FTL.Preconditioning, new attributes exposing what was
previously console-only (the "Preconditioned stream N: ..." PRINT_MESSAGE,
unchanged and still present).

P6-2/P6-9.  Logical_Requests_Outstanding_At_End, new unconditional field.
"""
from __future__ import annotations

import argparse
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

sys.path.insert(0, str(REPO / "tests" / "common"))
from live_exec import run_live  # noqa: E402


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


KV = _load("kv_run_tests_p6", REPO / "tests" / "kv" / "run_tests.py")
MOE = _load("moe_run_tests_p6", REPO / "tests" / "moe" / "run_tests.py")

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


def field(text, tag):
    m = re.search(r"<" + tag + r">([^<]*)</" + tag + r">", text or "")
    return m.group(1) if m else None


def num(text, tag, default=-1):
    v = field(text, tag)
    try:
        return float(v) if v is not None and v not in ("N/A",) else default
    except ValueError:
        return default


def precond_attrs(text, stream_id=0):
    """The one SSDDevice.FTL.Preconditioning element for `stream_id`, as a dict
    of its XML ATTRIBUTES (this element uses attribute syntax, unlike the
    child-element fields `field()`/`num()` above read)."""
    for m in re.finditer(r"<SSDDevice\.FTL\.Preconditioning\s+([^>]*)/>", text or ""):
        attrs = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))
        if attrs.get("Stream_ID") == str(stream_id):
            return attrs
    return None


def small_kvgen_config(enable_preconditioning=True) -> str:
    cfg = KV.SSDCONFIG.read_text()
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 f"<Enabled_Preconditioning>{'true' if enable_preconditioning else 'false'}</Enabled_Preconditioning>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    return cfg


def small_kvgen_workload(occupancy: int, limit: int = 6) -> str:
    wl = KV.kvgen_xml(limit=limit)
    wl = wl.replace("<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>",
                     f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>")
    wl = wl.replace("<Channel_IDs>0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15</Channel_IDs>",
                     "<Channel_IDs>0,1,2,3</Channel_IDs>")
    wl = wl.replace("<Chip_IDs>0,1</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>")
    wl = wl.replace("<Die_IDs>0,1</Die_IDs>", "<Die_IDs>0</Die_IDs>")
    wl = wl.replace("<Plane_IDs>0,1,2,3</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>")
    return wl


def run(binary: Path, root: Path, name: str, ssdconfig: str, workload: str, timeout=240):
    # run_live() replaces a bare subprocess.run(capture_output=True)
    # -- this file's own 5 invocations were previously silent for however
    # long each one took (up to this file's own ~289s full-run total).
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(ssdconfig)
    (d / "workload.xml").write_text(workload)
    result = run_live([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                       cwd=d, stdin=subprocess.DEVNULL, timeout=timeout,
                       label=name, phase="simulate", log_dir=d)
    if result.timed_out:
        return {"rc": "TIMEOUT", "out": "", "xml": None}
    result_path = d / "workload_scenario_1.xml"
    xml = result_path.read_text() if result_path.is_file() else None
    stdout = result.stdout_path.read_text(errors="replace") if result.stdout_path else ""
    stderr = result.stderr_path.read_text(errors="replace") if result.stderr_path else ""
    return {"rc": result.returncode, "out": stdout + stderr, "xml": xml}


SYNTH_SSDCONFIG = REPO / "ssdconfig.xml"


def synth_workload(stop_time: int, total_requests: int, request_delay: int = 0) -> str:
    """A single synthetic flow, parameterised the way the shipped sample is,
    but with an explicit Host_Request_Submission_Delay so the workload's own
    first event can be pushed away from simulated time zero -- the thing this
    file's A4STAT-04 "window excludes preconditioning / does not start at t=0
    unless the workload truly does" checks need to tell apart from the
    lifetime denominator."""
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_Synthetic>
\t\t<Priority_Class>HIGH</Priority_Class>
\t\t<Stream_Details>
\t\t\t<Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>
\t\t\t<Channel_IDs>0,1,2,3</Channel_IDs>
\t\t\t<Chip_IDs>0</Chip_IDs>
\t\t\t<Die_IDs>0</Die_IDs>
\t\t\t<Plane_IDs>0,1</Plane_IDs>
\t\t\t<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
\t\t\t<Host_Request_Submission_Delay>{request_delay}</Host_Request_Submission_Delay>
\t\t</Stream_Details>
\t\t<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
\t\t<FDPPlacementHandle>0</FDPPlacementHandle>
\t\t<Generator_Type>QUEUE_DEPTH</Generator_Type>
\t\t<Working_Set_Percentage>100</Working_Set_Percentage>
\t\t<Read_Percentage>100</Read_Percentage>
\t\t<Address_Distribution_Type>RANDOM_UNIFORM</Address_Distribution_Type>
\t\t<Random_Generator_Seed>123</Random_Generator_Seed>
\t\t<Average_Request_Size>8</Average_Request_Size>
\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t<Seed>321</Seed>
\t\t<Average_No_of_Reqs_in_Queue>2</Average_No_of_Reqs_in_Queue>
\t\t<Bandwidth>131072</Bandwidth>
\t\t<Stop_Time>{stop_time}</Stop_Time>
\t\t<Total_Requests_To_Generate>{total_requests}</Total_Requests_To_Generate>
\t\t</IO_Flow_Parameter_Set_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN", "./MQSim"))
    args = ap.parse_args()
    binary = Path(args.binary).resolve()
    if not binary.exists():
        print(f"binary not found: {binary}")
        return 2

    r = Result()
    root = Path(tempfile.mkdtemp(prefix="p6-stats-"))
    try:
        # ---- P6-3: unsplit request = 1 logical, 1 physical command -----------
        small_cfg = small_kvgen_config(enable_preconditioning=False)
        res = run(binary, root, "kvgen-unsplit", small_cfg, small_kvgen_workload(0))
        if r.check(res["rc"] == 0 and res["xml"] is not None,
                   "unsplit KvGen run completes cleanly", f"rc={res['rc']}"):
            xml = res["xml"]
            # Write requests, not Request_Count: KvGen evictions are deallocates
            # (Trim_On_Evict), which count in Request_Count but issue no write
            # command (docs/OUTPUT_REFERENCE.md).
            logical = num(xml, "Write_Request_Count")
            phys_sub = num(xml, "Physical_Commands_Submitted_Write")
            phys_comp = num(xml, "Physical_Commands_Completed_Write")
            logical_bytes = num(xml, "Bytes_Transferred_Write")
            phys_bytes = num(xml, "Physical_Bytes_Serviced_Write")
            r.check(logical > 0 and phys_sub == logical and phys_comp == logical,
                    "unsplit: one physical command submitted AND completed per logical request",
                    f"logical={logical} phys_submitted={phys_sub} phys_completed={phys_comp}")
            r.check(logical_bytes == phys_bytes and logical_bytes > 0,
                    "unsplit: logical and physical byte totals reconcile exactly",
                    f"logical_bytes={logical_bytes} phys_bytes={phys_bytes}")
            r.check(num(xml, "Logical_Requests_Outstanding_At_End") == 0,
                    "unsplit: no logical requests outstanding at a clean run's end",
                    f"got {num(xml, 'Logical_Requests_Outstanding_At_End')}")

        # ---- P6-3: a 70000-sector request = 1 logical, 2 physical commands ----
        split_cfg = SYNTH_SSDCONFIG.read_text()
        split_wl = f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_Synthetic>
\t\t<Priority_Class>HIGH</Priority_Class>
\t\t<Stream_Details>
\t\t\t<Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>
\t\t\t<Channel_IDs>0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15</Channel_IDs>
\t\t\t<Chip_IDs>0,1</Chip_IDs>
\t\t\t<Die_IDs>0,1</Die_IDs>
\t\t\t<Plane_IDs>0,1,2,3</Plane_IDs>
\t\t\t<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
\t\t\t<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
\t\t</Stream_Details>
\t\t<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
\t\t<FDPPlacementHandle>0</FDPPlacementHandle>
\t\t<Generator_Type>QUEUE_DEPTH</Generator_Type>
\t\t<Working_Set_Percentage>100</Working_Set_Percentage>
\t\t<Read_Percentage>0</Read_Percentage>
\t\t<Address_Distribution_Type>STREAMING</Address_Distribution_Type>
\t\t<Random_Generator_Seed>123</Random_Generator_Seed>
\t\t<Average_Request_Size>70000</Average_Request_Size>
\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t<Seed>321</Seed>
\t\t<Average_No_of_Reqs_in_Queue>1</Average_No_of_Reqs_in_Queue>
\t\t<Bandwidth>131072</Bandwidth>
\t\t<Stop_Time>0</Stop_Time>
\t\t<Total_Requests_To_Generate>3</Total_Requests_To_Generate>
\t\t</IO_Flow_Parameter_Set_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""
        # IOFlowSynthetic::GenerateNextRequest checks Stop_Time OR
        # Total_Requests_To_Generate, never both (an `else if`) -- Stop_Time=0
        # is required for the request-count cap to apply at all.
        res = run(binary, root, "split-70000", split_cfg, split_wl)
        if r.check(res["rc"] == 0 and res["xml"] is not None,
                   "70000-sector split run completes cleanly", f"rc={res['rc']} out={res['out'][-300:]}"):
            xml = res["xml"]
            logical = num(xml, "Request_Count")
            phys_sub = num(xml, "Physical_Commands_Submitted_Write")
            logical_bytes = num(xml, "Bytes_Transferred_Write")
            phys_bytes = num(xml, "Physical_Bytes_Serviced_Write")
            r.check(logical == 3, "split: three logical requests, counted once each despite splitting",
                    f"got {logical}")
            r.check(phys_sub == 6, "split: 70000 sectors > 65535 splits into exactly 2 physical "
                    "commands each, so 3 requests submit 6 physical commands",
                    f"got {phys_sub}")
            r.check(logical_bytes == phys_bytes and logical_bytes == 3 * 70000 * 512,
                    "split: logical and physical byte totals reconcile exactly "
                    "(split bytes counted once, not per child)",
                    f"logical_bytes={logical_bytes} phys_bytes={phys_bytes} "
                    f"want={3 * 70000 * 512}")

        # ---- P6-5: observation window excludes preconditioning, starts late --
        precond_cfg = small_kvgen_config(enable_preconditioning=True)
        res = run(binary, root, "window-with-precond", precond_cfg, small_kvgen_workload(20))
        if r.check(res["rc"] == 0 and res["xml"] is not None,
                   "20%-occupancy preconditioned KvGen run completes cleanly", f"rc={res['rc']}"):
            xml = res["xml"]
            r.check(field(xml, "Workload_Window_Observed") == "true",
                    "preconditioned run: a workload window was observed", xml and xml[:200])
            start = num(xml, "Workload_Window_Start")
            r.check(start > 0,
                    "preconditioned run: window does not start at simulated time zero "
                    "(preconditioning is non-timed and excluded; the window starts at this "
                    "flow's own first submitted request)",
                    f"Workload_Window_Start={start}")
            pre = precond_attrs(xml, stream_id=0)
            r.check(pre is not None and pre.get("Requested_Total_Occupancy_Percent") == "20",
                    "preconditioning occupancy is exposed in the result XML "
                    "(SSDDevice.FTL.Preconditioning), not console-only",
                    f"{pre}")
            if pre:
                r.check(pre.get("Selected_Pages") == pre.get("Mapped_Pages") == pre.get("Target_Pages"),
                        "preconditioning: target/selected/mapped pages agree exactly",
                        f"{pre}")
            window_iops = num(xml, "IOPS_Workload_Window")
            lifetime_iops = num(xml, "IOPS")
            r.check(window_iops >= lifetime_iops > 0,
                    "workload-window IOPS is at least the lifetime IOPS (same work, a window "
                    "that excludes preconditioning and any leading idle time is never longer "
                    "than the full simulated lifetime)",
                    f"window={window_iops} lifetime={lifetime_iops}")

        # ---- P6-5: empty/zero-request workload --------------------------------
        empty_cfg = SYNTH_SSDCONFIG.read_text()
        # Stop_Time=0 is required for Total_Requests_To_Generate to take
        # effect at all -- see IOFlowSynthetic::GenerateNextRequest's `else
        # if`, which never checks the request count while Stop_Time > 0.
        empty_wl = synth_workload(stop_time=0, total_requests=0)
        res = run(binary, root, "empty-workload", empty_cfg, empty_wl, timeout=60)
        if r.check(res["rc"] == 0 and res["xml"] is not None,
                   "zero-request (Total_Requests_To_Generate=0) workload completes cleanly",
                   f"rc={res['rc']} out={res['out'][-300:]}"):
            xml = res["xml"]
            r.check(field(xml, "Workload_Window_Observed") == "false",
                    "zero-request workload: no workload window was observed (truthfully, "
                    "not a fabricated zero-duration one)",
                    f"Workload_Window_Observed={field(xml, 'Workload_Window_Observed')}")
            r.check(field(xml, "IOPS_Workload_Window") == "N/A",
                    "zero-request workload: window-based IOPS is N/A, not inf/NaN/0",
                    f"IOPS_Workload_Window={field(xml, 'IOPS_Workload_Window')}")

        # ---- P6-5: MoE -- compute can precede the first fetch ------------------
        moe_cfg = MOE.SSDCONFIG.read_text()
        moe_cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                          "<Enabled_Preconditioning>false</Enabled_Preconditioning>", moe_cfg)
        moe_wl = MOE.moe_xml(trace=MOE.TRACES / "moe_two_layers.jsonl",
                              steps_out="steps.csv", fetches_out="fetches.csv")
        res = run(binary, root, "moe-window", moe_cfg, moe_wl, timeout=120)
        if r.check(res["rc"] == 0 and res["xml"] is not None,
                   "MoE two_layers run completes cleanly", f"rc={res['rc']}"):
            xml = res["xml"]
            r.check(field(xml, "Workload_Window_Observed") == "true",
                    "MoE: a workload window was observed", "")
            win_start = num(xml, "Workload_Window_Start")
            win_end = num(xml, "Workload_Window_End")
            fetches = (root / "moe-window" / "fetches.csv")
            steps = (root / "moe-window" / "steps.csv")
            if fetches.is_file() and steps.is_file():
                fetch_rows = fetches.read_text().strip().splitlines()[1:]
                step_rows = steps.read_text().strip().splitlines()[1:]
                # fetches.csv header: step,layer,expert,commands,start_ns,end_ns,device_ns,issue
                first_fetch_start = min(int(row.split(",")[4]) for row in fetch_rows) if fetch_rows else None
                last_step_end = max(int(row.split(",")[5]) for row in step_rows) if step_rows else None
                if first_fetch_start is not None:
                    r.check(win_start <= first_fetch_start,
                            "MoE: workload window starts at or before the first fetch's own "
                            "submission (compute may precede the first fetch)",
                            f"window_start={win_start} first_fetch_start={first_fetch_start}")
                if last_step_end is not None:
                    r.check(win_end >= last_step_end,
                            "MoE: workload window ends at or after the last step's own "
                            "completion (compute may follow the last fetch)",
                            f"window_end={win_end} last_step_end={last_step_end}")
    finally:
        import shutil
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 78)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"         {detail}")
    print("=" * 78)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: PASS" if not r.failed else "RESULT: FAIL")
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
