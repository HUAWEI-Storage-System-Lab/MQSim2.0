#!/usr/bin/env python3
"""N-59: a translation page keeps its own FDP identity when rewritten at run time.

SEED AT BIRTH, PRESERVE THEREAFTER.  Mapping pages are internal FTL metadata, and
every path that writes one reaches
`FlashBlockManagerFDP::AllocateBlockPageForAddrTranslationWrite`, which reads the
transaction's FDP placement identity, validates it, and uses it to select
`Translation_wf[managementId(stream, rgi, ruh)]`.  The identity lives in the Global
Translation Directory, recorded per MVPN after every translation-page allocation.

  * `StoreMappingTableOnFlashAtStart` is the origin event: there is no prior
    identity, so it seeds one from `block_manager->DefaultFDPInfo()` --
    {DEFAULT_RGI_, DEFAULT_RUH_} under FDP.
  * Translation GC already preserves the victim block's identity.
  * `generateFlashWritebackRequestForMappingData` supplied
    `*FDPPlacementIdentifierType::Null()` -- {INVALID_VALUE, INVALID_VALUE} -- so
    `validateFDPInfo` ended the simulation with "No FDP placement identifier found
    for the write transaction!" on the FIRST eviction of a dirty mapping page.  It
    now preserves the identity the GTD already holds for that MVPN.

WHY NO TRACKED CONFIGURATION HIT IT.  The sole caller of the mapping-flash
generators is `requestMappingEntry`, which is unreachable while
`Ideal_Mapping_Table` is true -- and every fixture in this repository sets it true,
including the `gc_pressure` base this harness derives from.  The default in
`DeviceParameterSet` is FALSE, so an ordinary user configuration reaches it.
Nothing couples FDP to the mapping model, so the combination is supported.

WHY NOT THE HOST HANDLE.  A translation page covers a fixed window of
`Translation_entries_per_page` consecutive LPAs chosen by `lpa / E`, with no
reference to any handle; those LPAs routinely carry several different identities
at once.  "The handle of the write that dirtied it" is not a property the page
has.  tests/unit/test_mapping_writeback_placement_identity.cpp pins that directly.

THIS HARNESS IS A TRUE PRE/POST DIFFERENTIAL.  The repro cell terminates with the
PRINT_ERROR above on a pre-N59 binary and completes on a post-N59 one.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
FIXTURES = HERE / "fixtures"
BASE_CFG = FIXTURES / "gc_pressure.ssdconfig.xml"
BASE_WL = FIXTURES / "gc_pressure.workload.xml"

GEO = {"Flash_Channel_Count": 1, "Chip_No_Per_Channel": 1,
       "Die_No_Per_Chip": 1, "Plane_No_Per_Die": 2}
BLOCKS = 256
REQUESTS = 4000
SEED = 321

# The identity failure this stage repairs, plus the neighbouring guards a wrong
# repair would trip instead.
FORBIDDEN = (
    ("No FDP placement identifier found",
     "a write reached FDP allocation with no reclaim identity"),
    ("The RUH value is higher than the maximum acceptable value",
     "a reclaim unit handle outside the handle space reached FDP allocation"),
    ("Inconsistency in the global translation directory",
     "a data block was read as a translation block"),
    ("Out of range virtual translation page number",
     "the translation-directory range guard fired"),
    ("Inconsistency in the global mapping table",
     "a page that was never programmed reached the mapping table"),
    ("disagrees with the sum over its blocks",
     "block and plane invalid-page accounting diverged"),
)

MISSING_IDENTITY = "No FDP placement identifier found"


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def make_config(dst: Path, *, ideal_mapping: bool, cmt: int, fdp: bool, mode: str):
    s = BASE_CFG.read_text()
    for k, v in GEO.items():
        s = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", s)
    s = re.sub(r"<Block_No_Per_Plane>\d+</Block_No_Per_Plane>",
               f"<Block_No_Per_Plane>{BLOCKS}</Block_No_Per_Plane>", s)
    s = re.sub(r"<Ideal_Mapping_Table>\w+</Ideal_Mapping_Table>",
               f"<Ideal_Mapping_Table>{str(ideal_mapping).lower()}</Ideal_Mapping_Table>", s)
    s = re.sub(r"<CMT_Capacity>\d+</CMT_Capacity>", f"<CMT_Capacity>{cmt}</CMT_Capacity>", s)
    s = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>",
               f"<NVMeFDPEnabled>{str(fdp).lower()}</NVMeFDPEnabled>", s)
    s = re.sub(r"<NVMeFDPMode>[^<]*</NVMeFDPMode>", f"<NVMeFDPMode>{mode}</NVMeFDPMode>", s)
    s = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
               "<Enabled_Preconditioning>false</Enabled_Preconditioning>", s)
    dst.write_text(s)


def make_workload(dst: Path):
    w = BASE_WL.read_text()
    w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{REQUESTS}</Total_Requests_To_Generate>", w)
    w = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
               "<Initial_Occupancy_Percentage>0</Initial_Occupancy_Percentage>", w)
    # A full working set is what makes the host touch LPAs spread across many
    # translation pages, so the finite CMT actually evicts a dirty one.
    w = re.sub(r"<Working_Set_Percentage>\d+</Working_Set_Percentage>",
               "<Working_Set_Percentage>100</Working_Set_Percentage>", w)
    w = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{SEED}</Seed>", w)
    for tag, n in (("Channel_IDs", GEO["Flash_Channel_Count"]),
                   ("Chip_IDs", GEO["Chip_No_Per_Channel"]),
                   ("Die_IDs", GEO["Die_No_Per_Chip"]),
                   ("Plane_IDs", GEO["Plane_No_Per_Die"])):
        w = re.sub(rf"<{tag}>[^<]*</{tag}>",
                   f"<{tag}>" + ",".join(str(i) for i in range(n)) + f"</{tag}>", w)
    dst.write_text(w)


def run(binary: Path, root: Path, name: str, *, ideal_mapping=False, cmt=4096,
        fdp=True, mode="PERSISTENTLY_ISOLATED") -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    make_config(d / "ssdconfig.xml", ideal_mapping=ideal_mapping, cmt=cmt, fdp=fdp, mode=mode)
    make_workload(d / "workload.xml")
    # stdin closed: PRINT_ERROR waits on std::cin.get() before exiting.
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3000, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    out = p.stdout + p.stderr
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    sec = {}
    fm = re.search(r"<([\w.]*\.FTL)\b([^>]*)>", xml)
    if fm:
        sec = dict(re.findall(r'(\w+)="([^"]*)"', fm.group(2)))
    return {"rc": p.returncode, "out": out, "sec": sec, "xml": xml,
            "generated": int(m.group(1)) if m else -1,
            "serviced": int(m.group(2)) if m else -1}


def mapping_programs(res: dict) -> int:
    return int(res["sec"].get("Issued_Flash_Program_CMD_For_Mapping", "0"))


def check_completes(r: Result, res: dict, label: str):
    r.check(res["rc"] == 0, f"{label}: the run completes", f"rc={res['rc']}")
    for needle, why in FORBIDDEN:
        r.check(needle not in res["out"], f"{label}: {why}", "")
    r.check(res["generated"] == REQUESTS and res["serviced"] == REQUESTS,
            f"{label}: every one of the {REQUESTS} requests is generated and serviced",
            f"generated {res['generated']}, serviced {res['serviced']}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--expect-pre-fix", action="store_true",
                    help="assert the PRE-N59 behaviour instead: the repro cell must "
                         "terminate with the missing-identity error.")
    a = ap.parse_args()
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-n59-"))
    try:
        repro = run(binary, root, "repro_fdp_nonideal")

        if a.expect_pre_fix:
            r.check(MISSING_IDENTITY in repro["out"],
                    "repro (FDP on, Ideal_Mapping_Table=false, CMT 4096): a PRE-N59 binary "
                    "terminates on the missing placement identity",
                    f"rc={repro['rc']}, tail={repro['out'][-200:]!r}")
            r.check(repro["rc"] != 0,
                    "repro: and it does not complete", f"rc={repro['rc']}")
            # What makes the controls controls: every one of them was ALREADY
            # clean before the repair, so the repair cannot be credited with
            # them and a post-fix regression in any of them would be new.
            check_completes(r, run(binary, root, "ctl_ideal_mapping", ideal_mapping=True),
                            "control (pre-fix): Ideal_Mapping_Table=true")
            check_completes(r, run(binary, root, "ctl_large_cmt", cmt=2097152),
                            "control (pre-fix): a CMT large enough that nothing is evicted")
            check_completes(r, run(binary, root, "ctl_no_fdp", fdp=False),
                            "control (pre-fix): FDP off")
        else:
            check_completes(r, repro,
                            "repro (FDP on, Ideal_Mapping_Table=false, CMT 4096)")
            # The whole point of the cell: the mapping writeback path really ran.
            wb = mapping_programs(repro)
            r.check(wb > 0,
                    "repro: the run actually wrote mapping pages back to flash, so the "
                    "repaired call site was exercised",
                    f"Issued_Flash_Program_CMD_For_Mapping={wb}")

            # Controls.  Each isolates one input of the repro cell; all must
            # complete on a post-fix binary, and all completed on a pre-fix one.
            # Each is also asked to show WHY it was clean, so a control that
            # passes for the wrong reason is visible.
            ideal = run(binary, root, "ctl_ideal_mapping", ideal_mapping=True)
            check_completes(r, ideal,
                            "control: Ideal_Mapping_Table=true (the generator is unreachable)")
            r.check(mapping_programs(ideal) == 0,
                    "control: and under an ideal mapping table no mapping page is written at "
                    "all -- which is why every tracked fixture was clean",
                    f"Issued_Flash_Program_CMD_For_Mapping={mapping_programs(ideal)}")

            large = run(binary, root, "ctl_large_cmt", cmt=2097152)
            check_completes(r, large,
                            "control: a CMT large enough that nothing is evicted")
            r.check(mapping_programs(large) == 0,
                    "control: and with the whole table resident nothing is written back",
                    f"Issued_Flash_Program_CMD_For_Mapping={mapping_programs(large)}")

            nofdp = run(binary, root, "ctl_no_fdp", fdp=False)
            check_completes(r, nofdp,
                            "control: FDP off (the non-FDP manager ignores the identity entirely)")
            r.check(mapping_programs(nofdp) > 0,
                    "control: and the same writeback path still runs there, so the repair is "
                    "exercised with a non-FDP block manager too",
                    f"Issued_Flash_Program_CMD_For_Mapping={mapping_programs(nofdp)}")

            ii = run(binary, root, "ctl_initially_isolated", mode="INITIALLY_ISOLATED")
            check_completes(r, ii,
                            "control: INITIALLY_ISOLATED -- the mode is not consulted here")
            r.check(mapping_programs(ii) == mapping_programs(repro),
                    "control: and it writes back exactly as many mapping pages as "
                    "PERSISTENTLY_ISOLATED, confirming the isolation mode is not consulted "
                    "on this path",
                    f"{mapping_programs(ii)} vs {mapping_programs(repro)}")
    finally:
        pass

    for what, detail in r.passed:
        print(f"  PASS  {what}")
    for what, detail in r.failed:
        print(f"  FAIL  {what}")
        if detail:
            print(f"          {detail}")
    print(f"passed {len(r.passed)}   failed {len(r.failed)}")
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
