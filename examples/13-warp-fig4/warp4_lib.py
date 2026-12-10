#!/usr/bin/env python3
"""Config/workload builder and result-parsing helpers shared by Example 13's
two WARP Figure 4(b-d)-inspired studies (two-producer physical-placement
comparisons).

Both studies use two producers -- SEQ (sequential) and RND
(uniform-random) -- inside ONE IOFlowMultiProducerSynthetic flow (one
physical MQSim stream), with DISJOINT, non-overlapping LBA ranges (unlike
Figure 5's SEQ/INV pair, which deliberately overlap for its own
invalidation-based design). They differ in which variable is swept and
which is held fixed; see README.md for why both exist and what each one
answers:

- The WRITE-MIX study (seq_quota/workload_xml, consumed by
  run_matrix_writemix.py) holds each producer's logical region FIXED at
  REGION_FRACTION (20% of the device each) and sweeps prop_seq, each
  producer's share of host-written REQUESTS/bytes.
- The CAPACITY-PROPORTION study (capacity_region_pages/
  workload_xml_capacity, consumed by run_matrix_capacity.py) sweeps
  capacity_split_seq, each producer's share of a fixed combined LOGICAL
  footprint, while holding the host-written-byte split at a constant,
  controlled 50:50 (capacity_write_quota) -- this is the independent
  variable the paper's own Figure 4(b-d) caption names ("capacity
  proportion"), which the write-mix study does not actually sweep.
"""
import re
from pathlib import Path

PAGE_SECTORS = 32          # 32 * 512B sectors = 16384B page, matching Page_Capacity below
PAGES_PER_BLOCK = 8
BLOCKS = 128                # 128 * 8 = 1024 total pages in the single simulated plane
REGION_FRACTION = 0.2       # each producer's own fixed logical footprint, as a fraction of
                            # total device pages -- leaves 60% of the device's logical
                            # address space untouched by either producer, the calibrated
                            # headroom GC needs to avoid the zero-slack pathology
                            # documented in README.md's own "Calibration" section.

SSDCONFIG_TEMPLATE = (Path(__file__).parent / "ssdconfig_template.xml").read_text()


def total_pages(blocks=BLOCKS):
    return blocks * PAGES_PER_BLOCK


def region_pages(blocks=BLOCKS, frac=REGION_FRACTION):
    return int(frac * total_pages(blocks))


def seq_quota(total_requests, prop_seq):
    """prop_seq is SEQ's share of total REQUESTS (== host write volume,
    since every request is exactly one page): the study's own operational
    definition of "capacity proportion" -- see this module's docstring."""
    return round(total_requests * prop_seq)


def _producer_xml(pid, quota, seed_a, seed_b, handle, dist, region_start, region_len):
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
\t\t\t\t<Phase>0</Phase>
\t\t\t</Producer>
"""


def _wrap_workload_xml(producers_xml):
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
{producers_xml}\t\t</IO_Flow_Parameter_Set_MultiProducer_Synthetic>
\t</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def workload_xml(total_requests, prop_seq, placement, seed_pair, blocks=BLOCKS, frac=REGION_FRACTION):
    """placement: (seq_handle, rnd_handle) -- an int RUH (0-9) or the string
    "NONE" for an unhinted write (resolved internally to the device's
    default RUH). seed_pair: (seq_address_seed, seq_size_seed,
    rnd_address_seed, rnd_size_seed), all four explicit."""
    rp = region_pages(blocks, frac)
    region_sectors = rp * PAGE_SECTORS
    sq = seq_quota(total_requests, prop_seq)
    rq = total_requests - sq
    assert sq > 0 and rq > 0, f"degenerate quota at prop_seq={prop_seq}, total={total_requests}: seq={sq} rnd={rq}"
    seq_h, rnd_h = placement
    sa, sb, ra, rb = seed_pair
    producers = _producer_xml("SEQ", sq, sa, sb, seq_h, "STREAMING", 0, region_sectors)
    producers += _producer_xml("RND", rq, ra, rb, rnd_h, "RANDOM_UNIFORM", region_sectors, region_sectors)
    return _wrap_workload_xml(producers)


# ---------------------------------------------------------------------------
# Capacity-proportion study (P2-R3.3b).
#
# The write-mix functions above sweep HOST-WRITE-VOLUME share (prop_seq) at
# a FIXED, equal 20%/20% logical footprint for both producers. The
# functions below instead sweep each producer's LOGICAL-CAPACITY share --
# the independent variable the paper's own Figure 4(b-d) caption actually
# names ("capacity proportion") -- while holding host-write-volume at a
# constant, controlled 50:50 split. The two sweeps are deliberately
# independent experiments with independent parameter names.

COMBINED_FOOTPRINT_PAGES = 2 * region_pages()  # 408 pages: the SAME combined
    # footprint the write-mix study already validated (its own two 204-page
    # regions, summed) -- reused exactly, not re-derived from a fraction of
    # total_pages(), so it matches that already-qualified total precisely
    # rather than approximately (0.4 * 1024 rounds to 409, not 408).


def capacity_region_pages(capacity_split_seq, combined_pages=COMBINED_FOOTPRINT_PAGES):
    """capacity_split_seq is SEQ's share of the fixed COMBINED_FOOTPRINT_PAGES
    footprint -- this study's own operational definition of "capacity
    proportion". Returns (seq_pages, rnd_pages); at capacity_split_seq=0.5
    this reduces to the write-mix study's own fixed 204/204 split exactly,
    since both studies share the same combined footprint."""
    seq_pages = round(combined_pages * capacity_split_seq)
    return seq_pages, combined_pages - seq_pages


def capacity_write_quota(total_requests):
    """Constant 50:50 host-written-byte split between SEQ and RND, held
    fixed across all three capacity-proportion configurations -- this
    study's own controlled design choice (see README.md), independent of
    capacity_split_seq, and NOT a property the paper documents."""
    sq = total_requests // 2
    return sq, total_requests - sq


def workload_xml_capacity(total_requests, capacity_split_seq, placement, seed_pair, blocks=BLOCKS):
    """Same producer/placement/seed structure as workload_xml() above, but
    the two producers' LOGICAL REGIONS are sized by capacity_split_seq
    (not fixed), while their REQUEST QUOTAS are held at a constant 50:50
    split (not swept) via capacity_write_quota()."""
    seq_pages, rnd_pages = capacity_region_pages(capacity_split_seq)
    assert seq_pages > 0 and rnd_pages > 0, (
        f"degenerate capacity split at capacity_split_seq={capacity_split_seq}: "
        f"seq_pages={seq_pages} rnd_pages={rnd_pages}")
    seq_region_sectors = seq_pages * PAGE_SECTORS
    rnd_region_sectors = rnd_pages * PAGE_SECTORS
    sq, rq = capacity_write_quota(total_requests)
    assert sq > 0 and rq > 0, f"degenerate write quota at total_requests={total_requests}"
    seq_h, rnd_h = placement
    sa, sb, ra, rb = seed_pair
    producers = _producer_xml("SEQ", sq, sa, sb, seq_h, "STREAMING", 0, seq_region_sectors)
    producers += _producer_xml("RND", rq, ra, rb, rnd_h, "RANDOM_UNIFORM",
                                seq_region_sectors, rnd_region_sectors)
    return _wrap_workload_xml(producers)


def ssdconfig_xml(blocks=BLOCKS):
    return SSDCONFIG_TEMPLATE.format(blocks=blocks)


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
