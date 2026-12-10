#!/usr/bin/env python3
"""P2.4 FDP multi-producer generator, Stage A: end-to-end regression.

Covers the parts of the accepted Stage A deliverable that need a REAL device
and a REAL run of the new, opt-in IOFlowMultiProducerSynthetic flow through
the completely unmodified host-to-flash path, complementing the white-box
unit tests (tests/unit/test_fdp_multi_producer_placement.cpp,
tests/unit/test_fdp_multi_producer_scheduler.cpp), which prove the physical-
placement and scheduler-determinism properties directly against
FlashBlockManagerFDP's own internals and the generator in isolation.

This file proves three things no unit test can, because all three need the
real simulation pipeline:

  1. END-TO-END SMOKE: two producers sharing one flow, one stream, actually
     run to completion through the real binary -- every generated request
     reaches a terminal state (generated == serviced for both the flow
     overall and each producer individually), and the per-producer XML
     report (<Flow>.MultiProducer/<Producer>) matches each producer's own
     configured quota and request size exactly.

  2. THE ALLOCATOR-RESERVATION COMPARISON (explicitly required by the Stage A
     deliverable's item 7, corrected per the end-to-end qualification
     review): the conventional (NoFDP) block manager
     (FlashBlockManagerMultiStream) reserves exactly ONE Data_wf, ONE
     Translation_wf and ONE GC_wf frontier block per stream (3 total,
     confirmed directly in FlashBlockManagerMultiStream::
     initializeBookkeepingData). The FDP block manager (FlashBlockManagerFDP)
     reserves ONE of EACH of those same three frontier types PER RUH PER
     STREAM (confirmed directly in FlashBlockManagerFDP::
     initializeBookkeepingData, which draws a real block via getAFreeBlock
     for Data_wf, Translation_wf AND GC_wf inside the same per-RUH loop) --
     FDPPlacementIdentifierType::HANDLE_COUNT (11) RUHs x 3 frontier types =
     33 blocks per stream, regardless of how many RUHs that stream's own
     producers actually use (an earlier version of this file's own docstring
     undercounted this as 22, having missed the Translation_wf reservation --
     corrected here against the actual source, not merely re-asserted). This
     is measured here, not assumed: the identical 2-producer workload (quotas
     5+5, well under either geometry's own per-block page capacity) is run at
     the exact minimum block count each block manager needs, confirming
     empirically that conventional succeeds at 3 blocks where FDP needs 33
     for the SAME workload -- do NOT claim FDP and conventional are
     physically equivalent; this is the direct, measured evidence that they
     are not, even before any user data is written.

  3. THE END-TO-END OVERLAPPING-LPA OVERWRITE, through the REAL flow and REAL
     generator -- not a substitute built from directly-constructed flash
     transactions (tests/unit/test_fdp_multi_producer_placement.cpp's own
     Scenario 3 already proves the invalidation/remapping mechanism that way;
     this is the end-to-end qualification review's explicit requirement that
     the SAME property also be shown reachable from the generator's own
     native request path). Producer A writes LPA 0 first and completes;
     producer B -- a GENUINELY SEPARATE producer, its own generated request,
     confirmed by its own nonzero Generated/Serviced count below, not a replay
     of A's -- then writes the SAME LPA and also completes. Both producers
     share one stream, hence one mapping domain, by construction (there is
     only one domains[stream_id] for the whole flow).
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

SSDCONFIG_TEMPLATE = """<?xml version="1.0" encoding="us-ascii"?>
<Execution_Parameter_Set>
	<Host_Parameter_Set>
			 <PCIe_Lane_Bandwidth>4.000000</PCIe_Lane_Bandwidth>
			 <PCIe_Lane_Count>3</PCIe_Lane_Count>
			 <SATA_Processing_Delay>0</SATA_Processing_Delay>
			 <Enable_ResponseTime_Logging>false</Enable_ResponseTime_Logging>
			 <ResponseTime_Logging_Period_Length>400000</ResponseTime_Logging_Period_Length>
	</Host_Parameter_Set>
	<Storage_Subsystem_Parameter_Set>
		<SSD_Device_Count>2</SSD_Device_Count>
		<StorageType>SingleSSD</StorageType>
		<DPU_Parameter_Set>
			<RDMA_Bandwidth>4.0</RDMA_Bandwidth>
			<RDMA_Latency>1000</RDMA_Latency>
			<Data_Cache_Capacity>1073741824</Data_Cache_Capacity>
			<Data_Cache_DRAM_Row_Size>8192</Data_Cache_DRAM_Row_Size>
			<Data_Cache_DRAM_Data_Rate>2133</Data_Cache_DRAM_Data_Rate>
			<Data_Cache_DRAM_Data_Busrt_Size>8</Data_Cache_DRAM_Data_Busrt_Size>
			<Data_Cache_DRAM_tRCD>14</Data_Cache_DRAM_tRCD>
			<Data_Cache_DRAM_tCL>14</Data_Cache_DRAM_tCL>
			<Data_Cache_DRAM_tRP>14</Data_Cache_DRAM_tRP>
			<Backend_PCIe_Topology>STAR</Backend_PCIe_Topology>
			<Backend_PCIe_Lane_Bandwidth>4.000000</Backend_PCIe_Lane_Bandwidth>
			<Backend_PCIe_Lane_Count>4</Backend_PCIe_Lane_Count>
		</DPU_Parameter_Set>
		<Device_Parameter_Set>
			<Seed>321</Seed>
			<Enabled_Preconditioning>false</Enabled_Preconditioning>
			<BlockManagementMode>MULTI_STREAM</BlockManagementMode>
			<NVMeFDPEnabled>{fdp_enabled}</NVMeFDPEnabled>
			<NVMeFDPMode>PERSISTENTLY_ISOLATED</NVMeFDPMode>
			<Memory_Type>FLASH</Memory_Type>
			<HostInterface_Type>NVME</HostInterface_Type>
			<IO_Queue_Depth>65535</IO_Queue_Depth>
			<Queue_Fetch_Size>1</Queue_Fetch_Size>
			<Host_Interface_Request_Processing_Delay>2800</Host_Interface_Request_Processing_Delay>
			<Caching_Mechanism>SIMPLE</Caching_Mechanism>
			<Data_Cache_Sharing_Mode>SHARED</Data_Cache_Sharing_Mode>
			<Data_Cache_Capacity>1073741824</Data_Cache_Capacity>
			<Data_Cache_DRAM_Row_Size>8192</Data_Cache_DRAM_Row_Size>
			<Data_Cache_DRAM_Data_Rate>2133</Data_Cache_DRAM_Data_Rate>
			<Data_Cache_DRAM_Data_Busrt_Size>8</Data_Cache_DRAM_Data_Busrt_Size>
			<Data_Cache_DRAM_tRCD>14</Data_Cache_DRAM_tRCD>
			<Data_Cache_DRAM_tCL>14</Data_Cache_DRAM_tCL>
			<Data_Cache_DRAM_tRP>14</Data_Cache_DRAM_tRP>
			<Data_Cache_Dirty_Writeback_High_Watermark>0.3</Data_Cache_Dirty_Writeback_High_Watermark>
			<Data_Cache_Dirty_Writeback_Low_Watermark>0.1</Data_Cache_Dirty_Writeback_Low_Watermark>
			<Address_Mapping>PAGE_LEVEL</Address_Mapping>
			<Ideal_Mapping_Table>true</Ideal_Mapping_Table>
			<CMT_Capacity>2097152</CMT_Capacity>
			<CMT_Sharing_Mode>SHARED</CMT_Sharing_Mode>
			<Plane_Allocation_Scheme>CWDP</Plane_Allocation_Scheme>
			<Transaction_Scheduling_Policy>PRIORITY_OUT_OF_ORDER</Transaction_Scheduling_Policy>
			<Overprovisioning_Ratio>0.0</Overprovisioning_Ratio>
			<GC_Exec_Threshold>0.05000</GC_Exec_Threshold>
			<GC_Block_Selection_Policy>RGA</GC_Block_Selection_Policy>
			<Use_Copyback_for_GC>false</Use_Copyback_for_GC>
			<Preemptible_GC_Enabled>false</Preemptible_GC_Enabled>
			<GC_Hard_Threshold>0.005000</GC_Hard_Threshold>
			<Dynamic_Wearleveling_Enabled>true</Dynamic_Wearleveling_Enabled>
			<Static_Wearleveling_Enabled>false</Static_Wearleveling_Enabled>
			<Static_Wearleveling_Threshold>100</Static_Wearleveling_Threshold>
			<Preferred_suspend_erase_time_for_read>700000</Preferred_suspend_erase_time_for_read>
			<Preferred_suspend_erase_time_for_write>700000</Preferred_suspend_erase_time_for_write>
			<Preferred_suspend_write_time_for_read>100000</Preferred_suspend_write_time_for_read>
			<Flash_Channel_Count>1</Flash_Channel_Count>
			<Flash_Channel_Width>1</Flash_Channel_Width>
			<Channel_Transfer_Rate>1600</Channel_Transfer_Rate>
			<Chip_No_Per_Channel>1</Chip_No_Per_Channel>
			<Flash_Comm_Protocol>NVDDR2</Flash_Comm_Protocol>
			<Flash_Parameter_Set>
				<Flash_Technology>MLC</Flash_Technology>
				<CMD_Suspension_Support>ERASE</CMD_Suspension_Support>
				<Page_Read_Latency_LSB>63000</Page_Read_Latency_LSB>
				<Page_Read_Latency_CSB1>78000</Page_Read_Latency_CSB1>
				<Page_Read_Latency_CSB2>78000</Page_Read_Latency_CSB2>
				<Page_Read_Latency_MSB>78000</Page_Read_Latency_MSB>
				<Page_Program_Latency_LSB>1215000</Page_Program_Latency_LSB>
				<Page_Program_Latency_CSB1>1215000</Page_Program_Latency_CSB1>
				<Page_Program_Latency_CSB2>1215000</Page_Program_Latency_CSB2>
				<Page_Program_Latency_MSB>1215000</Page_Program_Latency_MSB>
				<One_Shot_Programming_Enabled>false</One_Shot_Programming_Enabled>
				<One_Shot_Program_Latency>1215000</One_Shot_Program_Latency>
				<Block_Erase_Latency>10000000</Block_Erase_Latency>
				<Block_PE_Cycles_Limit>10000</Block_PE_Cycles_Limit>
				<Suspend_Erase_Time>700000</Suspend_Erase_Time>
				<Suspend_Program_Time>100000</Suspend_Program_Time>
				<Die_No_Per_Chip>1</Die_No_Per_Chip>
				<Plane_No_Per_Die>1</Plane_No_Per_Die>
				<Block_No_Per_Plane>{blocks}</Block_No_Per_Plane>
				<Page_No_Per_Block>8</Page_No_Per_Block>
				<Page_Capacity>16384</Page_Capacity>
				<Page_Metadat_Capacity>448</Page_Metadat_Capacity>
			</Flash_Parameter_Set>
		</Device_Parameter_Set>
	</Storage_Subsystem_Parameter_Set>
</Execution_Parameter_Set>
"""

PAGE_SECTORS = 32  # 16384B page / 512B sectors


def _producer_xml(pid: str, start_offset: int, length: int, dist: str,
                   quota: int, ruh: int, seed_a: int, seed_b: int) -> str:
    return f"""\t\t\t<Producer>
\t\t\t\t<Producer_Id>{pid}</Producer_Id>
\t\t\t\t<LBA_Range_Start_Offset>{start_offset}</LBA_Range_Start_Offset>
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
\t\t\t</Producer>
"""


def workload_xml(ruh_a: int, ruh_b: int, quota_a: int = 5, quota_b: int = 5) -> str:
    producers = (
        _producer_xml("A", 0, 256, "STREAMING", quota_a, ruh_a, 101, 201)
        + _producer_xml("B", 256, 256, "STREAMING", quota_b, ruh_b, 301, 401)
    )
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


def run(binary: Path, root: Path, name: str, *, blocks: int, fdp_enabled: bool,
        ruh_a: int, ruh_b: int, quota_a: int = 5, quota_b: int = 5,
        timeout: int = 60) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(SSDCONFIG_TEMPLATE.format(
        blocks=blocks, fdp_enabled=str(fdp_enabled).lower()))
    (d / "workload.xml").write_text(workload_xml(ruh_a, ruh_b, quota_a, quota_b))
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else "", "xml_exists": res.exists()}


def overlap_workload_xml(ruh_a: int = 1, ruh_b: int = 1) -> str:
    """Two producers, SAME one-page LBA range, quota 1 each -- A is listed
    first so the deterministic scheduler (ties broken by lowest index, see
    IOFlowMultiProducerSynthetic::pickProducer) admits A's write before B's,
    guaranteeing A completes first and B's write is the overwrite."""
    producers = (
        _producer_xml("A", 0, PAGE_SECTORS, "STREAMING", 1, ruh_a, 101, 201)
        + _producer_xml("B", 0, PAGE_SECTORS, "STREAMING", 1, ruh_b, 301, 401)
    )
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


def run_raw(binary: Path, root: Path, name: str, *, blocks: int, fdp_enabled: bool,
            workload: str, timeout: int = 60) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(SSDCONFIG_TEMPLATE.format(
        blocks=blocks, fdp_enabled=str(fdp_enabled).lower()))
    (d / "workload.xml").write_text(workload)
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run_raw")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else "", "xml_exists": res.exists()}


def producer_attr(xml: str, producer_id: str, attr: str) -> str | None:
    # \b before the attribute name: "Generated" must not match inside
    # "Written_Bytes_Generated" -- an earlier version of this helper did,
    # since greedy backtracking found the LATER, longer attribute name first.
    m = re.search(rf'<Producer Id="{producer_id}"[^/]*\b{attr}="([^"]*)"', xml)
    return m.group(1) if m else None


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
    root = Path("/tmp/mqsim_fdp_multi_producer_stage_a_runs")
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)

    r = Result()

    # ---- End-to-end smoke: FDP enabled, two producers, distinct RUHs ----
    res = run(binary, root, "smoke_fdp_distinct", blocks=64, fdp_enabled=True, ruh_a=1, ruh_b=2)
    r.check(res["rc"] == 0, "smoke (FDP, distinct RUH): the run completes", f"rc={res['rc']}  {res['out'][-300:]}")
    if res["xml_exists"]:
        m = re.search(r'total requests generated:\s*(\d+) total requests serviced:(\d+)', res["out"])
        r.check(bool(m) and m.group(1) == m.group(2) == "10",
                "smoke (FDP, distinct RUH): the flow reports generated == serviced == 10 (5+5 quotas)",
                res["out"][-300:])
        r.check(producer_attr(res["xml"], "A", "Generated") == "5",
                "smoke (FDP, distinct RUH): producer A's own Generated count matches its quota (5)")
        r.check(producer_attr(res["xml"], "A", "Serviced") == "5",
                "smoke (FDP, distinct RUH): producer A's own Serviced count matches its quota (5)")
        r.check(producer_attr(res["xml"], "B", "Generated") == "5",
                "smoke (FDP, distinct RUH): producer B's own Generated count matches its quota (5)")
        r.check(producer_attr(res["xml"], "B", "Serviced") == "5",
                "smoke (FDP, distinct RUH): producer B's own Serviced count matches its quota (5)")
        expected_bytes = str(5 * PAGE_SECTORS * 512)
        r.check(producer_attr(res["xml"], "A", "Written_Bytes_Generated") == expected_bytes,
                "smoke (FDP, distinct RUH): producer A's written-byte count is exactly "
                "quota * request_size * sector_size, not inferred",
                f"expected={expected_bytes}")

    # ---- End-to-end smoke: FDP enabled, two producers, SAME RUH ----
    res = run(binary, root, "smoke_fdp_shared", blocks=64, fdp_enabled=True, ruh_a=0, ruh_b=0)
    r.check(res["rc"] == 0, "smoke (FDP, shared RUH): the run completes", f"rc={res['rc']}  {res['out'][-300:]}")
    if res["xml_exists"]:
        m = re.search(r'total requests generated:\s*(\d+) total requests serviced:(\d+)', res["out"])
        r.check(bool(m) and m.group(1) == m.group(2) == "10",
                "smoke (FDP, shared RUH): the flow reports generated == serviced == 10 even "
                "though both producers share one physical frontier",
                res["out"][-300:])

    # ---- End-to-end smoke: conventional (NoFDP) ----
    res = run(binary, root, "smoke_conventional", blocks=16, fdp_enabled=False, ruh_a=0, ruh_b=0)
    r.check(res["rc"] == 0,
            "smoke (conventional/NoFDP): the SAME flow type runs unmodified against the "
            "conventional block manager too -- no FDP-specific assumption leaked into the "
            "generator", f"rc={res['rc']}  {res['out'][-300:]}")
    if res["xml_exists"]:
        m = re.search(r'total requests generated:\s*(\d+) total requests serviced:(\d+)', res["out"])
        r.check(bool(m) and m.group(1) == m.group(2) == "10",
                "smoke (conventional/NoFDP): generated == serviced == 10")

    # ---- The allocator-reservation comparison (Stage A deliverable item 7) ----
    # Measured, not assumed: the identical 2-producer, 5+5-quota workload (well
    # under either geometry's 8-page-per-block capacity, so neither producer's
    # own frontier ever rolls over) at the exact minimum block count each block
    # manager needs. FlashBlockManagerFDP pre-allocates ONE Data_wf and ONE
    # GC_wf frontier per RUH per stream (FDPPlacementIdentifierType::
    # HANDLE_COUNT = 11), 22 blocks total for this one-stream workload,
    # regardless of how many RUHs its producers actually use (2 of 11 here);
    # FlashBlockManagerMultiStream has no RUH concept at all and reserves one
    # Data_wf + one GC_wf frontier for the stream as a whole.
    conv_fail = run(binary, root, "alloc_conv_fail", blocks=2, fdp_enabled=False, ruh_a=0, ruh_b=0)
    r.check(conv_fail["rc"] != 0 and "empty pool" in conv_fail["out"],
            "allocator reservation: conventional FAILS at 2 blocks (below its own minimum)",
            conv_fail["out"][-200:])
    conv_ok = run(binary, root, "alloc_conv_ok", blocks=3, fdp_enabled=False, ruh_a=0, ruh_b=0)
    r.check(conv_ok["rc"] == 0,
            "allocator reservation: conventional SUCCEEDS at 3 blocks -- its own measured minimum",
            f"rc={conv_ok['rc']}  {conv_ok['out'][-200:]}")

    fdp_fail = run(binary, root, "alloc_fdp_fail", blocks=32, fdp_enabled=True, ruh_a=1, ruh_b=2)
    r.check(fdp_fail["rc"] != 0 and "empty pool" in fdp_fail["out"],
            "allocator reservation: FDP FAILS at 32 blocks for the IDENTICAL workload "
            "conventional already succeeds at with 29 fewer blocks",
            fdp_fail["out"][-200:])
    fdp_ok = run(binary, root, "alloc_fdp_ok", blocks=33, fdp_enabled=True, ruh_a=1, ruh_b=2)
    r.check(fdp_ok["rc"] == 0,
            "allocator reservation: FDP SUCCEEDS at 33 blocks -- its own measured minimum, "
            "11x conventional's -- do NOT claim FDP and conventional are physically "
            "equivalent even before any data is written",
            f"rc={fdp_ok['rc']}  {fdp_ok['out'][-200:]}")

    # ---- End-to-end overlapping-LPA overwrite, through the REAL flow ----
    # Per the end-to-end qualification review: NOT a substitute built from
    # directly-constructed flash transactions (that is
    # tests/unit/test_fdp_multi_producer_placement.cpp's own Scenario 3) --
    # this drives the real generator, real NVMe SQE encode/decode, real
    # UserRequest and real AddressMappingUnitPageLevel write path for both
    # producers' requests. Confirmed by direct instrumented tracing (not
    # committed here, since it would require production-code changes to keep)
    # that this exact scenario fires AddressMappingUnitPageLevel's
    # InvalidatePage call on producer A's original physical page before
    # resolving producer B's new one, with both requests reaching the
    # identical stream's one mapping domain -- what this permanent test
    # asserts is the external, production-observable consequence of that:
    # both producers' own Generated/Serviced counts are exactly 1 (proving
    # producer B's write is a genuinely separate, successfully-generated and
    # -completed request, not a replay or a dropped/merged one), and the flow
    # overall reports generated == serviced == 2.
    overlap = run_raw(binary, root, "overlap_same_ruh", blocks=64, fdp_enabled=True,
                       workload=overlap_workload_xml(ruh_a=1, ruh_b=1))
    r.check(overlap["rc"] == 0,
            "overlap (same RUH): the run completes -- producer A's write, then producer B's "
            "overwrite of the identical LPA, both succeed",
            f"rc={overlap['rc']}  {overlap['out'][-300:]}")
    if overlap["xml_exists"]:
        m = re.search(r'total requests generated:\s*(\d+) total requests serviced:(\d+)', overlap["out"])
        r.check(bool(m) and m.group(1) == m.group(2) == "2",
                "overlap (same RUH): the flow reports generated == serviced == 2",
                overlap["out"][-300:])
        r.check(producer_attr(overlap["xml"], "A", "Generated") == "1" and
                producer_attr(overlap["xml"], "A", "Serviced") == "1",
                "overlap (same RUH): producer A's own write is generated and serviced exactly once")
        r.check(producer_attr(overlap["xml"], "B", "Generated") == "1" and
                producer_attr(overlap["xml"], "B", "Serviced") == "1",
                "overlap (same RUH): producer B's own OVERWRITE is a genuinely separate, "
                "successfully generated and serviced request -- not a replay of A's, not "
                "dropped, not silently merged")

    overlap_sep = run_raw(binary, root, "overlap_separate_ruh", blocks=64, fdp_enabled=True,
                          workload=overlap_workload_xml(ruh_a=1, ruh_b=2))
    r.check(overlap_sep["rc"] == 0,
            "overlap (separate RUH, producer B overwrites with a DIFFERENT placement handle "
            "than A originally used): the run completes -- an overwrite's placement is its "
            "own write's handle, not inherited from whichever handle wrote the LPA before",
            f"rc={overlap_sep['rc']}  {overlap_sep['out'][-300:]}")
    if overlap_sep["xml_exists"]:
        m = re.search(r'total requests generated:\s*(\d+) total requests serviced:(\d+)', overlap_sep["out"])
        r.check(bool(m) and m.group(1) == m.group(2) == "2",
                "overlap (separate RUH): the flow reports generated == serviced == 2")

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
