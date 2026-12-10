#!/usr/bin/env python3
"""Generate the shared-placement vs. distinct-RUH FDP configs from the shared
gc_pressure fixture: one ssdconfig.xml, and two workloads (workload_shared.xml,
workload_distinct.xml) that differ only in the cold stream's FDPPlacementHandle.

Geometry: Flash_Channel_Count=1, Chip_No_Per_Channel=1, Die_No_Per_Chip=1,
Plane_No_Per_Die=2, Block_No_Per_Plane=128. Both streams declare the SAME
channel/chip/die/plane set (they share the device's full address space, as a
real hot/cold write mix on one namespace would), so MQSim's address
partitioning unit splits each shared plane's physical pages evenly between
the two concurrent flows (confirmed from
src/utils/LogicalAddressPartitioningUnit.h: "GetShareOfPhyscialPagesInPlane
... the reciprocal of the number of flows this device assigned that plane
to"). Block_No_Per_Plane=128 is the result of an empirical search, not an
arbitrary pick: the base fixture's own 64 blocks/plane cannot even start this
workload ("Requesting a free block from an empty pool!" -- two streams
sharing a plane this small exhaust it before GC can reclaim anything), while
192+ blocks never reaches GC at this request count (Total_GC_Executions=0);
96-128 is the narrow band that reaches real, repeatable GC pressure without
running the pool dry.

Enabled_Preconditioning is left false (not merely unset -- actively
confirmed infeasible): running this exact geometry and workload shape with
Enabled_Preconditioning=true, even at 0% occupancy on both streams, throws
"Stream 0 holds 24 valid physical pages after preconditioning, but the
mapping table accounts for only 0 user-data pages plus 12 mapping pages" --
reproduced with FDP both on and off, so it is a pre-existing preconditioning
defect specific to multiple concurrent streams sharing the same physical
planes, not anything to do with FDP placement. This is reported as a
discovered simulator-level defect in this example's README; worked around
here (as in Example 4) by building GC pressure from the write volume itself
on an initially-empty device rather than from a pre-filled starting
occupancy."""
import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent
BASE_CFG = (REPO / "tests/storage/fixtures/gc_pressure.ssdconfig.xml").read_text()

GEO = {"Flash_Channel_Count": 1, "Chip_No_Per_Channel": 1,
       "Die_No_Per_Chip": 1, "Plane_No_Per_Die": 2, "Block_No_Per_Plane": 128}

REQUESTS_PER_STREAM = 8000
SEED_HOT = 6533
SEED_COLD = 9001


def make_cfg() -> str:
    cfg = BASE_CFG
    for k, v in GEO.items():
        cfg = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", cfg)
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 "<Enabled_Preconditioning>false</Enabled_Preconditioning>", cfg)
    cfg = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>", "<NVMeFDPEnabled>true</NVMeFDPEnabled>", cfg)
    return cfg


def stream_block(*, working_set_pct: int, requests: int, seed: int, handle: int, rgi: int = 0) -> str:
    n_ch, n_chip, n_die, n_plane = (GEO["Flash_Channel_Count"], GEO["Chip_No_Per_Channel"],
                                     GEO["Die_No_Per_Chip"], GEO["Plane_No_Per_Die"])
    ids = lambda n: ",".join(str(i) for i in range(n))
    return f"""\t<IO_Flow_Parameter_Set_Synthetic>
\t\t<Priority_Class>HIGH</Priority_Class>
\t\t<Stream_Details>
\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t<Channel_IDs>{ids(n_ch)}</Channel_IDs>
\t\t\t<Chip_IDs>{ids(n_chip)}</Chip_IDs>
\t\t\t<Die_IDs>{ids(n_die)}</Die_IDs>
\t\t\t<Plane_IDs>{ids(n_plane)}</Plane_IDs>
\t\t\t<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
\t\t\t<Host_Request_Submission_Delay>1000</Host_Request_Submission_Delay>
\t\t</Stream_Details>
\t\t<Working_Set_Percentage>{working_set_pct}</Working_Set_Percentage>
\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t<Read_Percentage>50</Read_Percentage>
\t\t<Address_Distribution>RANDOM_UNIFORM</Address_Distribution>
\t\t<Percentage_of_Hot_Region>0</Percentage_of_Hot_Region>
\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t<Address_Alignment_Unit>16</Address_Alignment_Unit>
\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t<Average_Request_Size>8</Average_Request_Size>
\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t<Seed>{seed}</Seed>
\t\t<Average_No_of_Reqs_in_Queue>32</Average_No_of_Reqs_in_Queue>
\t\t<Intensity>32768</Intensity>
\t\t<Stop_Time>0</Stop_Time>
\t\t<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>
\t\t<FDPReclaimGroupIdentifier>{rgi}</FDPReclaimGroupIdentifier>
\t\t<FDPPlacementHandle>{handle}</FDPPlacementHandle>
\t</IO_Flow_Parameter_Set_Synthetic>
"""


def make_wl(*, hot_handle: int, cold_handle: int) -> str:
    # Hot: small working set (5%) -- frequent overwrites of a narrow LBA range.
    # Cold: large working set (80%) -- mostly first-time writes, little overwrite.
    hot = stream_block(working_set_pct=5, requests=REQUESTS_PER_STREAM, seed=SEED_HOT, handle=hot_handle)
    cold = stream_block(working_set_pct=80, requests=REQUESTS_PER_STREAM, seed=SEED_COLD, handle=cold_handle)
    return f"<?xml version=\"1.0\" encoding=\"us-ascii\"?>\n<MQSim_IO_Scenarios>\n<IO_Scenario>\n{hot}{cold}</IO_Scenario>\n</MQSim_IO_Scenarios>\n"


if __name__ == "__main__":
    (HERE / "ssdconfig.xml").write_text(make_cfg())
    (HERE / "workload_shared.xml").write_text(make_wl(hot_handle=1, cold_handle=1))
    (HERE / "workload_distinct.xml").write_text(make_wl(hot_handle=1, cold_handle=2))
    print("wrote ssdconfig.xml, workload_shared.xml, workload_distinct.xml")
