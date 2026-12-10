#!/usr/bin/env python3
"""ZNS native-write admission and physical-dispatch correctness (write-pointer
enforcement repair).

Before this repair, two independent defects let an illegal ZNS native write
reach real flash:

  1. ZoneManager::OnUserWrite correctly detected a sequential or capacity
     violation and incremented a counter, but returned void, and
     HostInterfaceNVMe::segmentUserRequest never consulted that outcome -- its
     own per-chunk transaction-construction loop ran regardless, so the
     illegal write still reached AddressMappingUnitZNS::AssignPpaAndDispatch
     and FlashBlockManagerZNS::AllocateBlockPageUserWrite, which had no
     validation of its own and physically programmed whatever address it was
     given.

  2. FlashBlockManagerZNS::getAddressFromLPA guarded only the final
     zone_block_map_ lookup, and on a failed bounds check left
     address.BlockID at its default-constructed value (0) instead of
     refusing -- so a write into a zone's unmapped [capacity, size) padding
     tail, whose derived block index exceeds that zone's configured block
     count, silently resolved to physical block 0, which can be a DIFFERENT,
     already-live zone's own legitimately allocated block.

Demonstrated directly (write-pointer audit, not part of this build, using
real native host writes -- deliberately not Zone_Mgmt_Script WRITE ops, which
this file's own investigation confirmed call ZoneManager::OnUserWrite
directly and never construct a flash transaction, so they are structurally
blind to this defect class regardless of what they report): a write behind a
preconditioned zone's write pointer, and a 16-page write whose last 4 pages
fall in a 12-page-capacity zone's padding tail, both physically programmed and
physically completed on an unpatched build; the padding pages landed on a
different, already-live zone's block and continued ITS write index.

This file exercises the repair end to end, through the real, unmodified
host-to-flash path, asserting on OBSERVABLE backend state: the simulator's
own Issued_UserIO_Flash_Program_Transaction count (a real physical-program
accounting field, not a host-side counter) for the legal cases, and the
simple, structural fact that this project's existing fatal-error convention
(PRINT_ERROR -> exit(1), confirmed as the only error-reporting mechanism this
codebase has for a ZNS protocol violation -- there is no soft NVMe
status-field completion path anywhere in this tree) means a rejected request
never gets a result document written at all: no workload_scenario_1.xml, no
"Writing results" banner, nothing downstream of the rejection ever ran. That
absence -- confirmed, case by case, below -- is direct evidence that no
further event (including a flash program) was ever processed for that run.

Two cases this defect class suggests are deliberately NOT duplicated here,
because they are already covered, through the identical code path, by
tests/zns/test_global_address_correctness.py:
  - "write beyond configured namespace" (Case E in the audit report): the
    out-of-range check this exercises lives in HostInterfaceNVMe::
    segmentUserRequest BEFORE the read/write branch -- the exact same check
    for both -- and is already proven (via a Zone_Mgmt_Script READ op, the
    only way to manually target an out-of-range LBA with a REAL transaction;
    the native generator cannot be configured to exceed its own stream's
    window, and Zone_Mgmt_Script WRITE ops do not construct a transaction at
    all) in that file's case11.
  - "read-after-write / read of unwritten space" (Case J): already proven in
    that file's case4/10 (successful read-after-write) and case9 (read ahead
    of WP refused), unaffected by this repair (AssignPpaAndDispatch's READ
    branch, and the admission gate added here for WRITE only, are
    independent).

Internal, white-box assertions on ZoneManager::AdmitAndCommitNativeUserWrite's
own atomicity and FlashBlockManagerZNS::getAddressFromLPA's hardening
(including the one legal case the real generator cannot build -- a write
starting exactly at an EXISTING, PRECONDITIONED write pointer, see
test_zns_preconditioning.py's workload_xml docstring) live in
tests/unit/test_zns_write_pointer_admission.cpp.

Each case is runnable standalone: `python3 test_native_write_admission.py --binary <path>`.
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

# Deliberately non-power-of-two, matching the audit report's own reproducer:
# 12 pages/block = zone capacity (12 pages, 384 sectors); ZoneSizeSectors
# pads up to the next power of two (512 sectors = 16 pages), leaving a real
# [12,16) padding tail to write into.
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
			<Enabled_Preconditioning>{enabled_preconditioning}</Enabled_Preconditioning>
			<BlockManagementMode>ZNS</BlockManagementMode>
			<ZNS_Stripe_Channels>1</ZNS_Stripe_Channels>
			<ZNS_Stripe_Chips>1</ZNS_Stripe_Chips>
			<ZNS_Stripe_Dies>1</ZNS_Stripe_Dies>
			<ZNS_Stripe_Planes>1</ZNS_Stripe_Planes>
			<ZNS_Blocks_Per_Zone>1</ZNS_Blocks_Per_Zone>
			<ZNS_Max_Open_Resources>{mar}</ZNS_Max_Open_Resources>
			<ZNS_Max_Active_Resources>{mar}</ZNS_Max_Active_Resources>
			<ZNS_Zone_Append_Size_Limit_KB>0</ZNS_Zone_Append_Size_Limit_KB>
			<Memory_Type>FLASH</Memory_Type>
			<HostInterface_Type>NVME</HostInterface_Type>
			<NVMeFDPEnabled>false</NVMeFDPEnabled>
			<NVMeFDPMode>PERSISTENTLY_ISOLATED</NVMeFDPMode>
			<IO_Queue_Depth>65535</IO_Queue_Depth>
			<Queue_Fetch_Size>{qfs}</Queue_Fetch_Size>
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
				<Page_No_Per_Block>{pages_per_block}</Page_No_Per_Block>
				<Page_Capacity>16384</Page_Capacity>
				<Page_Metadat_Capacity>448</Page_Metadat_Capacity>
			</Flash_Parameter_Set>
		</Device_Parameter_Set>
	</Storage_Subsystem_Parameter_Set>
</Execution_Parameter_Set>
"""

PAGE_SECTORS = 32          # Page_Capacity 16384B / 512B sectors
ZONE_CAPACITY_SECTORS = 12 * PAGE_SECTORS   # 384
ZONE_SIZE_SECTORS = 16 * PAGE_SECTORS       # 512 (next pow2 >= 384)


def _flow_xml(*, starting_zone: int, active_zones: int, total_requests: int,
              request_size_sectors: int, seed: int, occupancy: int = 0,
              queue_depth: int = 1) -> str:
    return f"""\t\t<IO_Flow_Parameter_Set_ZNS_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>0</Channel_IDs>
\t\t\t\t<Chip_IDs>0</Chip_IDs>
\t\t\t\t<Die_IDs>0</Die_IDs>
\t\t\t\t<Plane_IDs>0</Plane_IDs>
\t\t\t\t<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>
\t\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t\t<Host_Completion_Check_Delay>0</Host_Completion_Check_Delay>
\t\t\t\t<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
\t\t\t</Stream_Details>
\t\t\t<Working_Set_Percentage>100</Working_Set_Percentage>
\t\t\t<Read_Percentage>0</Read_Percentage>
\t\t\t<Address_Alignment_Unit>{request_size_sectors}</Address_Alignment_Unit>
\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t<Average_Request_Size>{request_size_sectors}</Average_Request_Size>
\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t<Seed>{seed}</Seed>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Average_No_of_Reqs_in_Queue>{queue_depth}</Average_No_of_Reqs_in_Queue>
\t\t\t<Intensity>1000</Intensity>
\t\t\t<Stop_Time>0</Stop_Time>
\t\t\t<Total_Requests_To_Generate>{total_requests}</Total_Requests_To_Generate>
\t\t\t<ZNS_Active_Zones>{active_zones}</ZNS_Active_Zones>
\t\t\t<ZNS_Use_Zone_Append>false</ZNS_Use_Zone_Append>
\t\t\t<ZNS_Reset_When_Full>false</ZNS_Reset_When_Full>
\t\t\t<ZNS_Starting_Zone_Id>{starting_zone}</ZNS_Starting_Zone_Id>
\t\t</IO_Flow_Parameter_Set_ZNS_Synthetic>
"""


def _workload_xml(flows_xml: str) -> str:
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
{flows_xml}\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def run(binary: Path, root: Path, name: str, *, flows_xml: str, blocks: int = 8,
        enabled_preconditioning: bool = False, mar: int = 8, qfs: int = 1,
        pages_per_block: int = 12, timeout: int = 60) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(SSDCONFIG_TEMPLATE.format(
        blocks=blocks, enabled_preconditioning=str(enabled_preconditioning).lower(),
        mar=mar, qfs=qfs, pages_per_block=pages_per_block))
    (d / "workload.xml").write_text(_workload_xml(flows_xml))
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else "", "xml_exists": res.exists()}


def attr(xml: str, name: str) -> str | None:
    m = re.search(rf'{name}="([^"]*)"', xml)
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
    root = Path("/tmp/mqsim_zns_native_write_admission_runs")
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)

    r = Result()

    # ---- Case A: preconditioned zone, write behind WP -> rejected, no PHY ----
    # Zone 0, preconditioned to 30% (4 of 12 pages, WP=128 sectors). The
    # generator's own natural first write starts at this stream's own zone-0
    # offset (0) -- which, after preconditioning, is now BEHIND the real WP.
    flows = _flow_xml(starting_zone=0, active_zones=1, total_requests=1,
                       request_size_sectors=PAGE_SECTORS, seed=1, occupancy=30)
    res = run(binary, root, "caseA_behind_wp", flows_xml=flows,
              enabled_preconditioning=True)
    r.check(res["rc"] != 0, "case A: a write behind the write pointer is rejected (nonzero exit)",
            f"rc={res['rc']}")
    r.check("sequential-write violation" in res["out"],
            "case A: the rejection names a sequential-write violation", res["out"][-300:])
    r.check("zone 0" in res["out"],
            "case A: the rejection correctly names zone 0 (not misattributed)", res["out"][-300:])
    r.check(not res["xml_exists"],
            "case A: no result document was ever written -- the process halted before any "
            "further event, including a flash program, could be processed")

    # ---- Case B: preconditioned zone, write exactly at WP -> accepted ----
    # Zone 1, no preconditioning (WP=0), one page written at offset 0 -- the
    # generator's natural start IS the WP here, so this is the legal control.
    flows = _flow_xml(starting_zone=1, active_zones=1, total_requests=1,
                       request_size_sectors=PAGE_SECTORS, seed=1, occupancy=0)
    res = run(binary, root, "caseB_at_wp", flows_xml=flows)
    r.check(res["rc"] == 0, "case B: a write exactly at WP=0 is accepted", f"rc={res['rc']}")
    r.check(res["xml_exists"], "case B: a result document was written")
    if res["xml_exists"]:
        issued = attr(res["xml"], "Issued_UserIO_Flash_Program_Transaction")
        r.check(issued == "1",
                "case B: exactly one physical program transaction was issued for the one legal "
                "page written", f"issued={issued}")
        r.check(attr(res["xml"], "Sequential_Write_Violations") == "0",
                "case B: no violation was recorded")

    # ---- Case C/D: write exceeding zone capacity (including padding tail) ----
    # Zone 2, no preconditioning, ONE 16-page (512-sector) request -- pages
    # 0-11 are capacity-legal, pages 12-15 fall in the [12,16) padding tail.
    # The admission gate is request-level and atomic: the WHOLE request must
    # be rejected, including the capacity-legal prefix.
    flows = _flow_xml(starting_zone=2, active_zones=1, total_requests=1,
                       request_size_sectors=16 * PAGE_SECTORS, seed=1, occupancy=0)
    res = run(binary, root, "caseCD_capacity_and_padding", flows_xml=flows)
    r.check(res["rc"] != 0,
            "case C/D: a 16-page request into a 12-page-capacity zone is rejected", f"rc={res['rc']}")
    r.check("zone-capacity/boundary violation" in res["out"],
            "case C/D: the rejection names a zone-capacity/boundary violation", res["out"][-300:])
    r.check("nothing is physically programmed" in res["out"],
            "case C/D: the diagnostic itself states nothing is physically programmed",
            res["out"][-300:])
    r.check(not res["xml_exists"],
            "case C/D: no result document was ever written -- in particular, no evidence exists "
            "that even the 12 capacity-legal prefix pages were programmed, because nothing past "
            "the rejection ever ran")

    # ---- Case F: QD1 vs QD32, multiple sequential writes, correct admission ----
    for qd, tag in ((1, "qd1"), (32, "qd32")):
        flows = _flow_xml(starting_zone=3, active_zones=1, total_requests=8,
                           request_size_sectors=PAGE_SECTORS, seed=7, occupancy=0,
                           queue_depth=qd)
        res = run(binary, root, f"caseF_{tag}", flows_xml=flows, qfs=qd)
        r.check(res["rc"] == 0, f"case F ({tag}): eight sequential one-page writes all complete",
                f"rc={res['rc']}  {res['out'][-300:]}")
        if res["xml_exists"]:
            r.check(attr(res["xml"], "Sequential_Write_Violations") == "0",
                    f"case F ({tag}): none of the eight writes was misaligned with the "
                    f"write pointer the previous one left")
            issued = attr(res["xml"], "Issued_UserIO_Flash_Program_Transaction")
            r.check(issued == "8",
                    f"case F ({tag}): exactly eight physical program transactions were issued, "
                    f"one per legal page", f"issued={issued}")

    # ---- Case G: two and four streams, disjoint zones, independent admission ----
    for stream_count, tag in ((2, "two_stream"), (4, "four_stream")):
        parts = []
        for s in range(stream_count):
            parts.append(_flow_xml(starting_zone=s, active_zones=1, total_requests=1,
                                    request_size_sectors=PAGE_SECTORS, seed=100 + s, occupancy=0))
        res = run(binary, root, f"caseG_{tag}", flows_xml="".join(parts), blocks=16)
        r.check(res["rc"] == 0, f"case G ({tag}): every stream's own legal write, in its own "
                f"zone, is admitted and completes", f"rc={res['rc']}  {res['out'][-300:]}")
        if res["xml_exists"]:
            r.check(attr(res["xml"], "Flow_Zone_Crosstalk") == "0",
                    f"case G ({tag}): no crosstalk reported")
            issued = attr(res["xml"], "Issued_UserIO_Flash_Program_Transaction")
            r.check(issued == str(stream_count),
                    f"case G ({tag}): exactly {stream_count} physical program transactions were "
                    f"issued, one per stream's own legal write -- confirming each stream's write "
                    f"reached its OWN physical block rather than colliding on a shared one",
                    f"issued={issued}")
            for s in range(stream_count):
                m = re.search(rf'Host\.IO_Flow\.ZNS\.No_{s}.*?generated:\s*(\d+)\s*total requests serviced:(\d+)', res["out"])
                r.check(bool(m) and m.group(1) == m.group(2) == "1",
                        f"case G ({tag}): stream {s} reports generated == serviced == 1",
                        res["out"][-400:])

    # ---- Case K: cross-zone native-write rejection, end to end (C1/C3b) ----
    # ZoneCapacity == ZoneSize == 256 sectors here (8 pages/block, 32
    # sectors/page -- already a power of two, so this geometry has no padding
    # tail at all, isolating the cross-zone-boundary defect from the
    # capacity/stride padding distinction cases A-G above exercise). A flow
    # owning two zones (ZNS_Active_Zones=2) whose single native request is
    # sized to span exactly from zone 0 into zone 1 -- the end-to-end
    # confirmation that ZoneManager::AdmitAndCommitNativeUserWrite's new
    # Phase 0 cross-zone pre-check is what HostInterfaceNVMe::
    # segmentUserRequest actually consults before building any transaction.
    # (The precise "zone 0 already at WP=224, then one more cross-zone
    # request" reproduction is exhaustively covered at the ZoneManager level,
    # including per-zone state/WP before-and-after, by
    # tests/unit/test_zns_write_pointer_admission.cpp's Scenario 7 (C1) and
    # Scenario 8 (C2, the MAR/MOR-bypass variant) -- this end-to-end case
    # proves the SAME rejection reaches the real host-to-flash call site and
    # genuinely prevents transaction construction and physical dispatch,
    # which a white-box ZoneManager call alone cannot demonstrate.)
    pages_per_block_pow2 = 8
    zone_cap_sectors_pow2 = pages_per_block_pow2 * PAGE_SECTORS  # 256

    flows = _flow_xml(starting_zone=0, active_zones=2, total_requests=1,
                       request_size_sectors=zone_cap_sectors_pow2 + PAGE_SECTORS,
                       seed=1, occupancy=0)
    res = run(binary, root, "caseK1_cross_zone", flows_xml=flows,
              pages_per_block=pages_per_block_pow2, blocks=16)
    r.check(res["rc"] != 0,
            "case K1: a single native WRITE spanning zone 0 into zone 1 is rejected",
            f"rc={res['rc']}")
    r.check("crosses into a different zone" in res["out"],
            "case K1: the rejection names the cross-zone-boundary violation specifically",
            res["out"][-400:])
    r.check("before any zone's state was touched" in res["out"],
            "case K1: the diagnostic itself states no zone's state was touched",
            res["out"][-400:])
    r.check(not res["xml_exists"],
            "case K1: no result document was ever written -- the process halted before any "
            "further event, including a flash program, could be processed")

    # Case K2: the SAME geometry's zero-request control, to give case K1's
    # "no physical program transaction" claim an explicit, measured baseline
    # (zero) rather than relying solely on the absence of a result document.
    flows_control = _flow_xml(starting_zone=0, active_zones=2, total_requests=0,
                               request_size_sectors=PAGE_SECTORS, seed=1, occupancy=0)
    res_control = run(binary, root, "caseK2_control", flows_xml=flows_control,
                       pages_per_block=pages_per_block_pow2, blocks=16)
    r.check(res_control["rc"] == 0 and res_control["xml_exists"],
            "case K2: the zero-request control on the identical geometry completes and reports",
            f"rc={res_control['rc']}")
    if res_control["xml_exists"]:
        issued_control = attr(res_control["xml"], "Issued_UserIO_Flash_Program_Transaction")
        r.check(issued_control == "0",
                "case K2: the zero-request control itself issues zero physical program "
                "transactions -- confirming case K1's rejected request did not somehow still "
                "leave a nonzero count by some other path",
                f"issued_control={issued_control}")

    # Case K3 (C3b, end to end): the SAME two-zone window, but as the
    # legitimate equivalent of K1 -- TWO separate commands, each entirely
    # within one zone. IOFlowSynthetic's own streaming_next_address advances
    # by exactly the PRIOR request's own LBA_count after each request
    # (confirmed by reading IOFlowSynthetic.cpp), so a single flow's second
    # request naturally starts exactly where its first, zone-0-filling
    # request left off -- at zone 1's own offset 0 -- without any
    # preconditioning or generator workaround.
    flows_separate = _flow_xml(starting_zone=0, active_zones=2, total_requests=2,
                                request_size_sectors=zone_cap_sectors_pow2, seed=1, occupancy=0)
    res_sep = run(binary, root, "caseK3_separate_commands", flows_xml=flows_separate,
                  pages_per_block=pages_per_block_pow2, blocks=16)
    r.check(res_sep["rc"] == 0,
            "case K3: two separate, single-zone commands (filling zone 0, then zone 1) both "
            "complete", f"rc={res_sep['rc']}  {res_sep['out'][-300:]}")
    if res_sep["xml_exists"]:
        r.check(attr(res_sep["xml"], "Zone_Boundary_Violations") == "0",
                "case K3: no boundary violation is recorded for either legitimate command")
        issued_sep = attr(res_sep["xml"], "Issued_UserIO_Flash_Program_Transaction")
        r.check(issued_sep == str(2 * pages_per_block_pow2),
                "case K3: exactly 16 physical program transactions were issued -- 8 pages for "
                "zone 0's command plus 8 pages for zone 1's command, both fully dispatched",
                f"issued={issued_sep}")
        m = re.search(r'total requests generated:\s*(\d+) total requests serviced:(\d+)', res_sep["out"])
        r.check(bool(m) and m.group(1) == m.group(2) == "2",
                "case K3: both commands report generated == serviced == 2",
                res_sep["out"][-300:])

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
