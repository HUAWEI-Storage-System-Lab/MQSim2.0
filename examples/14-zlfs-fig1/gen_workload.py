#!/usr/bin/env python3
"""Generate a workload.xml for one (workload type, active-zone-count) point
of the Z-LFS Figure 1-inspired sweep.

One IOFlowZNS/QUEUE_DEPTH flow, Average_No_of_Reqs_in_Queue=32,
ZNS_Active_Zones=N. This flow's own STREAMING address generator is a
single linear counter spanning its entire [zone 0, zone N) address
range: it fills zone 0 to its own full capacity before ever advancing
into zone 1's range, rather than distributing requests evenly across all
N zones from the start. Consequently, a request total smaller than
N x zone_capacity does not give every zone a smaller share of activity --
it leaves the later zones completely untouched. Full per-zone capacity is
therefore not a tunable choice here: it is the only volume under which
all N configured zones receive any I/O at all. See README.md's "Modeled
device and workload" section for the full explanation.

Reads precondition the entire zone (Initial_Occupancy_Percentage=100), so
every read request -- which spans the zone's own full capacity -- targets
a previously written, valid, physically mapped page.
"""
import sys

CHANNELS = 16
DIES = 8
PLANES_PER_DIE = 2
SECTOR_BYTES = 512

# Requests/zone per workload: each equals exactly one zone's own full
# capacity (4 MiB) at this example's geometry.
REQS_PER_ZONE = {
    "write_4k": 1024, "read_4k": 1024,
    "write_128k": 32, "read_128k": 32,
    "write_2m": 2,
}
REQUEST_BYTES = {
    "write_4k": 4096, "read_4k": 4096,
    "write_128k": 131072, "read_128k": 131072,
    "write_2m": 2097152,
}


def build(workload, n_zones, seed=1):
    req_bytes = REQUEST_BYTES[workload]
    req_sectors = req_bytes // SECTOR_BYTES
    reqs_per_zone = REQS_PER_ZONE[workload]
    total_requests = reqs_per_zone * n_zones
    is_read = workload.startswith("read")
    read_pct = 100 if is_read else 0
    precond = 100 if is_read else 0
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_ZNS_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>{",".join(str(c) for c in range(CHANNELS))}</Channel_IDs>
\t\t\t\t<Chip_IDs>0</Chip_IDs>
\t\t\t\t<Die_IDs>{",".join(str(d) for d in range(DIES))}</Die_IDs>
\t\t\t\t<Plane_IDs>{",".join(str(p) for p in range(PLANES_PER_DIE))}</Plane_IDs>
\t\t\t\t<Initial_Occupancy_Percentage>{precond}</Initial_Occupancy_Percentage>
\t\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t\t<Host_Completion_Check_Delay>0</Host_Completion_Check_Delay>
\t\t\t\t<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
\t\t\t</Stream_Details>
\t\t\t<Working_Set_Percentage>100</Working_Set_Percentage>
\t\t\t<Read_Percentage>{read_pct}</Read_Percentage>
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
    ap.add_argument("--workload", required=True, choices=list(REQUEST_BYTES.keys()))
    ap.add_argument("--n-zones", type=int, required=True)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    xml = build(args.workload, args.n_zones, args.seed)
    with open(args.out, "w") as f:
        f.write(xml)
    print(f"wrote {args.out}: workload={args.workload} n_zones={args.n_zones} "
          f"total_requests={REQS_PER_ZONE[args.workload] * args.n_zones}")
