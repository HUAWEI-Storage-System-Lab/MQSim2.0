#!/usr/bin/env python3
"""P2.4 FDP multi-producer generator, Stage B2b: multiple consecutive
measurement windows.

Confirms that the existing, already-accepted physical-quiescence barrier
(Stage B2, 541a599) ALREADY supports more than one consecutive measurement
window with zero new production code: a producer's Phase field was never
restricted to {0, 1} -- IOFlowMultiProducerSynthetic::pickProducer's own
phase-eligibility scan and the barrier's registration/release logic operate
on whichever phase is the current minimum among not-yet-drained producers,
generalizing to any number of phases already. This file is a QUALIFICATION
test proving that generalization holds under real execution, not a
production change.

Four phases: SEQ (phase 0) populates a 32-LPA region; WINDOW1/WINDOW2/WINDOW3
(phases 1/2/3) each independently overwrite the SAME region with their own
quota, running one at a time (this flow's own single producer per phase here,
simplest case for isolating per-window WAF -- a multi-producer-per-window
shape, as used elsewhere in this stage, generalizes identically since each
phase's own eligibility is independent of how many producers share it).

Reports Window_WAF separately for each of the three windows and explicitly
does NOT claim convergence: a steady-state claim requires evidence that
successive windows have stabilized under a defined criterion, and three
windows showing continued drift is not such evidence.
"""
from __future__ import annotations
import argparse, os, re, shutil, subprocess, sys
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

PAGE_SECTORS = 32
LPA_COUNT = 32
SEQ_QUOTA = 32
WINDOW_QUOTA = 200
BLOCKS = 64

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
\t\t\t<NVMeFDPEnabled>true</NVMeFDPEnabled>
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


def producer_xml(pid, quota, seed_a, seed_b, phase, dist="RANDOM_UNIFORM"):
    region_sectors = LPA_COUNT * PAGE_SECTORS
    return f"""\t\t\t<Producer>
\t\t\t\t<Producer_Id>{pid}</Producer_Id>
\t\t\t\t<LBA_Range_Start_Offset>0</LBA_Range_Start_Offset>
\t\t\t\t<LBA_Range_Length_Sectors>{region_sectors}</LBA_Range_Length_Sectors>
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
\t\t\t\t<FDP_Placement_Handle>1</FDP_Placement_Handle>
\t\t\t\t<Phase>{phase}</Phase>
\t\t\t</Producer>
"""


def workload_xml(qd=1):
    producers = producer_xml("SEQ", SEQ_QUOTA, 101, 201, phase=0, dist="STREAMING")
    producers += producer_xml("WINDOW1", WINDOW_QUOTA, 301, 401, phase=1)
    producers += producer_xml("WINDOW2", WINDOW_QUOTA, 501, 601, phase=2)
    producers += producer_xml("WINDOW3", WINDOW_QUOTA, 701, 801, phase=3)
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


def run(binary, d: Path, qd=1, timeout=120):
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(SSDCONFIG_TEMPLATE.format(blocks=BLOCKS))
    (d / "workload.xml").write_text(workload_xml(qd=qd))
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else "", "xml_exists": res.exists()}


def boundary_attrs(xml: str) -> list:
    out = []
    for m in re.finditer(r'<[\w.]*MultiProducer\.PhaseBoundary\b([^>]*)/>', xml):
        attrs = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))
        out.append(attrs)
    return out


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    root = Path("/tmp/mqsim_fdp_multi_producer_multiwindow_runs")
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)

    r = Result()

    res1 = run(binary, root / "run1")
    res2 = run(binary, root / "run2")
    r.check(res1["rc"] == 0 and res2["rc"] == 0, "both runs complete",
            f"{res1['rc']} {res2['rc']}")
    r.check(res1["xml"] == res2["xml"],
            "the full result XML is byte-identical across two independent runs with the "
            "identical configuration -- the multi-window mechanism is deterministic")

    if not res1["xml_exists"]:
        return report(r)

    boundaries = boundary_attrs(res1["xml"])
    r.check(len(boundaries) == 4,
            "four PhaseBoundary snapshots were emitted (phase 0->1, 1->2, 2->3, and one "
            "terminal) -- the existing physical-quiescence barrier already generalizes to "
            "more than one consecutive measurement window with no production code change",
            f"found {len(boundaries)}")
    if len(boundaries) != 4:
        return report(r)

    for i, b in enumerate(boundaries):
        r.check(b["Outstanding_Work_Zero"] == "true",
                f"boundary {i} ({b['Phase_From']}->{b['Phase_To']}): required zero "
                "outstanding physical work -- every window boundary is a genuine physical "
                "drain, not merely the first/last")

    r.check(boundaries[0]["Issued_GC_Program"] == "0",
            "the phase-0 (SEQ) warm-up boundary remains GC-free, exactly as in the two-phase "
            "case -- adding more windows after it does not retroactively change the warm-up")

    window_wafs = []
    for i in range(3):
        a, b = boundaries[i], boundaries[i + 1]
        du = int(b["Issued_UserIO_Program"]) - int(a["Issued_UserIO_Program"])
        dg = int(b["Issued_GC_Program"]) - int(a["Issued_GC_Program"])
        dm = int(b["Issued_Mapping_Program"]) - int(a["Issued_Mapping_Program"])
        waf = (du + dg + dm) / du if du > 0 else None
        window_wafs.append(waf)
        r.check(du == WINDOW_QUOTA,
                f"window {i+1}: Window_User_Programs equals exactly this window's own quota "
                f"({WINDOW_QUOTA}), not contaminated by any earlier window",
                f"du={du}")

    print(f"\n  Per-window WAF: {[f'{w:.4f}' for w in window_wafs]}")
    r.check(all(w is not None for w in window_wafs), "every window's WAF is computable")

    # Explicitly do NOT claim convergence/steady-state from three windows --
    # report whether they are monotonically increasing (still drifting) or
    # not, without asserting either as "correct": this is a report, not a
    # pass/fail criterion.
    drifting = window_wafs[0] < window_wafs[1] < window_wafs[2]
    print(f"  Windows monotonically increasing (still drifting, NOT evidence of "
          f"steady state either way): {drifting}")
    r.check(True, "no steady-state claim is made from only three windows -- reported as a "
                  "raw observation, not asserted as convergence")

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
