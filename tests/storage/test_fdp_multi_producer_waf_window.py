#!/usr/bin/env python3
"""P2.4 FDP multi-producer generator, Stage B2: same-run windowed-WAF accounting.

SUPERSEDES the dual-run (two separate simulations, subtracted) technique this
file previously used. Stage B2's own investigation proved that approach
invalid: host-level completion (which gated the old Stage B1 phase boundary)
fires long before the corresponding physical NAND program actually completes
-- confirmed concretely on this exact geometry, where the dual-run boundary
read Issued_UserIO_Flash_Program_Transaction=1 at the instant phase 1 was
released, when the true, physically-settled value was 32. Do not revert to
that technique; its own numbers are not trustworthy evidence of a measurement
window, even though the surrounding test machinery (geometry, seeds, workload
shape) carries over unchanged.

This file now runs ONE simulation. IOFlowMultiProducerSynthetic's own
physical-quiescence barrier (src/host/IOFlows/IOFlowMultiProducerSynthetic.cpp,
registered as the engine's PhaseBarrierObserver) withholds INV's (phase 1)
first request until the device has reached genuine physical quiescence: no
outstanding TSU transactions, no busy/suspended PHY channel or chip, no
admitted GC/fold-back episode, no parked overfull write (FTL::
HasOutstandingPhysicalWork, aggregating four read-only accessors added for
this purpose) -- not merely until SEQ's own host requests have all been
serviced, which is strictly earlier and was exactly the old technique's flaw.
At that exact moment it snapshots Issued_UserIO/GC/Mapping_Flash_Program_
Transaction and reports them as a new, additive
<MultiProducer.PhaseBoundary Phase_From="0" Phase_To="1" .../> XML element,
then (same simulation, same event) actively resumes INV's own generation --
no second run, no subtraction, no reliance on a host completion that will
never arrive once SEQ is fully drained.

A second PhaseBoundary element, Terminal="true", is emitted once INV's own
phase also reaches physical quiescence at the end of the run -- the terminal
drain this stage's own design requires before a phased experiment may be
considered complete.

Window_X = terminal_snapshot.X - transition_snapshot.X, both read from ONE
run's own XML report. Cumulative WAF (the whole run, unchanged, already-
existing Issued_* counters from the ordinary <SSDDevice.FTL> block) is
reported as a clearly separate metric, never conflated with the windowed one.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

# Same small, deterministic, GC-free geometry the original Stage B1 harness
# used (64 blocks, 8 pages/block): SEQ_QUOTA+INV_QUOTA page writes stay well
# under GC_Exec_Threshold, so GC genuinely never fires here -- a valid,
# finite-window zero-GC observation, not a claim of steady state.
SSDCONFIG_TEMPLATE = """<?xml version="1.0" encoding="us-ascii"?>
<Execution_Parameter_Set>
\t<Host_Parameter_Set>
\t\t\t <PCIe_Lane_Bandwidth>4.000000</PCIe_Lane_Bandwidth>
\t\t\t <PCIe_Lane_Count>3</PCIe_Lane_Count>
\t\t\t <SATA_Processing_Delay>0</SATA_Processing_Delay>
\t\t\t <Enable_ResponseTime_Logging>false</Enable_ResponseTime_Logging>
\t\t\t <ResponseTime_Logging_Period_Length>400000</ResponseTime_Logging_Period_Length>
\t</Host_Parameter_Set>
\t<Storage_Subsystem_Parameter_Set>
\t\t<SSD_Device_Count>2</SSD_Device_Count>
\t\t<StorageType>SingleSSD</StorageType>
\t\t<DPU_Parameter_Set>
\t\t\t<RDMA_Bandwidth>4.0</RDMA_Bandwidth>
\t\t\t<RDMA_Latency>1000</RDMA_Latency>
\t\t\t<Data_Cache_Capacity>1073741824</Data_Cache_Capacity>
\t\t\t<Data_Cache_DRAM_Row_Size>8192</Data_Cache_DRAM_Row_Size>
\t\t\t<Data_Cache_DRAM_Data_Rate>2133</Data_Cache_DRAM_Data_Rate>
\t\t\t<Data_Cache_DRAM_Data_Busrt_Size>8</Data_Cache_DRAM_Data_Busrt_Size>
\t\t\t<Data_Cache_DRAM_tRCD>14</Data_Cache_DRAM_tRCD>
\t\t\t<Data_Cache_DRAM_tCL>14</Data_Cache_DRAM_tCL>
\t\t\t<Data_Cache_DRAM_tRP>14</Data_Cache_DRAM_tRP>
\t\t\t<Backend_PCIe_Topology>STAR</Backend_PCIe_Topology>
\t\t\t<Backend_PCIe_Lane_Bandwidth>4.000000</Backend_PCIe_Lane_Bandwidth>
\t\t\t<Backend_PCIe_Lane_Count>4</Backend_PCIe_Lane_Count>
\t\t</DPU_Parameter_Set>
\t\t<Device_Parameter_Set>
\t\t\t<Seed>321</Seed>
\t\t\t<Enabled_Preconditioning>false</Enabled_Preconditioning>
\t\t\t<BlockManagementMode>MULTI_STREAM</BlockManagementMode>
\t\t\t<NVMeFDPEnabled>{fdp_enabled}</NVMeFDPEnabled>
\t\t\t<NVMeFDPMode>PERSISTENTLY_ISOLATED</NVMeFDPMode>
\t\t\t<Memory_Type>FLASH</Memory_Type>
\t\t\t<HostInterface_Type>NVME</HostInterface_Type>
\t\t\t<IO_Queue_Depth>65535</IO_Queue_Depth>
\t\t\t<Queue_Fetch_Size>1</Queue_Fetch_Size>
\t\t\t<Host_Interface_Request_Processing_Delay>2800</Host_Interface_Request_Processing_Delay>
\t\t\t<Caching_Mechanism>SIMPLE</Caching_Mechanism>
\t\t\t<Data_Cache_Sharing_Mode>SHARED</Data_Cache_Sharing_Mode>
\t\t\t<Data_Cache_Capacity>1073741824</Data_Cache_Capacity>
\t\t\t<Data_Cache_DRAM_Row_Size>8192</Data_Cache_DRAM_Row_Size>
\t\t\t<Data_Cache_DRAM_Data_Rate>2133</Data_Cache_DRAM_Data_Rate>
\t\t\t<Data_Cache_DRAM_Data_Busrt_Size>8</Data_Cache_DRAM_Data_Busrt_Size>
\t\t\t<Data_Cache_DRAM_tRCD>14</Data_Cache_DRAM_tRCD>
\t\t\t<Data_Cache_DRAM_tCL>14</Data_Cache_DRAM_tCL>
\t\t\t<Data_Cache_DRAM_tRP>14</Data_Cache_DRAM_tRP>
\t\t\t<Data_Cache_Dirty_Writeback_High_Watermark>0.3</Data_Cache_Dirty_Writeback_High_Watermark>
\t\t\t<Data_Cache_Dirty_Writeback_Low_Watermark>0.1</Data_Cache_Dirty_Writeback_Low_Watermark>
\t\t\t<Address_Mapping>PAGE_LEVEL</Address_Mapping>
\t\t\t<Ideal_Mapping_Table>true</Ideal_Mapping_Table>
\t\t\t<CMT_Capacity>2097152</CMT_Capacity>
\t\t\t<CMT_Sharing_Mode>SHARED</CMT_Sharing_Mode>
\t\t\t<Plane_Allocation_Scheme>CWDP</Plane_Allocation_Scheme>
\t\t\t<Transaction_Scheduling_Policy>PRIORITY_OUT_OF_ORDER</Transaction_Scheduling_Policy>
\t\t\t<Overprovisioning_Ratio>0.0</Overprovisioning_Ratio>
\t\t\t<GC_Exec_Threshold>0.05000</GC_Exec_Threshold>
\t\t\t<GC_Block_Selection_Policy>RGA</GC_Block_Selection_Policy>
\t\t\t<Use_Copyback_for_GC>false</Use_Copyback_for_GC>
\t\t\t<Preemptible_GC_Enabled>false</Preemptible_GC_Enabled>
\t\t\t<GC_Hard_Threshold>0.005000</GC_Hard_Threshold>
\t\t\t<Dynamic_Wearleveling_Enabled>true</Dynamic_Wearleveling_Enabled>
\t\t\t<Static_Wearleveling_Enabled>false</Static_Wearleveling_Enabled>
\t\t\t<Static_Wearleveling_Threshold>100</Static_Wearleveling_Threshold>
\t\t\t<Preferred_suspend_erase_time_for_read>700000</Preferred_suspend_erase_time_for_read>
\t\t\t<Preferred_suspend_erase_time_for_write>700000</Preferred_suspend_erase_time_for_write>
\t\t\t<Preferred_suspend_write_time_for_read>100000</Preferred_suspend_write_time_for_read>
\t\t\t<Flash_Channel_Count>1</Flash_Channel_Count>
\t\t\t<Flash_Channel_Width>1</Flash_Channel_Width>
\t\t\t<Channel_Transfer_Rate>1600</Channel_Transfer_Rate>
\t\t\t<Chip_No_Per_Channel>1</Chip_No_Per_Channel>
\t\t\t<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>
\t\t\t<Flash_Parameter_Set>
\t\t\t\t<Flash_Technology>MLC</Flash_Technology>
\t\t\t\t<CMD_Suspension_Support>ERASE</CMD_Suspension_Support>
\t\t\t\t<Page_Read_Latency_LSB>63000</Page_Read_Latency_LSB>
\t\t\t\t<Page_Read_Latency_CSB1>78000</Page_Read_Latency_CSB1>
\t\t\t\t<Page_Read_Latency_CSB2>78000</Page_Read_Latency_CSB2>
\t\t\t\t<Page_Read_Latency_MSB>78000</Page_Read_Latency_MSB>
\t\t\t\t<Page_Program_Latency_LSB>1215000</Page_Program_Latency_LSB>
\t\t\t\t<Page_Program_Latency_CSB1>1215000</Page_Program_Latency_CSB1>
\t\t\t\t<Page_Program_Latency_CSB2>1215000</Page_Program_Latency_CSB2>
\t\t\t\t<Page_Program_Latency_MSB>1215000</Page_Program_Latency_MSB>
\t\t\t\t<One_Shot_Programming_Enabled>false</One_Shot_Programming_Enabled>
\t\t\t\t<One_Shot_Program_Latency>1215000</One_Shot_Program_Latency>
\t\t\t\t<Block_Erase_Latency>10000000</Block_Erase_Latency>
\t\t\t\t<Block_PE_Cycles_Limit>10000</Block_PE_Cycles_Limit>
\t\t\t\t<Suspend_Erase_Time>700000</Suspend_Erase_Time>
\t\t\t\t<Suspend_Program_Time>100000</Suspend_Program_Time>
\t\t\t\t<Die_No_Per_Chip>1</Die_No_Per_Chip>
\t\t\t\t<Plane_No_Per_Die>1</Plane_No_Per_Die>
\t\t\t\t<Block_No_Per_Plane>{blocks}</Block_No_Per_Plane>
\t\t\t\t<Page_No_Per_Block>8</Page_No_Per_Block>
\t\t\t\t<Page_Capacity>16384</Page_Capacity>
\t\t\t\t<Page_Metadat_Capacity>448</Page_Metadat_Capacity>
\t\t\t</Flash_Parameter_Set>
\t\t</Device_Parameter_Set>
\t</Storage_Subsystem_Parameter_Set>
</Execution_Parameter_Set>
"""

PAGE_SECTORS = 32  # 16384B page / 512B sectors
SEQ_LPA_COUNT = 32
SEQ_QUOTA = SEQ_LPA_COUNT         # exactly one write per LPA: a clean population
INV_QUOTA = 64                    # > SEQ_LPA_COUNT: guarantees overwrites, zero unmapped
BLOCKS = 64                       # same geometry the original harness used; GC-free here


def _producer_xml(pid: str, length: int, dist: str, quota: int, ruh: int,
                   seed_a: int, seed_b: int, phase: int) -> str:
    return f"""\t\t\t<Producer>
\t\t\t\t<Producer_Id>{pid}</Producer_Id>
\t\t\t\t<LBA_Range_Start_Offset>0</LBA_Range_Start_Offset>
\t\t\t\t<LBA_Range_Length_Sectors>{length}</LBA_Range_Length_Sectors>
\t\t\t\t<Address_Distribution>{dist}</Address_Distribution>
\t\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t\t<Average_Request_Size>{PAGE_SECTORS}</Average_Request_Size>
\t\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t\t<Address_Alignment_Unit>{PAGE_SECTORS}</Address_Alignment_Unit>
\t\t\t\t<Address_Seed>{seed_a}</Address_Seed>
\t\t\t\t<Size_Seed>{seed_b}</Size_Seed>
\t\t\t\t<Request_Quota>{quota}</Request_Quota>
\t\t\t\t<FDP_Reclaim_Group_Identifier>0</FDP_Reclaim_Group_Identifier>
\t\t\t\t<FDP_Placement_Handle>{ruh}</FDP_Placement_Handle>
\t\t\t\t<Phase>{phase}</Phase>
\t\t\t</Producer>
"""


def workload_xml(*, qd: int = 1, ruh_seq: int = 1, ruh_inv: int = 1) -> str:
    range_sectors = SEQ_LPA_COUNT * PAGE_SECTORS
    producers = _producer_xml("SEQ", range_sectors, "STREAMING", SEQ_QUOTA, ruh_seq, 101, 201, phase=0)
    producers += _producer_xml("INV", range_sectors, "RANDOM_UNIFORM", INV_QUOTA, ruh_inv, 301, 401, phase=1)
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_MultiProducer_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>0</Channel_IDs>
\t\t\t\t<Chip_IDs>0</Chip_IDs>
\t\t\t\t<Die_IDs>0</Die_IDs>
\t\t\t\t<Plane_IDs>0</Plane_IDs>
\t\t\t\t<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
\t\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t\t<Host_Completion_Check_Delay>0</Host_Completion_Check_Delay>
\t\t\t\t<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
\t\t\t</Stream_Details>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Average_No_of_Reqs_in_Queue>{qd}</Average_No_of_Reqs_in_Queue>
\t\t\t<Stop_Time>0</Stop_Time>
{producers}\t\t</IO_Flow_Parameter_Set_MultiProducer_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def run(binary: Path, root: Path, name: str, *, qd: int = 1, fdp_enabled: bool = True,
        ruh_seq: int = 1, ruh_inv: int = 1, timeout: int = 60) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(SSDCONFIG_TEMPLATE.format(blocks=BLOCKS, fdp_enabled=str(fdp_enabled).lower()))
    (d / "workload.xml").write_text(workload_xml(qd=qd, ruh_seq=ruh_seq, ruh_inv=ruh_inv))
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else "", "xml_exists": res.exists()}


def boundary_attrs(xml: str) -> list[dict]:
    """Every <...MultiProducer.PhaseBoundary .../> element, in document order,
    as a dict of its attributes (all still strings; callers convert)."""
    out = []
    for m in re.finditer(r'<[\w.]*MultiProducer\.PhaseBoundary\b([^>]*)/>', xml):
        attrs = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))
        out.append(attrs)
    return out


def producer_attr(xml: str, producer_id: str, attr: str) -> str | None:
    m = re.search(rf'<Producer Id="{producer_id}"[^/]*\b{attr}="([^"]*)"', xml)
    return m.group(1) if m else None


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def tiny_workload_xml() -> str:
    """SEQ quota=1, INV quota=1: the phase-0->1 transition is checked (and
    the barrier registered) on the VERY FIRST pickProducer call that sees
    every phase-0 producer host-drained -- i.e. the device is otherwise
    already idle, with essentially nothing for the quiescence predicate to
    wait on. Exercises registration/release when there is almost no gap
    between "host-level drained" and "physically quiescent", distinct from
    the 32-write case's own, much larger window."""
    producers = _producer_xml("SEQ", PAGE_SECTORS, "STREAMING", 1, 1, 101, 201, phase=0)
    producers += _producer_xml("INV", PAGE_SECTORS, "RANDOM_UNIFORM", 1, 1, 301, 401, phase=1)
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_MultiProducer_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>0</Channel_IDs>
\t\t\t\t<Chip_IDs>0</Chip_IDs>
\t\t\t\t<Die_IDs>0</Die_IDs>
\t\t\t\t<Plane_IDs>0</Plane_IDs>
\t\t\t\t<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
\t\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t\t<Host_Completion_Check_Delay>0</Host_Completion_Check_Delay>
\t\t\t\t<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
\t\t\t</Stream_Details>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Average_No_of_Reqs_in_Queue>1</Average_No_of_Reqs_in_Queue>
\t\t\t<Stop_Time>0</Stop_Time>
{producers}\t\t</IO_Flow_Parameter_Set_MultiProducer_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def run_and_check(r: Result, binary: Path, root: Path, name: str, *, qd: int, label: str,
                   fdp_enabled: bool = True, ruh_seq: int = 1, ruh_inv: int = 1) -> dict:
    res = run(binary, root, name, qd=qd, fdp_enabled=fdp_enabled, ruh_seq=ruh_seq, ruh_inv=ruh_inv)
    r.check(res["rc"] == 0, f"{label}: the run completes", f"rc={res['rc']}  {res['out'][-300:]}")
    if not res["xml_exists"]:
        return res
    boundaries = boundary_attrs(res["xml"])
    r.check(len(boundaries) == 2,
            f"{label}: exactly two PhaseBoundary snapshots were emitted (one transition, one terminal)",
            f"found {len(boundaries)}")
    if len(boundaries) != 2:
        return res
    transition, terminal = boundaries[0], boundaries[1]

    r.check(transition.get("Terminal") == "false", f"{label}: the first snapshot is the phase-0->1 transition")
    r.check(terminal.get("Terminal") == "true", f"{label}: the second snapshot is the terminal drain")
    r.check(transition.get("Outstanding_Work_Zero") == "true",
            f"{label}: the transition boundary was accepted only once outstanding physical work was zero")
    r.check(terminal.get("Outstanding_Work_Zero") == "true",
            f"{label}: the terminal boundary was accepted only once outstanding physical work was zero")

    r.check(int(transition["Issued_UserIO_Program"]) == SEQ_QUOTA,
            f"{label}: the transition boundary shows ALL {SEQ_QUOTA} of SEQ's own physical programs "
            "complete, not merely one -- the exact defect the dual-run technique could not detect",
            f"Issued_UserIO_Program={transition['Issued_UserIO_Program']}")

    r.check(producer_attr(res["xml"], "SEQ", "Serviced") == str(SEQ_QUOTA),
            f"{label}: SEQ's own Serviced count matches its quota")
    r.check(producer_attr(res["xml"], "INV", "Serviced") == str(INV_QUOTA),
            f"{label}: INV's own Serviced count matches its quota -- the next phase resumed and finished")

    res["transition"] = transition
    res["terminal"] = terminal
    return res


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    root = Path("/tmp/mqsim_fdp_multi_producer_waf_window_runs")
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)

    r = Result()

    # ---- QD1: the primary same-run measurement ----
    qd1 = run_and_check(r, binary, root, "qd1", qd=1, label="QD1")

    # ---- QD4: the same reproducer under concurrent generation ----
    run_and_check(r, binary, root, "qd4", qd=4, label="QD4")

    # ---- Already-idle registration: SEQ/INV quota 1, almost no gap between
    # host-level drain and physical quiescence ----
    tiny_dir = root / "tiny"
    tiny_dir.mkdir(parents=True, exist_ok=True)
    (tiny_dir / "ssdconfig.xml").write_text(SSDCONFIG_TEMPLATE.format(blocks=BLOCKS, fdp_enabled="true"))
    (tiny_dir / "workload.xml").write_text(tiny_workload_xml())
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=tiny_dir, timeout=60, label=f"{_MqsimPath(__file__).stem}:main")
        tiny_res = {"rc": p.returncode, "out": p.stdout + p.stderr}
    except subprocess.TimeoutExpired:
        tiny_res = {"rc": "TIMEOUT", "out": ""}
    tiny_xml_path = tiny_dir / "workload_scenario_1.xml"
    r.check(tiny_res["rc"] == 0, "already-idle (quota 1/1): the run completes",
            f"rc={tiny_res['rc']}  {tiny_res['out'][-300:]}")
    if tiny_xml_path.exists():
        tiny_xml = tiny_xml_path.read_text()
        tiny_boundaries = boundary_attrs(tiny_xml)
        r.check(len(tiny_boundaries) == 2,
                "already-idle (quota 1/1): exactly two PhaseBoundary snapshots were emitted",
                f"found {len(tiny_boundaries)}")
        if len(tiny_boundaries) == 2:
            r.check(tiny_boundaries[0]["Issued_UserIO_Program"] == "1",
                    "already-idle (quota 1/1): the transition boundary shows SEQ's single write "
                    "physically complete before INV is released")
            r.check(tiny_boundaries[0]["Outstanding_Work_Zero"] == "true",
                    "already-idle (quota 1/1): the transition boundary required zero outstanding work")
            r.check(producer_attr(tiny_xml, "INV", "Serviced") == "1",
                    "already-idle (quota 1/1): INV's own single write resumed and completed")

    # ---- Placement-mode coverage: separate-RUH and conventional NoFDP ----
    run_and_check(r, binary, root, "separate_ruh", qd=1, label="separate-RUH", ruh_seq=1, ruh_inv=2)
    run_and_check(r, binary, root, "conventional", qd=1, label="conventional/NoFDP", fdp_enabled=False)

    if "transition" not in qd1 or "terminal" not in qd1:
        print("  FAIL  QD1 did not produce usable snapshots; cannot compute WAF")
        return report(r)

    transition, terminal = qd1["transition"], qd1["terminal"]
    user_a = int(transition["Issued_UserIO_Program"])
    gc_a = int(transition["Issued_GC_Program"])
    map_a = int(transition["Issued_Mapping_Program"])
    user_b = int(terminal["Issued_UserIO_Program"])
    gc_b = int(terminal["Issued_GC_Program"])
    map_b = int(terminal["Issued_Mapping_Program"])

    window_user = user_b - user_a
    window_gc = gc_b - gc_a
    window_mapping = map_b - map_a
    r.check(window_user >= 0 and window_gc >= 0 and window_mapping >= 0,
            "every windowed constituent counter is non-negative",
            f"window_user={window_user} window_gc={window_gc} window_mapping={window_mapping}")
    r.check(window_user == INV_QUOTA,
            "Window_User_Programs equals exactly INV's own quota in this GC-free geometry",
            f"window_user={window_user} INV_QUOTA={INV_QUOTA}")
    r.check(window_gc == 0,
            "Window_GC_Programs is zero in this small, deterministic, GC-free geometry -- a valid "
            "finite-window observation, NOT a claim of steady state",
            f"window_gc={window_gc}")

    window_waf = (window_user + window_gc + window_mapping) / window_user if window_user > 0 else None
    r.check(window_waf is not None, "Window_WAF is computable (Window_User_Programs > 0)")

    inv_bytes = int(producer_attr(qd1["xml"], "INV", "Written_Bytes_Serviced") or -1)
    expected_inv_bytes = INV_QUOTA * PAGE_SECTORS * 512
    r.check(inv_bytes == expected_inv_bytes,
            "measurement-phase host-written bytes (INV's own Written_Bytes_Serviced) are reported "
            "separately from the physical-program-based WAF",
            f"inv_bytes={inv_bytes} expected={expected_inv_bytes}")

    cumulative_user = user_b
    cumulative_waf = (user_b + gc_b + map_b) / cumulative_user if cumulative_user > 0 else None
    r.check(cumulative_waf is not None, "cumulative WAF (the whole run) is computable")
    r.check(user_a > 0 and (user_b + gc_b + map_b) != (window_user + window_gc + window_mapping),
            "the cumulative-WAF numerator and the windowed-WAF numerator are genuinely different "
            "expressions (cumulative includes SEQ's own warm-up programs, windowed excludes them) -- "
            "they coincide in RATIO here only because this geometry's zero GC/mapping overhead makes "
            "every write cost exactly 1 program regardless of phase",
            f"cumulative_numerator={user_b + gc_b + map_b} "
            f"windowed_numerator={window_user + window_gc + window_mapping} "
            f"(equal only in RATIO: window_waf={window_waf} cumulative_waf={cumulative_waf})")

    print(f"  Window_User_Programs    = {window_user}")
    print(f"  Window_GC_Programs      = {window_gc}")
    print(f"  Window_Mapping_Programs = {window_mapping}")
    print(f"  Window_WAF              = {window_waf}")
    print(f"  Cumulative_WAF (whole run) = {cumulative_waf}")
    print(f"  Measurement-phase host-written bytes = {inv_bytes}")
    print(f"  Transition boundary Outstanding_Work_Zero = {transition.get('Outstanding_Work_Zero')}")
    print(f"  Terminal boundary Outstanding_Work_Zero   = {terminal.get('Outstanding_Work_Zero')}")

    return report(r)


def report(r: Result) -> int:
    for what, detail in r.passed:
        print(f"  PASS  {what}")
    for what, detail in r.failed:
        print(f"  FAIL  {what}")
        if detail:
            print(f"          {detail}")
    print(f"  failures={len(r.failed)}")
    if not r.failed:
        print("RESULT: PASS")
        return 0
    print(f"RESULT: FAIL ({len(r.failed)} assertion failures)")
    return 1


if __name__ == "__main__":
    sys.exit(main())
