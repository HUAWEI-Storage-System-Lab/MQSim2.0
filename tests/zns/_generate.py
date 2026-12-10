#!/usr/bin/env python3
"""One-shot generator for ZNS test scaffolding.

Run this once (or whenever the test spec below is edited) to materialize:
  tests/zns/<test_id>/{ssdconfig.xml, workload.xml, expected.json, description.md}

Usage:
  python tests/zns/_generate.py

The generator reads ./common/base_ssdconfig.xml and applies a per-test override
map to produce each test's ssdconfig.xml. Workload XML and expected.json are
constructed inline from the spec dictionaries.

This script is intentionally simple: no Jinja, no XML manipulation libraries
beyond ElementTree. Each test spec is a (small) dict and the script renders it.
"""
from __future__ import annotations

import json
import re
import sys
import xml.etree.ElementTree as ET
from copy import deepcopy
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
BASE_CONFIG_PATH = TESTS_DIR / "common" / "base_ssdconfig.xml"


# ---------------------------------------------------------------------------
# Workload XML construction
# ---------------------------------------------------------------------------

XML_HEADER = '<?xml version="1.0" encoding="us-ascii"?>\n'


def render_workload_zns_synth(
    *,
    priority: str = "HIGH",
    channel_ids: str = "0,1",
    chip_ids: str = "0",
    die_ids: str = "0",
    plane_ids: str = "0,1",
    initial_occupancy: int = 0,
    working_set_pct: int = 100,
    read_pct: int = 0,
    avg_req_size_sectors: int = 8,
    seed: int = 1,
    avg_qd: int = 1,
    intensity: int = 1000,
    stop_time: int = 0,
    total_requests: int = 1,
    zns_active_zones: int = 1,
    zns_use_zone_append: bool = False,
    zns_reset_when_full: bool = True,
    zns_starting_zone_id: int = 0,
    zone_mgmt_script: list[dict] | None = None,
    enabled_logging: bool = False,
) -> str:
    """Render a ZNS-mode IOFlow synthetic XML block.

    The element name (IO_Flow_Parameter_Set_ZNS_Synthetic) is what the
    implementation must register in main.cpp's read_workload_definitions. If
    the user wants an explicit zone-management script (sequence of OPEN /
    CLOSE / FINISH / RESET / APPEND with known LBAs) they pass zone_mgmt_script.
    """
    script_xml = ""
    if zone_mgmt_script:
        script_xml = "\n\t\t\t<Zone_Mgmt_Script>"
        for op in zone_mgmt_script:
            inner = "".join(
                f"<{k}>{v}</{k}>" for k, v in op.items()
            )
            script_xml += f"\n\t\t\t\t<Op>{inner}</Op>"
        script_xml += "\n\t\t\t</Zone_Mgmt_Script>"

    return f"""\t\t<IO_Flow_Parameter_Set_ZNS_Synthetic>
\t\t\t<Priority_Class>{priority}</Priority_Class>
\t\t\t<Stream_Details>
\t\t\t\t<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
\t\t\t\t<Channel_IDs>{channel_ids}</Channel_IDs>
\t\t\t\t<Chip_IDs>{chip_ids}</Chip_IDs>
\t\t\t\t<Die_IDs>{die_ids}</Die_IDs>
\t\t\t\t<Plane_IDs>{plane_ids}</Plane_IDs>
\t\t\t\t<Initial_Occupancy_Percentage>{initial_occupancy}</Initial_Occupancy_Percentage>
\t\t\t\t<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
\t\t\t\t<Host_Completion_Check_Delay>0</Host_Completion_Check_Delay>
\t\t\t\t<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
\t\t\t</Stream_Details>
\t\t\t<Working_Set_Percentage>{working_set_pct}</Working_Set_Percentage>
\t\t\t<Read_Percentage>{read_pct}</Read_Percentage>
\t\t\t<Address_Alignment_Unit>8</Address_Alignment_Unit>
\t\t\t<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
\t\t\t<Request_Size_Distribution>FIXED</Request_Size_Distribution>
\t\t\t<Average_Request_Size>{avg_req_size_sectors}</Average_Request_Size>
\t\t\t<Variance_Request_Size>0</Variance_Request_Size>
\t\t\t<Seed>{seed}</Seed>
\t\t\t<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
\t\t\t<Average_No_of_Reqs_in_Queue>{avg_qd}</Average_No_of_Reqs_in_Queue>
\t\t\t<Intensity>{intensity}</Intensity>
\t\t\t<Stop_Time>{stop_time}</Stop_Time>
\t\t\t<Total_Requests_To_Generate>{total_requests}</Total_Requests_To_Generate>
\t\t\t<ZNS_Active_Zones>{zns_active_zones}</ZNS_Active_Zones>
\t\t\t<ZNS_Use_Zone_Append>{'true' if zns_use_zone_append else 'false'}</ZNS_Use_Zone_Append>
\t\t\t<ZNS_Reset_When_Full>{'true' if zns_reset_when_full else 'false'}</ZNS_Reset_When_Full>
\t\t\t<ZNS_Starting_Zone_Id>{zns_starting_zone_id}</ZNS_Starting_Zone_Id>{script_xml}
\t\t</IO_Flow_Parameter_Set_ZNS_Synthetic>"""


def render_workload_xml(flows_xml: list[str]) -> str:
    parts = [XML_HEADER, '<MQSim_IO_Scenarios>\n\t<IO_Scenario>\n']
    parts.extend(flows_xml)
    parts.append("\n\t</IO_Scenario>\n</MQSim_IO_Scenarios>\n")
    return "".join(parts)


# ---------------------------------------------------------------------------
# SSD config rendering with overrides
# ---------------------------------------------------------------------------

def apply_overrides_to_base_config(overrides: dict[str, str]) -> str:
    """Read base_ssdconfig.xml and replace specified text-content children.

    The matcher is a simple regex on element name; only direct text-content
    elements are supported (no attribute-only edits, no element insertion).
    For inserting new elements not in the base, use the `extra_xml` mechanism
    inside the spec by appending to ssdconfig text after rendering.
    """
    text = BASE_CONFIG_PATH.read_text(encoding="utf-8")
    for tag, new_value in overrides.items():
        pattern = re.compile(rf"(<{re.escape(tag)}>)[^<]*(</{re.escape(tag)}>)")
        if not pattern.search(text):
            raise KeyError(f"Override tag <{tag}> not present in base_ssdconfig.xml")
        text = pattern.sub(rf"\g<1>{new_value}\g<2>", text)
    return text


# ---------------------------------------------------------------------------
# Test specifications
# ---------------------------------------------------------------------------

# Default flow used by most tests: writes ONE page (8 sectors) at LBA 0 of zone 0,
# no append, no auto-reset. Override per-test as needed.
DEFAULT_FLOW = dict(
    total_requests=1,
    avg_req_size_sectors=8,
    zns_active_zones=1,
    zns_starting_zone_id=0,
    read_pct=0,
)


TESTS: list[dict] = [
    # -----------------------------------------------------------------
    # Category A: Bootstrap & configuration
    # -----------------------------------------------------------------
    {
        "id": "A01_boot_minimal_zns",
        "phase": 1,
        "description": (
            "Boot the simulator in ZNS mode with **zero** I/O requests. Verifies that "
            "config parsing accepts <BlockManagementMode>ZNS</BlockManagementMode> and "
            "the ZNS subsystem reports its computed geometry in the output XML."
        ),
        "config_overrides": {},
        "flows": [dict(DEFAULT_FLOW, total_requests=0)],
        "expected": {
            "phase": 1,
            "should_simulator_succeed": True,
            "stdout_contains": ["ZNS"],
            "output_xml_path_exists": [
                "MQSim_Results/SSDDevice/SSDDevice.ZNS",
            ],
            "output_xml_attr_equals": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zones", "16"],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Zone_Capacity_Sectors", "2048"],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Zone_Size_Sectors", "2048"],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Open_Resources", "14"],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Active_Resources", "14"],
            ],
        },
    },
    {
        "id": "A02_mode_exclusivity_fdp_zns",
        "phase": 1,
        "description": (
            "Misconfigure the device with both ZNS *and* FDP enabled. Validation must "
            "reject this and abort before any simulation starts."
        ),
        "config_overrides": {"NVMeFDPEnabled": "true"},
        "flows": [dict(DEFAULT_FLOW, total_requests=0)],
        "expected": {
            "phase": 1,
            "should_simulator_succeed": False,
            "stdout_contains": ["mutually exclusive"],
        },
    },
    {
        "id": "A03_invalid_stripe_geometry",
        "phase": 1,
        "description": (
            "Set ZNS_Stripe_Channels to a value larger than Flash_Channel_Count. "
            "Validation must reject."
        ),
        "config_overrides": {"ZNS_Stripe_Channels": "3"},
        "flows": [dict(DEFAULT_FLOW, total_requests=0)],
        "expected": {
            "phase": 1,
            "should_simulator_succeed": False,
            "stdout_contains": ["ZNS_Stripe_Channels"],
        },
    },
    {
        "id": "A04_zone_size_derivation",
        "phase": 1,
        "description": (
            "Use a single-channel/single-plane stripe to derive a smaller zone "
            "capacity. Verify zone size and capacity are reported as computed."
        ),
        "config_overrides": {
            "ZNS_Stripe_Channels": "1",
            "ZNS_Stripe_Planes": "1",
        },
        "flows": [dict(DEFAULT_FLOW, total_requests=0, channel_ids="0", plane_ids="0")],
        "expected": {
            "phase": 1,
            "should_simulator_succeed": True,
            "output_xml_attr_equals": [
                # 1 ch * 1 chip * 1 die * 1 plane * 1 block * 64 pages * 8 sectors/page = 512 sectors
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Zone_Capacity_Sectors", "512"],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Zone_Size_Sectors", "512"],
                # 64 total blocks / 1 block per zone = 64 zones
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zones", "64"],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category B: Single-zone basic operations
    # -----------------------------------------------------------------
    {
        "id": "B01_single_sequential_write",
        "phase": 2,
        "description": (
            "Issue exactly one page-sized write to LBA 0 of zone 0. Zone 0 transitions "
            "EMPTY -> IMP_OPEN, write pointer advances by 8 sectors. No GC, no errors."
        ),
        "config_overrides": {},
        "flows": [dict(DEFAULT_FLOW)],
        "expected": {
            "phase": 2,
            "should_simulator_succeed": True,
            "output_xml_path_exists": [
                "MQSim_Results/SSDDevice/SSDDevice.ZNS",
            ],
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "IMP_OPEN", 1],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Concurrent_Open_Zones_Observed", 1],
            ],
            "output_xml_attr_at_most": [
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Total_GC_Executions", 0],
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_GC_Flash_Program_Transaction", 0],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Sequential_Write_Violations", 0],
            ],
        },
    },
    {
        "id": "B02_fill_one_zone",
        "phase": 3,
        "description": (
            "Write a full zone (2048 sectors) sequentially. Zone transitions to FULL. "
            "Total user programs == pages per zone (256). No GC, no mapping writes."
        ),
        "config_overrides": {},
        "flows": [dict(DEFAULT_FLOW, total_requests=256, avg_req_size_sectors=8)],
        "expected": {
            "phase": 3,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "FULL", 1],
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_UserIO_Flash_Program_Transaction", 256],
            ],
            "output_xml_attr_at_most": [
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_GC_Flash_Program_Transaction", 0],
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_Mapping_Flash_Program_Transaction", 0],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Sequential_Write_Violations", 0],
            ],
        },
    },
    {
        "id": "B03_out_of_order_write_error",
        "phase": 4,
        "description": (
            "Submit two writes: LBA 0 (OK) then LBA 16 (which skips LBA 8). The second "
            "must complete with NVMe status ZONE_INVALID_WRITE. The Sequential_Write_Violations "
            "counter must increment."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "WRITE", "LBA": 0, "Sectors": 8},
                     {"Op_Kind": "WRITE", "LBA": 16, "Sectors": 8},
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Sequential_Write_Violations", 1],
            ],
        },
    },
    {
        "id": "B04_write_past_zone_capacity",
        "phase": 4,
        "description": (
            "Write to an LBA in the unmapped power-of-2 tail of a zone. Must error. "
            "Only meaningful if zone_capacity < zone_size; with the default test config "
            "they are equal, so this test uses the A04 narrowed stripe (1 ch x 1 plane "
            "x 1 block x 64 pages x 8 sectors = 512 cap) and a hypothetical zone size "
            "of 512 (which == capacity), so this test is reserved for the future."
        ),
        "config_overrides": {
            # Reserve: force a stripe geometry whose capacity isn't a pow2 so that
            # zone_size > zone_capacity. With our small flash and 8 sectors/page,
            # 1 block * 1 plane * 64 pages * 8 = 512 sectors which IS pow2, so the
            # implementation must construct a synthetic non-pow2 case. We mark this
            # test as 'expected to fail' until such a config is feasible.
            "ZNS_Stripe_Channels": "1",
            "ZNS_Stripe_Planes": "1",
        },
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0, channel_ids="0", plane_ids="0",
                 zone_mgmt_script=[
                     {"Op_Kind": "WRITE", "LBA": 600, "Sectors": 8},  # past 512-sector cap
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Zone_Boundary_Violations", 1],
            ],
        },
    },
    {
        "id": "B05_zone_reset_then_rewrite",
        "phase": 4,
        "description": (
            "Fill zone 0, send Zone Reset for zone 0, then write LBA 0 of zone 0 again. "
            "Reset CQE returns instantly. Subsequent write succeeds. Erase count of "
            "backing blocks >= 1."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=(
                     [{"Op_Kind": "WRITE", "LBA": lba, "Sectors": 8} for lba in range(0, 2048, 8)]
                     + [{"Op_Kind": "ZONE_MGMT_SEND", "Action": "RESET", "Zone_Slba": 0}]
                     + [{"Op_Kind": "WRITE", "LBA": 0, "Sectors": 8}]
                 )),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zone_Resets", 1],
            ],
            "output_xml_attr_at_most": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Sequential_Write_Violations", 0],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category C: Zone management commands
    # -----------------------------------------------------------------
    {
        "id": "C01_explicit_open",
        "phase": 4,
        "description": (
            "Send Zone Mgmt Send OPEN on zone 0 (state EMPTY). Zone state -> EXP_OPEN. "
            "Max_Concurrent_Open_Zones_Observed >= 1."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "ZONE_MGMT_SEND", "Action": "OPEN", "Zone_Slba": 0},
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "EXP_OPEN", 1],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Concurrent_Open_Zones_Observed", 1],
            ],
        },
    },
    {
        "id": "C02_close_implicitly_open",
        "phase": 4,
        "description": (
            "Write one page in zone 0 (IMP_OPEN), then send Zone Mgmt Send CLOSE. "
            "Zone state -> CLOSED. Max_Concurrent_Active_Zones_Observed >= 1."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "WRITE", "LBA": 0, "Sectors": 8},
                     {"Op_Kind": "ZONE_MGMT_SEND", "Action": "CLOSE", "Zone_Slba": 0},
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "CLOSED", 1],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Concurrent_Active_Zones_Observed", 1],
            ],
        },
    },
    {
        "id": "C03_finish_partial_zone",
        "phase": 4,
        "description": (
            "Write one page in zone 0, send Zone Mgmt Send FINISH. Zone state -> FULL, "
            "WP = zone_capacity. A subsequent write in zone 0 must fail."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "WRITE", "LBA": 0, "Sectors": 8},
                     {"Op_Kind": "ZONE_MGMT_SEND", "Action": "FINISH", "Zone_Slba": 0},
                     {"Op_Kind": "WRITE", "LBA": 0, "Sectors": 8},
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "FULL", 1],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Sequential_Write_Violations", 1],
            ],
        },
    },
    {
        "id": "C04_reset_empty_zone",
        "phase": 2,
        "description": (
            "Send Zone Mgmt Send RESET on an already-EMPTY zone. Must succeed with no "
            "erases issued."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "ZONE_MGMT_SEND", "Action": "RESET", "Zone_Slba": 0},
                 ]),
        ],
        "expected": {
            "phase": 2,
            "should_simulator_succeed": True,
            "output_xml_attr_at_most": [
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_Flash_Erase_CMD", 0],
            ],
        },
    },
    {
        "id": "C05_report_zones",
        "phase": 4,
        "description": (
            "Send Zone Mgmt Receive REPORT_ZONES with zone count = all. Verify the "
            "command is processed and the reported descriptor list contains all 16 "
            "zones (validated via stats counter)."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "ZONE_MGMT_RECV", "Action": "REPORT_ZONES", "Zone_Slba": 0},
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Report_Zones_Commands", 1],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category D: Zone Append
    # -----------------------------------------------------------------
    {
        "id": "D01_single_zone_append",
        "phase": 4,
        "description": (
            "Issue one Zone Append (8 sectors) on zone 0. The completion entry must "
            "carry the assigned LBA = 0. WP advances to 8."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "ZONE_APPEND", "Zone_Slba": 0, "Sectors": 8},
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zone_Appends", 1],
            ],
        },
    },
    {
        "id": "D02_concurrent_zone_appends",
        "phase": 4,
        "description": (
            "Issue 16 zone appends (8 sectors each) on zone 0 with a queue depth of 16. "
            "All must complete with disjoint contiguous LBAs covering 0..127. WP at "
            "completion = 128 sectors."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0, avg_qd=16,
                 zone_mgmt_script=[
                     {"Op_Kind": "ZONE_APPEND", "Zone_Slba": 0, "Sectors": 8}
                     for _ in range(16)
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zone_Appends", 16],
            ],
            "output_xml_attr_at_most": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Sequential_Write_Violations", 0],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "ZASL_Violations", 0],
            ],
        },
    },
    {
        "id": "D03_zasl_violation",
        "phase": 4,
        "description": (
            "Issue a Zone Append larger than ZASL. With ZASL = 128 KB = 256 sectors, "
            "submit a 257-sector append. Must error and increment ZASL_Violations."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "ZONE_APPEND", "Zone_Slba": 0, "Sectors": 257},
                 ]),
        ],
        "expected": {
            "phase": 4,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "ZASL_Violations", 1],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category E: Resource limits
    # -----------------------------------------------------------------
    {
        "id": "E01_mor_lru_implicit_close",
        "phase": 7,
        "description": (
            "Lower MOR to 2. Implicitly open three zones in order (each by writing one "
            "page). The first opened zone must transition IMP_OPEN -> CLOSED via the "
            "implicit-close mechanism. Total_Implicit_Closes >= 1."
        ),
        "config_overrides": {
            "ZNS_Max_Open_Resources": "2",
            "ZNS_Max_Active_Resources": "10",
        },
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "WRITE", "LBA": 0, "Sectors": 8},     # zone 0
                     {"Op_Kind": "WRITE", "LBA": 2048, "Sectors": 8},  # zone 1
                     {"Op_Kind": "WRITE", "LBA": 4096, "Sectors": 8},  # zone 2
                 ]),
        ],
        "expected": {
            "phase": 7,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Implicit_Closes", 1],
            ],
        },
    },
    {
        "id": "E02_mar_exceeded_error",
        "phase": 7,
        "description": (
            "Lower MOR and MAR to 2. Implicitly open zones 0 and 1, then close them "
            "(still active state), then attempt to open zone 2. Open must fail; "
            "MAR_Violations >= 1."
        ),
        "config_overrides": {
            "ZNS_Max_Open_Resources": "2",
            "ZNS_Max_Active_Resources": "2",
        },
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=[
                     {"Op_Kind": "WRITE", "LBA": 0, "Sectors": 8},
                     {"Op_Kind": "WRITE", "LBA": 2048, "Sectors": 8},
                     {"Op_Kind": "ZONE_MGMT_SEND", "Action": "CLOSE", "Zone_Slba": 0},
                     {"Op_Kind": "ZONE_MGMT_SEND", "Action": "CLOSE", "Zone_Slba": 2048},
                     {"Op_Kind": "ZONE_MGMT_SEND", "Action": "OPEN", "Zone_Slba": 4096},
                 ]),
        ],
        "expected": {
            "phase": 7,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "MAR_Violations", 1],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category F: Reads
    # -----------------------------------------------------------------
    {
        "id": "F01_read_written_lba",
        "phase": 8,
        "description": (
            "Write 16 pages (128 sectors) sequentially in zone 0, then read the same "
            "range. Reads issue real flash transactions (Issued_UserIO_Flash_Read_Transaction "
            ">= 16)."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=(
                     [{"Op_Kind": "WRITE", "LBA": lba, "Sectors": 8} for lba in range(0, 128, 8)]
                     + [{"Op_Kind": "READ", "LBA": lba, "Sectors": 8} for lba in range(0, 128, 8)]
                 )),
        ],
        "expected": {
            "phase": 8,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_UserIO_Flash_Read_Transaction", 16],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category G: GC and wear-leveling
    # -----------------------------------------------------------------
    {
        "id": "G01_waf_one",
        "phase": 5,
        "description": (
            "Fill 8 zones to capacity (50% of the device). No resets, no overwrites. "
            "Verify the GC subsystem is fully bypassed: zero GC writes, zero erases, "
            "WAF = 1.0."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=2048, zns_active_zones=8,
                 zns_reset_when_full=False),
        ],
        "expected": {
            "phase": 5,
            "should_simulator_succeed": True,
            "output_xml_attr_at_most": [
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Total_GC_Executions", 0],
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_GC_Flash_Program_Transaction", 0],
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_Flash_Erase_CMD", 0],
                ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Issued_Mapping_Flash_Program_Transaction", 0],
            ],
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Write_Amplification_Factor_Times_1000", 999],
            ],
        },
    },
    {
        "id": "G02_wear_leveling_at_reset",
        "phase": 5,
        "description": (
            "Reset-and-rewrite a single 'logical zone slot' many times. Because we "
            "implement coldest-block-first allocation at zone open, the spread of "
            "erase counts across all backing erase blocks must stay small (<=1 "
            "difference) after the burn-in."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=0,
                 zone_mgmt_script=(
                     # 16 cycles of "fill zone 0 then reset"
                     sum(
                         [
                             [{"Op_Kind": "WRITE", "LBA": lba, "Sectors": 8}
                              for lba in range(0, 2048, 8)]
                             + [{"Op_Kind": "ZONE_MGMT_SEND", "Action": "RESET", "Zone_Slba": 0}]
                             for _ in range(16)
                         ],
                         [],
                     )
                 )),
        ],
        "expected": {
            "phase": 5,
            "should_simulator_succeed": True,
            "output_xml_attr_at_most": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Erase_Count_Difference_Across_Blocks", 1],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category H: Multi-flow
    # -----------------------------------------------------------------
    {
        "id": "H01_multi_flow_disjoint_subsets",
        "phase": 7,
        "description": (
            "Two ZNS flows; flow 0 confined to channel 0, flow 1 confined to channel 1. "
            "Each fills its zones. Verify there is zero cross-flow zone access "
            "(Flow_Zone_Crosstalk == 0)."
        ),
        "config_overrides": {},
        "flows": [
            dict(DEFAULT_FLOW, total_requests=512, zns_active_zones=4,
                 channel_ids="0", zns_starting_zone_id=0),
            dict(DEFAULT_FLOW, total_requests=512, zns_active_zones=4,
                 channel_ids="1", zns_starting_zone_id=4),
        ],
        "expected": {
            "phase": 7,
            "should_simulator_succeed": True,
            "output_xml_attr_equals": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Flow_Zone_Crosstalk", "0"],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category I: Stats schema
    # -----------------------------------------------------------------
    {
        "id": "I01_stats_schema_present",
        "phase": 9,
        "description": (
            "Run the same workload as B02 (fill one zone) and assert that every "
            "documented ZNS stats attribute is present in the report. Acts as a "
            "schema regression guard."
        ),
        "config_overrides": {},
        "flows": [dict(DEFAULT_FLOW, total_requests=256)],
        "expected": {
            "phase": 9,
            "should_simulator_succeed": True,
            "output_xml_path_exists": [
                "MQSim_Results/SSDDevice/SSDDevice.ZNS",
                "MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram",
            ],
            "output_xml_attr_equals": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zones", "16"],
            ],
            # Schema: every documented attribute must be present (numeric or string).
            # Encoded as "at_most a huge number" which fails only if the attribute
            # is missing (parse_number returns None).
            "output_xml_attr_at_most": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zone_Resets", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Implicit_Closes", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zone_Appends", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Report_Zones_Commands", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Sequential_Write_Violations", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "ZASL_Violations", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "MAR_Violations", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Zone_Boundary_Violations", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Concurrent_Open_Zones_Observed", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Concurrent_Active_Zones_Observed", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Write_Amplification_Factor_Times_1000", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Erase_Count_Difference_Across_Blocks", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "EMPTY", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "IMP_OPEN", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "EXP_OPEN", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "CLOSED", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "FULL", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "READ_ONLY", 1e12],
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "OFFLINE", 1e12],
            ],
        },
    },
    # -----------------------------------------------------------------
    # Category J: SplitFTL ZNS parity
    # -----------------------------------------------------------------
    {
        "id": "J01_splitftl_fill_zone",
        "phase": 11,
        "description": (
            "Same workload as B02 (fill one zone) but routed through SplitFTL. "
            "Verifies that the ZNS plumbing exists in DPUHostInterface, HostFTLSimple, "
            "and DeviceManager. Final zone state matches B02."
        ),
        "config_overrides": {
            # Test J01 expects SplitFTL routing. Implementation must support this.
            "SSD_Device_Count": "1",
            "StorageType": "SplitFTL",
        },
        "flows": [dict(DEFAULT_FLOW, total_requests=256)],
        "expected": {
            "phase": 11,
            "should_simulator_succeed": True,
            "output_xml_attr_at_least": [
                ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram", "FULL", 1],
            ],
        },
    },
]


# ---------------------------------------------------------------------------
# Generator main
# ---------------------------------------------------------------------------

def main() -> int:
    if not BASE_CONFIG_PATH.is_file():
        print(f"ERROR: base config not found: {BASE_CONFIG_PATH}", file=sys.stderr)
        return 1

    for spec in TESTS:
        test_id = spec["id"]
        folder = TESTS_DIR / test_id
        folder.mkdir(parents=True, exist_ok=True)

        # ssdconfig.xml
        ssd_xml = apply_overrides_to_base_config(spec.get("config_overrides", {}))
        (folder / "ssdconfig.xml").write_text(ssd_xml, encoding="utf-8")

        # workload.xml
        flow_chunks: list[str] = []
        for flow_kwargs in spec.get("flows", []):
            flow_chunks.append(render_workload_zns_synth(**flow_kwargs))
        (folder / "workload.xml").write_text(render_workload_xml(flow_chunks), encoding="utf-8")

        # expected.json
        with (folder / "expected.json").open("w", encoding="utf-8") as handle:
            json.dump(spec["expected"], handle, indent=2)
            handle.write("\n")

        # description.md
        desc = spec.get("description", "")
        phase = spec.get("phase", 1)
        (folder / "description.md").write_text(
            f"# {test_id}\n\n"
            f"**Implementation phase:** P{phase}\n\n"
            f"{desc}\n",
            encoding="utf-8",
        )
        print(f"generated {test_id}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
