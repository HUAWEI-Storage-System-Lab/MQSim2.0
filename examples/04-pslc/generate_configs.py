#!/usr/bin/env python3
"""Generate the pSLC-on / capacity-calibrated-off configs, and the
burst/sustained/probe workload variants, from the shared gc_pressure fixture
(tests/storage/fixtures/). Basic pSLC and FDP cannot coexist
(docs/feature-guides/PSLC.md), so NVMeFDPEnabled is turned off for this
example -- a pSLC+FDP interaction is a separate feature combination not
covered here.

Enabled_Preconditioning is left at the base fixture's own default (false)
for every run that actually services the workload's requests: confirmed
directly (by running the unmodified fixture) that this fixture's GC/fold-back
pressure already comes from the 30,000-request write volume itself, not from
a pre-filled starting occupancy -- Initial_Occupancy_Percentage is simply not
applied while Enabled_Preconditioning is false, so the device starts empty.
Setting Enabled_Preconditioning=true on this geometry while
Initial_Occupancy_Percentage=85 is requested fails outright (confirmed:
"Preconditioning cannot place ... pages ... only 20 of the pool's 31 free
blocks are available"); the geometry's 2-of-4-plane workload cannot fit a
real 85% preconditioning fill. Enabled_Preconditioning=true is therefore used
ONLY on a separate, dedicated 0%-occupancy probe config/workload pair, whose
sole purpose is to read back Host_Visible_Capacity_Pages from
pSLC_Configuration_Provenance for the capacity-calibration step -- mirroring
how Example 2 (Phase A) used the same flag as a pure capacity-reporting no-op."""
import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent
BASE_CFG = (REPO / "tests/storage/fixtures/gc_pressure.ssdconfig.xml").read_text()
BASE_WL = (REPO / "tests/storage/fixtures/gc_pressure.workload.xml").read_text()


def make_cfg(*, pslc: bool, op_ratio: str, precondition: bool = False) -> str:
    cfg = BASE_CFG
    cfg = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>", "<NVMeFDPEnabled>false</NVMeFDPEnabled>", cfg)
    if precondition:
        cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                     "<Enabled_Preconditioning>true</Enabled_Preconditioning>", cfg)
    cfg = re.sub(r"<Overprovisioning_Ratio>[\d.]+</Overprovisioning_Ratio>",
                 f"<Overprovisioning_Ratio>{op_ratio}</Overprovisioning_Ratio>", cfg)
    if pslc:
        pslc_block = (
            "\t\t\t<pSLC_Enabled>true</pSLC_Enabled>\n"
            "\t\t\t<pSLC_Reservation_Percent>10</pSLC_Reservation_Percent>\n"
            "\t\t\t<pSLC_Read_Latency_ns>50000</pSLC_Read_Latency_ns>\n"
            "\t\t\t<pSLC_Program_Latency_ns>200000</pSLC_Program_Latency_ns>\n"
            "\t\t\t<pSLC_Erase_Latency_ns>3000000</pSLC_Erase_Latency_ns>\n"
            "\t\t\t<pSLC_Max_Erase_Count>50000</pSLC_Max_Erase_Count>\n"
        )
        cfg = re.sub(r"(<Overprovisioning_Ratio>[\d.]+</Overprovisioning_Ratio>\n)",
                     r"\1" + pslc_block, cfg, count=1)
    return cfg


def make_wl(*, occupancy: int, requests: int) -> str:
    wl = BASE_WL
    wl = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>", wl)
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", wl)
    return wl


if __name__ == "__main__":
    import sys
    op_off = sys.argv[1] if len(sys.argv) > 1 else "0.30"

    # Real runs: Enabled_Preconditioning left at the fixture's own default (false).
    (HERE / "ssdconfig_pslc_on.xml").write_text(make_cfg(pslc=True, op_ratio="0.30"))
    (HERE / "ssdconfig_pslc_off.xml").write_text(make_cfg(pslc=False, op_ratio=op_off))
    (HERE / "workload_sustained.xml").write_text(make_wl(occupancy=85, requests=30000))
    # 1200 requests empirically confirmed (see README) to stay at 67% max pSLC
    # pool occupancy with Foldback_Victims=0 -- a safe margin under the pool's
    # own 80% high watermark, so this burst genuinely does not trigger fold-back.
    (HERE / "workload_burst.xml").write_text(make_wl(occupancy=0, requests=1200))

    # Capacity-probe pair: Enabled_Preconditioning=true, 0% occupancy -- used only
    # to read Host_Visible_Capacity_Pages from pSLC_Configuration_Provenance.
    (HERE / "ssdconfig_pslc_on_probe.xml").write_text(make_cfg(pslc=True, op_ratio="0.30", precondition=True))
    (HERE / "ssdconfig_pslc_off_probe.xml").write_text(make_cfg(pslc=False, op_ratio=op_off, precondition=True))
    (HERE / "workload_probe.xml").write_text(make_wl(occupancy=0, requests=1500))

    print(f"wrote configs (pslc_off Overprovisioning_Ratio={op_off})")
