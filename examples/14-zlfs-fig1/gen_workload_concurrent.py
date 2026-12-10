#!/usr/bin/env python3
"""Generate a workload.xml of N genuinely CONCURRENT ZNS flows, each
confined to its own single zone, running in the same
scenario at the same time -- not a single flow sweeping zones one at a
time (gen_workload.py's own mechanism, kept for the main sweep and now
explicitly labeled "sequential traversal" in the README).

Mechanism: multiple <IO_Flow_Parameter_Set_ZNS_Synthetic> blocks in one
<IO_Scenario> is an existing, already-tested MQSim capability (see
tests/zns/H01_multi_flow_disjoint_subsets) -- no production change was
needed or made for this. Each flow gets ZNS_Active_Zones=1 and its own
ZNS_Starting_Zone_Id, so every flow's own writes stay legally sequential
within its own zone (the ordinary STREAMING generator already enforces
this), while the N flows' requests are genuinely interleaved by the
engine's own event scheduling, not merely inferred from aggregate
channel-busy statistics.

Fixed aggregate host queue depth: AGGREGATE_QD (default 32) is split
evenly across the N flows (AGGREGATE_QD // N each), so "N concurrent
zones" means literally N zones each with their own share of a queue
depth that sums to the same fixed total regardless of N -- not N times
the per-flow depth. N must divide AGGREGATE_QD evenly. This directly
answers the review's point that 256 configured zones must never be
described as 256 concurrently outstanding requests: outstanding
requests are capped at AGGREGATE_QD throughout, split across however
many zones are actually concurrent.
"""
import sys

CHANNELS = 16
DIES = 8
PLANES_PER_DIE = 2
SECTOR_BYTES = 512
AGGREGATE_QD = 32

REQS_PER_ZONE = {"write_4k": 1024, "read_4k": 1024}
REQUEST_BYTES = {"write_4k": 4096, "read_4k": 4096}


def build(workload, n_zones, seed=1, aggregate_qd=AGGREGATE_QD, topology="a"):
    if aggregate_qd % n_zones != 0:
        raise ValueError(f"aggregate_qd={aggregate_qd} must be evenly divisible by n_zones={n_zones}")
    per_flow_qd = aggregate_qd // n_zones
    req_bytes = REQUEST_BYTES[workload]
    req_sectors = req_bytes // SECTOR_BYTES
    reqs_per_zone = REQS_PER_ZONE[workload]
    is_read = workload.startswith("read")
    read_pct = 100 if is_read else 0
    precond = 100 if is_read else 0
    if topology == "a":
        chip_ids, die_ids = "0", ",".join(str(d) for d in range(DIES))
    elif topology == "b":
        chip_ids, die_ids = ",".join(str(c) for c in range(DIES)), "0"
    else:
        raise ValueError(topology)

    flows = []
    for zone_id in range(n_zones):
        flows.append(f"""\t\t<IO_Flow_Parameter_Set_ZNS_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>{",".join(str(c) for c in range(CHANNELS))}</Channel_IDs>
\t\t\t\t<Chip_IDs>{chip_ids}</Chip_IDs>
\t\t\t\t<Die_IDs>{die_ids}</Die_IDs>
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
\t\t\t<Seed>{seed + zone_id}</Seed>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Average_No_of_Reqs_in_Queue>{per_flow_qd}</Average_No_of_Reqs_in_Queue>
\t\t\t<Intensity>1000</Intensity>
\t\t\t<Stop_Time>0</Stop_Time>
\t\t\t<Total_Requests_To_Generate>{reqs_per_zone}</Total_Requests_To_Generate>
\t\t\t<ZNS_Active_Zones>1</ZNS_Active_Zones>
\t\t\t<ZNS_Use_Zone_Append>false</ZNS_Use_Zone_Append>
\t\t\t<ZNS_Reset_When_Full>false</ZNS_Reset_When_Full>
\t\t\t<ZNS_Starting_Zone_Id>{zone_id}</ZNS_Starting_Zone_Id>
\t\t</IO_Flow_Parameter_Set_ZNS_Synthetic>""")

    body = "\n".join(flows)
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
{body}
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--workload", required=True, choices=list(REQUEST_BYTES.keys()))
    ap.add_argument("--n-zones", type=int, required=True)
    ap.add_argument("--aggregate-qd", type=int, default=AGGREGATE_QD)
    ap.add_argument("--topology", choices=["a", "b"], default="a")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    xml = build(args.workload, args.n_zones, args.seed, args.aggregate_qd, args.topology)
    with open(args.out, "w") as f:
        f.write(xml)
    per_flow_qd = args.aggregate_qd // args.n_zones
    print(f"wrote {args.out}: workload={args.workload} n_zones={args.n_zones} "
          f"aggregate_qd={args.aggregate_qd} per_flow_qd={per_flow_qd}")
