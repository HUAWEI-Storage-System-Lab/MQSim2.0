#!/usr/bin/env python3
"""Generate a workload.xml for the topology-A-vs-B comparison: same
single-flow STREAMING write_4k workload gen_workload.py
uses for the main sweep, but with Stream_Details' Channel_IDs/Chip_IDs/
Die_IDs adjusted to match whichever topology's own chip/die axis is being
exercised -- topology A has 8 dies/chip (1 chip/channel); topology B has
8 chips/channel (1 die/chip). See ssdconfig.xml and ssdconfig_topology_b.xml
for the full geometry derivation."""
import sys

CHANNELS = 16
SECTOR_BYTES = 512
REQS_PER_ZONE = 1024  # write_4k: one zone's own full capacity (4 MiB)
REQUEST_BYTES = 4096


def build(topology, n_zones, seed=1):
    req_sectors = REQUEST_BYTES // SECTOR_BYTES
    total_requests = REQS_PER_ZONE * n_zones
    if topology == "a":
        chip_ids = "0"
        die_ids = ",".join(str(d) for d in range(8))
    elif topology == "b":
        chip_ids = ",".join(str(c) for c in range(8))
        die_ids = "0"
    else:
        raise ValueError(topology)
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_ZNS_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>{",".join(str(c) for c in range(CHANNELS))}</Channel_IDs>
\t\t\t\t<Chip_IDs>{chip_ids}</Chip_IDs>
\t\t\t\t<Die_IDs>{die_ids}</Die_IDs>
\t\t\t\t<Plane_IDs>0,1</Plane_IDs>
\t\t\t\t<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
\t\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t\t<Host_Completion_Check_Delay>0</Host_Completion_Check_Delay>
\t\t\t\t<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
\t\t\t</Stream_Details>
\t\t\t<Working_Set_Percentage>100</Working_Set_Percentage>
\t\t\t<Read_Percentage>0</Read_Percentage>
\t\t\t<Address_Alignment_Unit>{req_sectors}</Address_Alignment_Unit>
\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t<Average_Request_Size>{req_sectors}</Average_Request_Size>
\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t<Seed>{seed}</Seed>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Average_No_of_Reqs_in_Queue>32</Average_No_of_Reqs_in_Queue>
\t\t\t<Intensity>1000</Intensity>
\t\t\t<Stop_Time>0</Stop_Time>
\t\t\t<Total_Requests_To_Generate>{total_requests}</Total_Requests_To_Generate>
\t\t\t<ZNS_Active_Zones>{n_zones}</ZNS_Active_Zones>
\t\t\t<ZNS_Use_Zone_Append>false</ZNS_Use_Zone_Append>
\t\t\t<ZNS_Reset_When_Full>false</ZNS_Reset_When_Full>
\t\t\t<ZNS_Starting_Zone_Id>0</ZNS_Starting_Zone_Id>
\t\t</IO_Flow_Parameter_Set_ZNS_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--topology", required=True, choices=["a", "b"])
    ap.add_argument("--n-zones", type=int, required=True)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    xml = build(args.topology, args.n_zones, args.seed)
    with open(args.out, "w") as f:
        f.write(xml)
    print(f"wrote {args.out}: topology={args.topology} n_zones={args.n_zones} "
          f"total_requests={REQS_PER_ZONE * args.n_zones}")
