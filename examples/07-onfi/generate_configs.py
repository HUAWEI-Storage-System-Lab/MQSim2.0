#!/usr/bin/env python3
"""Generate the 2 geometries x 2 modes x 2 intensities = 8 config pairs for
the SCA-vs-Conventional experiment, from this directory's own base
ssdconfig.xml/workload.xml. Writes ssdconfig_<geom>_<mode>.xml and
workload_<geom>_<intensity>.xml (the workload doesn't depend on mode, so
4 workload files, 4 config files -- 8 pairs total)."""
import re
from pathlib import Path

HERE = Path(__file__).parent
base_cfg = (HERE / "ssdconfig.xml").read_text()
base_wl = (HERE / "workload.xml").read_text()

GEOMETRIES = {
    "4lun": {"chip_no_per_channel": "2", "die_no_per_chip": "2", "chip_ids": "0,1", "die_ids": "0,1"},
    "1lun": {"chip_no_per_channel": "1", "die_no_per_chip": "1", "chip_ids": "0", "die_ids": "0"},
}
MODES = ["SCA", "CONVENTIONAL"]
INTENSITIES = {"qd1": "1", "qd32": "32"}

for geom_name, geom in GEOMETRIES.items():
    for mode in MODES:
        cfg = base_cfg
        # Chip_No_Per_Channel appears once, at the Device_Parameter_Set level.
        cfg = re.sub(r"<Chip_No_Per_Channel>\d+</Chip_No_Per_Channel>",
                     f"<Chip_No_Per_Channel>{geom['chip_no_per_channel']}</Chip_No_Per_Channel>", cfg)
        # Die_No_Per_Chip appears once, inside Flash_Parameter_Set.
        cfg = re.sub(r"<Die_No_Per_Chip>\d+</Die_No_Per_Chip>",
                     f"<Die_No_Per_Chip>{geom['die_no_per_chip']}</Die_No_Per_Chip>", cfg)
        cfg = re.sub(r"<ONFI_Protocol_Mode>\w+</ONFI_Protocol_Mode>",
                     f"<ONFI_Protocol_Mode>{mode}</ONFI_Protocol_Mode>", cfg)
        out = HERE / f"ssdconfig_{geom_name}_{mode.lower()}.xml"
        out.write_text(cfg)
        print(f"wrote {out.name}")

    for intensity_name, qd in INTENSITIES.items():
        wl = base_wl
        wl = re.sub(r"<Chip_IDs>[^<]*</Chip_IDs>", f"<Chip_IDs>{geom['chip_ids']}</Chip_IDs>", wl)
        wl = re.sub(r"<Die_IDs>[^<]*</Die_IDs>", f"<Die_IDs>{geom['die_ids']}</Die_IDs>", wl)
        wl = re.sub(r"<Average_No_of_Reqs_in_Queue>\d+</Average_No_of_Reqs_in_Queue>",
                    f"<Average_No_of_Reqs_in_Queue>{qd}</Average_No_of_Reqs_in_Queue>", wl)
        out = HERE / f"workload_{geom_name}_{intensity_name}.xml"
        out.write_text(wl)
        print(f"wrote {out.name}")
