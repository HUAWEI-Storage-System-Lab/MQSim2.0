#!/usr/bin/env python3
"""Self-contained config/workload builder for the quick WARP Figure 5 demo.

Reuses, at the identical 128-block-per-plane geometry and seed set, the
multi-producer configuration used by the full reference campaign (fixed
workload: SEQ sequential fill, INV uniform-random overwrite of the SEQ
region, RND uniform-random writes to an independent region). Nothing
here is a new workload design -- only the parts needed to run the two
reference M values (1 and 6) this example's own run_experiment.sh
exercises have been kept, so this file has no dependency on any other
worktree.
"""
import re
from pathlib import Path

PAGE_SECTORS = 32         # 32 * 512B sectors = 16384B page, matching Page_Capacity below
PAGES_PER_BLOCK = 8
OCC_FRAC = 0.25           # fraction of device capacity the SEQ producer fills first
BLOCKS = 128

# FDP_Placement_Handle for (SEQ, INV, RND). "NONE" leaves a write unhinted,
# which the no-hint FDP support resolves internally to the device's default
# reclaim-unit handle.
PLACEMENT = {
    "A_warp_nofdp": ("NONE", "NONE", "NONE"),
    "B_mixedfdp":   (1, 1, 2),
    "C_fdp":        (1, 2, 3),
}
COND_LABEL = {"A_warp_nofdp": "WARP-NoFDP", "B_mixedfdp": "MixedFDP", "C_fdp": "FDP"}

SSDCONFIG_TEMPLATE = (Path(__file__).parent / "ssdconfig_template.xml").read_text()


def ws_pages_for(blocks=BLOCKS):
    total_pages = blocks * PAGES_PER_BLOCK
    ws = OCC_FRAC * total_pages
    assert ws == int(ws), f"non-integer ws_pages at blocks={blocks}"
    return int(ws)


def quota_for(M, blocks=BLOCKS):
    ws = ws_pages_for(blocks)
    q = M * ws
    assert q == int(q), f"non-integer overwrite_quota at M={M}, blocks={blocks}"
    return int(q)


def _producer_xml(pid, quota, seed_a, seed_b, phase, handle, dist, region_start, region_len):
    return f"""\t\t\t<Producer>
\t\t\t\t<Producer_Id>{pid}</Producer_Id>
\t\t\t\t<LBA_Range_Start_Offset>{region_start}</LBA_Range_Start_Offset>
\t\t\t\t<LBA_Range_Length_Sectors>{region_len}</LBA_Range_Length_Sectors>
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
\t\t\t\t<FDP_Placement_Handle>{handle}</FDP_Placement_Handle>
\t\t\t\t<Phase>{phase}</Phase>
\t\t\t</Producer>
"""


def workload_xml(config_name, M, blocks=BLOCKS):
    ws_pages = ws_pages_for(blocks)
    overwrite_quota = quota_for(M, blocks)
    seq_h, inv_h, rnd_h = PLACEMENT[config_name]
    region_sectors = ws_pages * PAGE_SECTORS
    rnd_offset = region_sectors + PAGE_SECTORS * 4
    producers = _producer_xml("SEQ", ws_pages, 101, 201, 0, seq_h, "STREAMING", 0, region_sectors)
    producers += _producer_xml("INV", overwrite_quota, 301, 401, 1, inv_h, "RANDOM_UNIFORM", 0, region_sectors)
    producers += _producer_xml("RND", overwrite_quota, 501, 601, 1, rnd_h, "RANDOM_UNIFORM", rnd_offset, region_sectors)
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


def ssdconfig_xml(blocks=BLOCKS):
    return SSDCONFIG_TEMPLATE.format(blocks=blocks)


def boundary_attrs(xml):
    out = []
    for m in re.finditer(r'<[\w.]*MultiProducer\.PhaseBoundary\b([^>]*)/>', xml):
        out.append(dict(re.findall(r'(\w+)="([^"]*)"', m.group(1))))
    return out


def ftl_attrs(xml):
    m = re.search(r'<[\w.]*FTL\b[^>]*>', xml)
    return dict(re.findall(r'(\w+)="([^"]*)"', m.group(0))) if m else {}


def gc_copies_per_ruh(xml):
    m = re.search(r'<[\w.]*FTL\b[^>]*>', xml)
    if not m:
        return {}
    return {int(h): int(c) for h, c in re.findall(r'GC_Copies_RUH_(\d+)="(\d+)"', m.group(0))}


def generated_identity(xml):
    return {pid: {"generated": int(g), "serviced": int(s)}
            for pid, g, s in re.findall(
                r'<Producer Id="(\w+)" Generated="(\d+)" Serviced="(\d+)"', xml)}
