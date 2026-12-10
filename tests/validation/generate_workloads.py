#!/usr/bin/env python3
"""Generate UTF-8 MQSim workload XML files for SplitFTL validation sweeps."""
from __future__ import annotations

from pathlib import Path

ROOT = Path(__file__).resolve().parent
WORKLOADS = ROOT / "workloads"
WORKLOADS.mkdir(exist_ok=True)

LATENCY_SYNTH = """<?xml version="1.0" encoding="utf-8"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>
\t\t\t<Channel_IDs>0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15</Channel_IDs>
\t\t\t<Chip_IDs>0,1</Chip_IDs>
\t\t\t<Die_IDs>0,1</Die_IDs>
\t\t\t<Plane_IDs>0,1,2,3</Plane_IDs>
\t\t\t<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>
\t\t\t<Working_Set_Percentage>100</Working_Set_Percentage>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Read_Percentage>{read_pct}</Read_Percentage>
\t\t\t<Address_Distribution>{address_dist}</Address_Distribution>
\t\t\t<Percentage_of_Hot_Region>0</Percentage_of_Hot_Region>
\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t<Address_Alignment_Unit>{align_sectors}</Address_Alignment_Unit>
\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t<Average_Request_Size>{req_sectors}</Average_Request_Size>
\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t<Seed>1234</Seed>
\t\t\t<Average_No_of_Reqs_in_Queue>{qd}</Average_No_of_Reqs_in_Queue>
\t\t\t<Stop_Time>0</Stop_Time>
\t\t\t<Total_Requests_To_Generate>{total_reqs}</Total_Requests_To_Generate>
\t\t</IO_Flow_Parameter_Set_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""

IOPS_SYNTH = """<?xml version="1.0" encoding="utf-8"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>
\t\t\t<Channel_IDs>0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15</Channel_IDs>
\t\t\t<Chip_IDs>0,1</Chip_IDs>
\t\t\t<Die_IDs>0,1</Die_IDs>
\t\t\t<Plane_IDs>0,1,2,3</Plane_IDs>
\t\t\t<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>
\t\t\t<Working_Set_Percentage>100</Working_Set_Percentage>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Read_Percentage>{read_pct}</Read_Percentage>
\t\t\t<Address_Distribution>{address_dist}</Address_Distribution>
\t\t\t<Percentage_of_Hot_Region>0</Percentage_of_Hot_Region>
\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t<Address_Alignment_Unit>{align_sectors}</Address_Alignment_Unit>
\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t<Average_Request_Size>{req_sectors}</Average_Request_Size>
\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t<Seed>1234</Seed>
\t\t\t<Average_No_of_Reqs_in_Queue>{qd}</Average_No_of_Reqs_in_Queue>
\t\t\t<Stop_Time>0</Stop_Time>
\t\t\t<Total_Requests_To_Generate>{total_reqs}</Total_Requests_To_Generate>
\t\t</IO_Flow_Parameter_Set_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""

# The throughput points are closed loop: the flow keeps exactly `qd` requests
# outstanding and issues the next one as each completes, which is what a queue
# depth means to the device and what fio's iodepth produces.  They used to use
# the BANDWIDTH generator, which is open loop - it emits one request per
# exponentially spaced arrival and never reads the queue depth at all, so all
# five depths of a pattern offered identical load and the sweep measured nothing.
#
# Requests per point scale with the depth, so every depth gets the same number of
# completions per outstanding slot and the five points of a pattern stay
# comparable with each other.  How long a point must run to be comparable with a
# *hardware* measurement is a different question: it depends on the hardware
# protocol, which is not recorded anywhere in this project, so it is not decided
# here.
IOPS_COMPLETIONS_PER_SLOT = 1024


def write_latency(name: str, **kwargs) -> None:
    path = WORKLOADS / name
    path.write_text(LATENCY_SYNTH.format(**kwargs), encoding="utf-8")
    print(f"wrote {path.relative_to(ROOT)}")


def write_iops(name: str, **kwargs) -> None:
    path = WORKLOADS / name
    path.write_text(IOPS_SYNTH.format(**kwargs), encoding="utf-8")
    print(f"wrote {path.relative_to(ROOT)}")


def main() -> None:
    for qd in (1, 32):
        for read_pct in (10, 30, 50, 70, 90, 100):
            write_latency(
                f"latency_qd{qd}_read{read_pct}.xml",
                occupancy=100,
                read_pct=read_pct,
                address_dist="RANDOM_UNIFORM",
                align_sectors=8,
                req_sectors=8,
                qd=qd,
                total_reqs=max(200, qd * 32),
            )

    scenarios = [
        ("rand_read_4k", "RANDOM_UNIFORM", 8, 100),
        ("seq_read_128k", "STREAMING", 256, 100),
        ("rand_write_4k", "RANDOM_UNIFORM", 8, 0),
        ("seq_write_128k", "STREAMING", 256, 0),
    ]
    for qd in (1, 4, 8, 16, 32):
        for label, addr, sectors, read_pct in scenarios:
            write_iops(
                f"iops_{label}_qd{qd}.xml",
                occupancy=100,
                read_pct=read_pct,
                address_dist=addr,
                align_sectors=8 if sectors == 8 else 256,
                req_sectors=sectors,
                qd=qd,
                total_reqs=qd * IOPS_COMPLETIONS_PER_SLOT,
            )

    write_latency(
        "smoke.xml",
        occupancy=100,
        read_pct=50,
        address_dist="RANDOM_UNIFORM",
        align_sectors=8,
        req_sectors=8,
        qd=1,
        total_reqs=20,
    )


if __name__ == "__main__":
    main()
