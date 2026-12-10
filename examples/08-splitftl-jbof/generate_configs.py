#!/usr/bin/env python3
"""Generate the matched 1-backend / 4-backend, uncapped / DPU-capped
configs for this example, directly from the shared NVMe base fixtures
(tests/nvme/common/base_ssdconfig.xml / base_workload.xml) using exactly
the geometry and parameter values tests/storage/test_dpu_backend_scaling.py
and test_dpu_core_contention.py already use and already pass against."""
import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent
BASE_CFG = (REPO / "tests/nvme/common/base_ssdconfig.xml").read_text()
BASE_WL = (REPO / "tests/nvme/common/base_workload.xml").read_text()

GEOMETRY = {
    "Flash_Channel_Count": 4, "Chip_No_Per_Channel": 1, "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2, "Block_No_Per_Plane": 128, "Page_No_Per_Block": 512,
}

def make_cfg(devices, capped):
    cfg = BASE_CFG
    cfg = re.sub(r"<StorageType>\w+</StorageType>", "<StorageType>JBOF</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    if capped:
        cfg = cfg.replace("</DPU_Parameter_Set>",
                           "\t<DPU_Core_Count>2</DPU_Core_Count>\n"
                           "\t\t\t<DPU_Processing_Time_Per_Fragment_ns>80000</DPU_Processing_Time_Per_Fragment_ns>\n"
                           "\t\t</DPU_Parameter_Set>", 1)
    return cfg

def make_wl(requests, depth=64):
    wl = BASE_WL
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", wl)
    wl = re.sub(r"<Average_No_of_Reqs_in_Queue>\d+</Average_No_of_Reqs_in_Queue>",
                f"<Average_No_of_Reqs_in_Queue>{depth}</Average_No_of_Reqs_in_Queue>", wl)
    wl = re.sub(r"<Synthetic_Generator_Type>\w+</Synthetic_Generator_Type>",
                "<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>", wl)
    wl = re.sub(r"<Address_Distribution>\w+</Address_Distribution>",
                "<Address_Distribution>RANDOM_UNIFORM</Address_Distribution>", wl)
    wl = re.sub(r"<Working_Set_Percentage>\d+</Working_Set_Percentage>",
                "<Working_Set_Percentage>100</Working_Set_Percentage>", wl)
    wl = re.sub(r"<Average_Request_Size>\d+</Average_Request_Size>",
                "<Average_Request_Size>32</Average_Request_Size>", wl)
    wl = re.sub(r"<Read_Percentage>\d+</Read_Percentage>", "<Read_Percentage>100</Read_Percentage>", wl)
    wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0,1,2,3</Channel_IDs>", wl)
    wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>", wl)
    wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", "<Die_IDs>0</Die_IDs>", wl)
    wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>", wl)
    return wl

for devices in (1, 4):
    for capped in (False, True):
        tag = "capped" if capped else "uncapped"
        # Previously 3,000 requests for capped vs. 4,000 for
        # uncapped, with no documented technical reason for the asymmetry
        # (confirmed -- this file's own prior version simply hardcoded
        # different counts). An uncontrolled request-count difference
        # between the two arms of a comparison this example otherwise goes
        # to lengths to keep matched (see README's "Experimental setup")
        # is itself a confound; both arms now use the same 4,000 requests.
        requests = 4000
        (HERE / f"ssdconfig_{devices}dev_{tag}.xml").write_text(make_cfg(devices, capped))
        (HERE / f"workload_{devices}dev_{tag}.xml").write_text(make_wl(requests))
        print(f"wrote ssdconfig_{devices}dev_{tag}.xml, workload_{devices}dev_{tag}.xml")
