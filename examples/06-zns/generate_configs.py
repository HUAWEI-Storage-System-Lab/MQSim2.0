#!/usr/bin/env python3
"""Generate the conventional (FDP-enabled, non-FDP) and ZNS configs from the
shared gc_pressure fixture.

All three runs use the SAME raw flash geometry: the gc_pressure fixture's own
2 channels x 1 chip x 2 dies x 4 planes x 64 blocks/plane x 64 pages/block
QLC geometry, 16384-byte (32-sector) pages. Zone capacity on this geometry is
32,768 sectors x 512 bytes/sector = 16 MiB (not 1 MiB -- an earlier draft of
this example mis-stated the unit conversion).

NVMeFDPEnabled differs between the conventional configs and this is NOT a
free choice -- it isolates FDP's own 11-reclaim-unit-handle frontier
reservation's contribution to GC pressure on this exact geometry (see
README.md's "What the conventional baseline actually is"). The ZNS config
cannot have NVMeFDPEnabled=true at all: BlockManagementMode=ZNS and
NVMeFDPEnabled=true are mutually exclusive (docs/FEATURES.md,
A02_mode_exclusivity_fdp_zns in tests/zns/).

ZNS write/reset mechanics are driven entirely by an explicit
Zone_Mgmt_Script with Zone_Mgmt_Script_Physical_Writes=true, which is
REQUIRED to reach real NAND at all: without it, scripted WRITE ops are
replayed as ZoneManager bookkeeping only (IOFlowZNS::replayZnsScriptFrom's
WRITE case calls ZoneManager::OnUserWrite directly, never constructing a
flash transaction) -- confirmed to be this example's exact original defect
(README.md's "Root cause" section).

This generator cycles a SINGLE zone through repeated
fill/reset/refill cycles (fill, reset, refill, reset, ..., final partial
fill) rather than writing once each to several different zones. This is
what makes the comparison a genuine sustained-write, repeated-reclamation-
and-reuse experiment: the same logical zone is actually reused multiple
times, not merely filled once into empty capacity. This is possible
because IOFlowZNS::submitPhysicalWriteRunFrom
(src/host/IOFlows/IOFlowZNS.cpp) now submits EVERY maximal contiguous
WRITE run in the script as real NAND activity, not only the first -- a
prior restriction, confirmed to be an incomplete implementation rather
than an intentional limit, that previously made a reset-then-refill cycle
fall back to ZoneManager bookkeeping only for the refill (see tests/zns/
G03_physical_writes_write_reset_write_is_physical). Each cycle's writes
are still a contiguous run completed before that cycle's own reset,
consistent with the physical-quiescence barrier's ordering guarantee (a
reset is only ever processed once its cycle's writes have fully
drained).

ZNS_Reset_When_Full and ZNS_Use_Zone_Append are NOT used for the ZNS
write/reset pattern: confirmed directly from source (grep across src/) that
both are parsed from the workload XML but never read anywhere else in the
codebase -- a separate, smaller discovered defect, documented in README.md.
"""
import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent
BASE_CFG = (REPO / "tests/storage/fixtures/gc_pressure.ssdconfig.xml").read_text()
BASE_WL = (REPO / "tests/storage/fixtures/gc_pressure.workload.xml").read_text()

# Geometry (shared by all three configs): 2 channels x 1 chip x 2 dies x 4
# planes x 64 blocks/plane x 64 pages/block, Page_Capacity=16384 (32
# sectors/page) -> one zone = one block per plane across the 16-plane
# stripe x 64 pages/block x 32 sectors/page = 32,768 sectors = 16 MiB.
ZONE_CAPACITY_SECTORS = 32768


def make_conventional_fdp_cfg() -> str:
    # Unmodified: NVMeFDPEnabled stays true (the fixture's own default).
    return BASE_CFG


def make_conventional_nonfdp_cfg() -> str:
    return re.sub(
        r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>",
        "<NVMeFDPEnabled>false</NVMeFDPEnabled>",
        BASE_CFG,
    )


def make_conventional_wl() -> str:
    return BASE_WL


def make_zns_cfg() -> str:
    cfg = BASE_CFG
    cfg = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>", "<NVMeFDPEnabled>false</NVMeFDPEnabled>", cfg)
    zns_block = (
        "\t\t\t<BlockManagementMode>ZNS</BlockManagementMode>\n"
        "\t\t\t<ZNS_Stripe_Channels>2</ZNS_Stripe_Channels>\n"
        "\t\t\t<ZNS_Stripe_Chips>1</ZNS_Stripe_Chips>\n"
        "\t\t\t<ZNS_Stripe_Dies>2</ZNS_Stripe_Dies>\n"
        "\t\t\t<ZNS_Stripe_Planes>4</ZNS_Stripe_Planes>\n"
        "\t\t\t<ZNS_Blocks_Per_Zone>1</ZNS_Blocks_Per_Zone>\n"
        "\t\t\t<ZNS_Max_Open_Resources>14</ZNS_Max_Open_Resources>\n"
        "\t\t\t<ZNS_Max_Active_Resources>14</ZNS_Max_Active_Resources>\n"
        "\t\t\t<ZNS_Zone_Append_Size_Limit_KB>128</ZNS_Zone_Append_Size_Limit_KB>\n"
    )
    cfg = cfg.replace(
        "<Enabled_Preconditioning>false</Enabled_Preconditioning>\n",
        "<Enabled_Preconditioning>false</Enabled_Preconditioning>\n" + zns_block,
        1,
    )
    return cfg


def make_zns_wl(*, total_sectors: int) -> str:
    """Repeated fill/reset/refill cycles of a SINGLE zone (zone 0), whose
    cumulative WRITE sectors equal total_sectors exactly -- matching the
    conventional runs' own total logical sector volume, but via genuine
    reuse of one zone rather than a one-shot fill of several different
    zones. Each cycle writes LBA 0 of zone 0 (the zone's write pointer is
    always 0 immediately after a reset) up to the zone's own full capacity,
    then resets it, except the final cycle, which writes only the
    remainder and is left open (not reset), matching this release's own
    "last zone stays IMP_OPEN, not FULL" convention."""
    full_fills, remainder = divmod(total_sectors, ZONE_CAPACITY_SECTORS)
    ops = []
    for _ in range(full_fills):
        ops.append(f"\t\t\t\t<Op><Op_Kind>WRITE</Op_Kind><LBA>0</LBA><Sectors>{ZONE_CAPACITY_SECTORS}</Sectors></Op>")
        ops.append("\t\t\t\t<Op><Op_Kind>ZONE_MGMT_SEND</Op_Kind><Action>RESET</Action><Zone_Slba>0</Zone_Slba></Op>")
    if remainder:
        ops.append(f"\t\t\t\t<Op><Op_Kind>WRITE</Op_Kind><LBA>0</LBA><Sectors>{remainder}</Sectors></Op>")
    else:
        # Exact multiple of the zone size: drop the trailing reset so the
        # script ends on a completed WRITE, consistent with the partial case.
        ops.pop()
    active_zones = 1
    script = "\n".join(ops)
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
\t<IO_Scenario>
\t\t<IO_Flow_Parameter_Set_ZNS_Synthetic>
\t\t\t<Priority_Class>HIGH</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>0,1</Channel_IDs>
\t\t\t\t<Chip_IDs>0</Chip_IDs>
\t\t\t\t<Die_IDs>0,1</Die_IDs>
\t\t\t\t<Plane_IDs>0,1,2,3</Plane_IDs>
\t\t\t\t<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>
\t\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t\t<Host_Completion_Check_Delay>0</Host_Completion_Check_Delay>
\t\t\t\t<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
\t\t\t</Stream_Details>
\t\t\t<Working_Set_Percentage>100</Working_Set_Percentage>
\t\t\t<Read_Percentage>0</Read_Percentage>
\t\t\t<Address_Alignment_Unit>8</Address_Alignment_Unit>
\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t<Average_Request_Size>8</Average_Request_Size>
\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t<Seed>1</Seed>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Average_No_of_Reqs_in_Queue>1</Average_No_of_Reqs_in_Queue>
\t\t\t<Intensity>1000</Intensity>
\t\t\t<Stop_Time>0</Stop_Time>
\t\t\t<Total_Requests_To_Generate>0</Total_Requests_To_Generate>
\t\t\t<ZNS_Active_Zones>{active_zones}</ZNS_Active_Zones>
\t\t\t<ZNS_Use_Zone_Append>false</ZNS_Use_Zone_Append>
\t\t\t<ZNS_Reset_When_Full>true</ZNS_Reset_When_Full>
\t\t\t<ZNS_Starting_Zone_Id>0</ZNS_Starting_Zone_Id>
\t\t\t<Zone_Mgmt_Script_Physical_Writes>true</Zone_Mgmt_Script_Physical_Writes>
\t\t\t<Zone_Mgmt_Script>
{script}
\t\t\t</Zone_Mgmt_Script>
\t\t</IO_Flow_Parameter_Set_ZNS_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


if __name__ == "__main__":
    # Conventional run's own logical write volume: Write_Request_Count (14,985,
    # confirmed from a run of the unmodified fixture) x Average_Request_Size
    # (8 sectors) = 119,880 sectors. Hardcoded here (not re-derived at
    # generation time) because it is this fixture's own fixed, already-verified
    # value -- see README.md's reproducibility section for the run that confirmed it.
    # run_experiment.sh does NOT trust this value for its own reported results;
    # it re-derives logical sectors written from each run's own workload.xml
    # and verifies the run actually serviced that many requests before
    # reporting anything.
    MATCHED_SECTORS = 14985 * 8

    (HERE / "ssdconfig_conventional.xml").write_text(make_conventional_fdp_cfg())
    (HERE / "ssdconfig_conventional_nonfdp.xml").write_text(make_conventional_nonfdp_cfg())
    (HERE / "workload_conventional.xml").write_text(make_conventional_wl())
    (HERE / "ssdconfig_zns.xml").write_text(make_zns_cfg())
    (HERE / "workload_zns.xml").write_text(make_zns_wl(total_sectors=MATCHED_SECTORS))
    print(f"wrote configs (matched logical write volume = {MATCHED_SECTORS} sectors)")
