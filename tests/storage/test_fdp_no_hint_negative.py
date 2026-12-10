#!/usr/bin/env python3
"""Stage B2b no-hint FDP: subprocess-based negative controls.

Per the approved design, PRINT_ERROR is not refactored to be in-process
unit-testable -- these fatal paths are exercised the same way the rest of
this project's negative controls are: run the real binary against a
deliberately malformed workload, and assert the process exits 1 with the
expected stderr message. Complements test_fdp_no_hint_placement.cpp (the
deterministic, non-fatal unit tests) and the real-NVMe-request valid cases
already exercised manually during qualification.
"""
import re, shutil, subprocess, sys
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

PAGE_SECTORS = 32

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
			<NVMeFDPEnabled>true</NVMeFDPEnabled>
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
				<Block_No_Per_Plane>64</Block_No_Per_Plane>
				<Page_No_Per_Block>8</Page_No_Per_Block>
				<Page_Capacity>16384</Page_Capacity>
				<Page_Metadat_Capacity>448</Page_Metadat_Capacity>
			</Flash_Parameter_Set>
		</Device_Parameter_Set>
	</Storage_Subsystem_Parameter_Set>
</Execution_Parameter_Set>
"""


def producer_xml(handle, rgi="0"):
    return f"""\t\t\t<Producer>
\t\t\t\t<Producer_Id>P0</Producer_Id>
\t\t\t\t<LBA_Range_Start_Offset>0</LBA_Range_Start_Offset>
\t\t\t\t<LBA_Range_Length_Sectors>1024</LBA_Range_Length_Sectors>
\t\t\t\t<Address_Distribution>STREAMING</Address_Distribution>
\t\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t\t<Average_Request_Size>{PAGE_SECTORS}</Average_Request_Size>
\t\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t\t<Address_Alignment_Unit>{PAGE_SECTORS}</Address_Alignment_Unit>
\t\t\t\t<Address_Seed>1</Address_Seed>
\t\t\t\t<Size_Seed>2</Size_Seed>
\t\t\t\t<Request_Quota>4</Request_Quota>
\t\t\t\t<FDP_Reclaim_Group_Identifier>{rgi}</FDP_Reclaim_Group_Identifier>
\t\t\t\t<FDP_Placement_Handle>{handle}</FDP_Placement_Handle>
\t\t\t\t<Phase>0</Phase>
\t\t\t</Producer>
"""


def workload_xml(handle, rgi="0"):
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
{producer_xml(handle, rgi)}\t\t</IO_Flow_Parameter_Set_MultiProducer_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


CASES = [
    # (name, handle, rgi, expect_rc0, expect_stderr_substring)
    ("explicit_handle_0", "0", "0", True, None),
    ("explicit_handle_9", "9", "0", True, None),
    ("explicit_handle_10_rejected", "10", "0", False,
     "The specified RUH or RGI in the host IO request is greater than the allowed maximum value."),
    ("handle_11_out_of_range_rejected", "11", "0", False,
     "The RUH value is out of the allocated handle range!"),
    ("handle_65535_out_of_range_rejected", "65535", "0", False,
     "The RUH value is out of the allocated handle range!"),
    ("no_hint_none_resolves", "NONE", "0", True, None),
    # Partial sentinels: the generator's NONE syntax always forces BOTH
    # fields together (see IOFlowParameterSetMultiProducerSynthetic.cpp), so
    # a partial sentinel can only be expressed here via a raw numeric 65535
    # on exactly one field -- the other field's ordinary value.
    ("partial_sentinel_ruh_only_rejected", "65535", "0", False,
     "The RUH value is out of the allocated handle range!"),
]


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default="./MQSim")
    args = ap.parse_args()
    binary_abs = str(Path(args.binary).resolve())
    root = Path("/tmp/fdp_no_hint_negative_test")
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)

    failures = 0
    for name, handle, rgi, expect_rc0, expect_substr in CASES:
        d = root / name
        d.mkdir(parents=True)
        (d / "ssdconfig.xml").write_text(SSDCONFIG_TEMPLATE)
        (d / "workload.xml").write_text(workload_xml(handle, rgi))
        p = run_live_compat([binary_abs, "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=60, label=f"{_MqsimPath(__file__).stem}:main")
        ok = True
        if expect_rc0:
            if p.returncode != 0:
                ok = False
                detail = f"expected rc=0, got rc={p.returncode}, stderr_tail={p.stderr.strip()[-200:]}"
            else:
                detail = ""
        else:
            if p.returncode == 0:
                ok = False
                detail = "expected a fatal rejection (rc!=0), but the run succeeded"
            elif expect_substr not in p.stderr:
                ok = False
                detail = f"expected stderr to contain {expect_substr!r}, got: {p.stderr.strip()[-300:]}"
            else:
                detail = ""
        print(f"  {'PASS' if ok else 'FAIL'}  {name}" + (f"\n          {detail}" if detail else ""))
        if not ok:
            failures += 1

    print(f"\n{'RESULT: PASS' if failures == 0 else f'RESULT: FAIL ({failures} failures)'}")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
