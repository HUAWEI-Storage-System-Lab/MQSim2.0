#!/usr/bin/env python3
"""ZNS multi-stream global address correctness (P2.5 repair, Option A).

HostInterfaceNVMe::segmentUserRequest used to rebase every stream's LBA to a
stream-local zero before deriving the flash-layer LPA. Correct for ordinary
multi-stream address partitioning, where each stream's logical window
genuinely is independent; wrong for ZNS, where FlashBlockManagerZNS::
getAddressFromLPA and AddressMappingUnitZNS's own zone_id = lpa /
zone_size_pages recovery need the device's ONE global LPA space. A stream
whose own window happened to start at global zone 0 saw no symptom
(subtracting 0 is a no-op); every other stream -- including a lone stream at
a nonzero starting zone, with no second stream involved at all -- collapsed
onto the wrong physical block.

Internal physical-state assertions (zone_block_map_, VerifyPreconditionedState
accounting, reset ownership, zone-capacity-vs-stride padding) are covered by
tests/unit/test_zns_global_address_correctness.cpp, which reaches into
private state directly. This file exercises the identical defect class
end-to-end, through the real, unmodified host-to-flash path -- the same way
a real workload does -- and asserts on OBSERVABLE behaviour: completion
counts, specific ERROR text, and read-after-write success/failure, each
chosen because it can ONLY come out right if the live write path resolves
every stream's zone identity correctly.

Each case is runnable standalone: `python3 test_global_address_correctness.py --binary <path>`.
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

# Deliberately tiny and power-of-two throughout (1 block/zone, 8 pages/block,
# 16384B pages -> 32 sectors/page -> 256-sector zones, already a power of
# two) so this file's own geometry stays simple; the capacity-vs-stride
# distinction has its own dedicated coverage in the unit test above.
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

# zone_size_sectors = 256 (1 block * 8 pages * 32 sectors/page); zone-aligned LBAs below are multiples of 256.
ZONE_SIZE_SECTORS = 256
PAGE_SECTORS = 32


def _flow_xml(*, starting_zone: int, active_zones: int, total_requests: int,
              seed: int, occupancy: int = 0, script: str = "") -> str:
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
\t\t\t<Address_Alignment_Unit>32</Address_Alignment_Unit>
\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t<Average_Request_Size>32</Average_Request_Size>
\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t<Seed>{seed}</Seed>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Average_No_of_Reqs_in_Queue>1</Average_No_of_Reqs_in_Queue>
\t\t\t<Intensity>1000</Intensity>
\t\t\t<Stop_Time>0</Stop_Time>
\t\t\t<Total_Requests_To_Generate>{total_requests}</Total_Requests_To_Generate>
\t\t\t<ZNS_Active_Zones>{active_zones}</ZNS_Active_Zones>
\t\t\t<ZNS_Use_Zone_Append>false</ZNS_Use_Zone_Append>
\t\t\t<ZNS_Reset_When_Full>false</ZNS_Reset_When_Full>
\t\t\t<ZNS_Starting_Zone_Id>{starting_zone}</ZNS_Starting_Zone_Id>
{script}\t\t</IO_Flow_Parameter_Set_ZNS_Synthetic>
"""


def _script_xml(ops: list[tuple]) -> str:
    if not ops:
        return ""
    body = []
    for op in ops:
        if op[0] == "READ":
            body.append(f"\t\t\t\t<Op><Op_Kind>READ</Op_Kind><LBA>{op[1]}</LBA><Sectors>{op[2]}</Sectors></Op>")
        elif op[0] == "RESET":
            body.append(f"\t\t\t\t<Op><Op_Kind>ZONE_MGMT_SEND</Op_Kind><Action>RESET</Action><Zone_Slba>{op[1]}</Zone_Slba></Op>")
    return "\t\t\t<Zone_Mgmt_Script>\n" + "\n".join(body) + "\n\t\t\t</Zone_Mgmt_Script>\n"


def _workload_xml(flows_xml: str) -> str:
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
{flows_xml}\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def run(binary: Path, root: Path, name: str, *, flows_xml: str, blocks: int = 8,
        enabled_preconditioning: bool = False, mar: int = 8, timeout: int = 60) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(SSDCONFIG_TEMPLATE.format(
        blocks=blocks, enabled_preconditioning=str(enabled_preconditioning).lower(), mar=mar))
    (d / "workload.xml").write_text(_workload_xml(flows_xml))
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else ""}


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
    root = Path("/tmp/mqsim_zns_global_address_correctness_runs")
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)

    r = Result()

    # ---- 1: two streams, zones 0 and 1, each owns 4 pages (half a zone) ----
    flows = _flow_xml(starting_zone=0, active_zones=1, total_requests=4, seed=11) + \
            _flow_xml(starting_zone=1, active_zones=1, total_requests=4, seed=22)
    res = run(binary, root, "case1_two_stream", flows_xml=flows)
    r.check(res["rc"] == 0, "case1: two-stream run completes cleanly", res["out"])
    r.check(attr(res["xml"], "Flow_Zone_Crosstalk") == "0", "case1: no crosstalk reported")
    # Both flows report full completion -- the OBSERVABLE symptom distinguishing
    # a clean run from one where the second flow's writes silently landed on
    # a page the first flow's block bookkeeping had already consumed (which,
    # pre-fix, this exact two-zone-of-one-plane shape reaches).
    gens = re.findall(r"total requests generated: (\d+) total requests serviced:(\d+)", res["out"])
    r.check(len(gens) == 2 and all(g == s for g, s in gens),
        "case1: both flows report generated == serviced", str(gens))

    # ---- 2: four streams, disjoint zones 0..3 ----
    flows = "".join(_flow_xml(starting_zone=z, active_zones=1, total_requests=4, seed=10 + z) for z in range(4))
    res = run(binary, root, "case2_four_stream", flows_xml=flows, blocks=8)
    r.check(res["rc"] == 0, "case2: four-stream run completes cleanly", res["out"])
    r.check(attr(res["xml"], "Flow_Zone_Crosstalk") == "0", "case2: no crosstalk reported")
    gens = re.findall(r"total requests generated: (\d+) total requests serviced:(\d+)", res["out"])
    r.check(len(gens) == 4 and all(g == s for g, s in gens),
        "case2: all four flows report generated == serviced", str(gens))

    # ---- 3: single stream at nonzero zone (12), no preconditioning ----
    flows = _flow_xml(starting_zone=12, active_zones=1, total_requests=4, seed=1)
    res = run(binary, root, "case3_single_zone12_noprecond", flows_xml=flows, blocks=16)
    r.check(res["rc"] == 0, "case3: single-stream zone-12 (no precond) completes cleanly", res["out"])
    gens = re.findall(r"total requests generated: (\d+) total requests serviced:(\d+)", res["out"])
    r.check(len(gens) == 1 and gens[0][0] == gens[0][1],
        "case3: zone-12 stream reports generated == serviced", str(gens))

    # ---- 4/10: single stream at zone 12, WITH preconditioning, then read-after-write ----
    # 50% of this stream's own 8-page zone == 4 preconditioned pages; a script
    # READ at the zone's own first page must then succeed (data is there), not
    # raise "ZNS read violation" against the WRONG zone's write pointer.
    flows = _flow_xml(starting_zone=12, active_zones=1, total_requests=0, seed=1, occupancy=50,
                       script=_script_xml([("READ", 12 * ZONE_SIZE_SECTORS, PAGE_SECTORS)]))
    res = run(binary, root, "case4_zone12_precond_readback", flows_xml=flows, blocks=16,
              enabled_preconditioning=True)
    r.check(res["rc"] == 0, "case4/10: zone-12 precond + read-after-write succeeds", res["out"])
    r.check("ZNS read violation" not in res["out"],
        "case4/10: no read-violation against the wrong zone's write pointer")
    r.check(attr(res["xml"], "Total_Zone_Resets") is not None, "case4/10: result XML well-formed")

    # ---- 8/9: write at correct next write-pointer position succeeds; behind it is rejected ----
    # A STREAMING flow's own first write always targets its own write pointer
    # (offset 0), so this is implicitly covered by case 1-4's clean completions.
    # The out-of-order rejection is exercised explicitly via the script path:
    # precondition nothing, then try to READ past the (still-zero) write
    # pointer -- the existing, unmodified read-validation gate must still
    # refuse it, now checking the CORRECT (global) zone's pointer.
    flows = _flow_xml(starting_zone=12, active_zones=1, total_requests=0, seed=1,
                       script=_script_xml([("READ", 12 * ZONE_SIZE_SECTORS, PAGE_SECTORS)]))
    res = run(binary, root, "case9_read_ahead_of_wp", flows_xml=flows, blocks=16)
    r.check(res["rc"] != 0, "case9: reading ahead of zone 12's own (zero) write pointer is refused")
    r.check("ZNS read violation: Accessing unwritten logical address" in res["out"] and "zone 12" in res["out"],
        "case9: refusal correctly names zone 12 (the real global zone), not zone 0", res["out"])

    # ---- 11: out-of-range LBA is refused explicitly, not silently wrapped ----
    # A script READ at a GLOBAL LBA outside stream 0's own configured zone
    # range (zone 0 only, i.e. sectors [0,256)) must be refused as a host
    # protocol violation, not silently remapped into stream 0's own zone
    # (the non-ZNS wrap behaviour, deliberately NOT applied to ZNS).
    flows = _flow_xml(starting_zone=0, active_zones=1, total_requests=0, seed=1,
                       script=_script_xml([("READ", 5 * ZONE_SIZE_SECTORS, PAGE_SECTORS)]))
    res = run(binary, root, "case11_out_of_range", flows_xml=flows, blocks=16)
    r.check(res["rc"] != 0, "case11: a read outside this stream's own zone range is refused")
    r.check("host protocol violation" in res["out"] and "not silently remapped" in res["out"],
        "case11: refused with the dedicated out-of-range diagnostic, not silently wrapped", res["out"])

    # ---- 14: single stream at zone 0 -- the pre-existing, always-correct control ----
    flows = _flow_xml(starting_zone=0, active_zones=2, total_requests=12, seed=1)
    res = run(binary, root, "case14_single_zone_zero_control", flows_xml=flows, blocks=8)
    r.check(res["rc"] == 0, "case14: single-stream zone-0 control completes cleanly", res["out"])
    gens = re.findall(r"total requests generated: (\d+) total requests serviced:(\d+)", res["out"])
    r.check(len(gens) == 1 and gens[0][0] == gens[0][1] == "12",
        "case14: zone-0 control reports generated == serviced == 12", str(gens))

    # ---- 6: STREAMING vs RANDOM_UNIFORM preconditioning distribution, nonzero zone ----
    for strategy in ("STREAMING", "RANDOM_UNIFORM"):
        flows_xml_str = _flow_xml(starting_zone=8, active_zones=4, total_requests=0, seed=1, occupancy=25)
        flows_xml_str = flows_xml_str.replace(
            "<ZNS_Starting_Zone_Id>8</ZNS_Starting_Zone_Id>",
            f"<ZNS_Starting_Zone_Id>8</ZNS_Starting_Zone_Id>\n\t\t\t<ZNS_Preconditioning_Distribution>{strategy}</ZNS_Preconditioning_Distribution>")
        res = run(binary, root, f"case6_{strategy.lower()}", flows_xml=flows_xml_str, blocks=16,
                  enabled_preconditioning=True)
        r.check(res["rc"] == 0, f"case6 [{strategy}]: nonzero-zone preconditioning completes cleanly", res["out"])
        m = re.search(r"requested (\d+)% of (\d+) usable logical pages, target (\d+), selected (\d+), mapped (\d+)", res["out"])
        r.check(m is not None, f"case6 [{strategy}]: preconditioning banner present", res["out"])
        if m:
            usable = int(m.group(2))
            r.check(usable == 32, f"case6 [{strategy}]: usable pages scoped to this stream's own 4 zones (32), not the whole 16-zone device",
                "usable=" + str(usable))

    print("=" * 78)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail[:300]}")
    print("=" * 78)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: PASS" if not r.failed else f"RESULT: FAIL ({len(r.failed)})")
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
