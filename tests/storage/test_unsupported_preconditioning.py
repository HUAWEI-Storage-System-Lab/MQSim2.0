#!/usr/bin/env python3
"""A topology must either precondition correctly or say plainly that it cannot.

`DPUDevice::PerformPreconditioning` was an empty body.  A `SplitFTLSimple` or
`JBOF` run configured for 40% initial occupancy therefore started on an entirely
empty device and said nothing about it, and every measurement taken from that run
was a fresh-device measurement wearing a steady-state label.  That is the silent
degradation the locked occupancy policy forbids (N-20).

The rule now applied to any constructible topology whose preconditioning is
absent is the same one applied to the ZNS and hybrid mapping units (N-21):

    occupancy == 0  ->  normal startup; there is nothing to populate
    occupancy  > 0  ->  fail before the simulation, saying why

WHY THIS FILE EXISTS SEPARATELY.  Every other DPU fixture in the suite configures
0% occupancy, so all of them would keep passing if the empty body came back.  The
half of the rule that needs its own test is the failing half -- and it needs to
fail for the RIGHT reason, so the diagnostic is matched, not merely the exit
status.

STAGE 6B.11 RETIRED HALF OF THIS TEST, ON PURPOSE.  The old version asserted that
a `SplitFTLSimple` or `JBOF` run at >0% occupancy was REFUSED, and its docstring
said so explicitly: "The guard is temporary.  When aggregate preconditioning
lands, X% will mean X% of the aggregate usable logical capacity of the complete
subsystem, and these expectations become wrong on purpose."  Aggregate
preconditioning has landed, so that expectation is now inverted: an enclosure at
>0% must PRECONDITION, against the aggregate namespace, and report doing so.

What survives unchanged is the shape of the rule and the reason this file exists
separately: every other DPU fixture configures 0% occupancy, so the interesting
half is still the one no other fixture exercises.  What is still refused is
narrower and named -- the hot/cold distributions (N-22), which are not silently
treated as uniform.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
BASE_CFG = REPO / "tests" / "nvme" / "common" / "base_ssdconfig.xml"
BASE_WL = REPO / "tests" / "nvme" / "common" / "base_workload.xml"

# Same small device the occupancy oracle uses.  The shipped geometry exposes ~124.8
# million logical pages, so the SingleSSD control below would spend minutes and
# gigabytes building a mapping set before proving anything about a guard.
GEOMETRY = {
    "Flash_Channel_Count": 4,
    "Chip_No_Per_Channel": 1,
    "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 128,
    "Page_No_Per_Block": 512,
}


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def run(binary: Path, root: Path, name: str, *, storage: str, occupancy: int,
        devices: int = 2, requests: int = 200, distribution: str | None = None) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", f"<StorageType>{storage}</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{devices}</SSD_Device_Count>", cfg)
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 "<Enabled_Preconditioning>true</Enabled_Preconditioning>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)

    wl = BASE_WL.read_text()
    wl = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>", wl)
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", wl)
    if distribution is not None:
        wl = re.sub(r"<Address_Distribution>\w+</Address_Distribution>",
                    f"<Address_Distribution>{distribution}</Address_Distribution>", wl)
    wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0,1,2,3</Channel_IDs>", wl)
    wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>", wl)
    wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", "<Die_IDs>0</Die_IDs>", wl)
    wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>", wl)
    (d / "workload.xml").write_text(wl)

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=900, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        return {"rc": p.returncode, "out": p.stdout + p.stderr, "dir": d}
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "dir": d}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-unsup-"))
    try:
        # ---- 0% is a normal, supported startup ------------------------------
        zero = run(binary, root, "splitftl-0", storage="SplitFTLSimple", occupancy=0)
        r.check(zero["rc"] == 0,
                "SplitFTLSimple at 0% occupancy: starts and runs normally -- an absent "
                "preconditioning implementation is not a reason to refuse a device that was "
                "asked to populate nothing",
                f"rc={zero['rc']}")

        # ---- >0% now PRECONDITIONS, against the aggregate namespace ---------
        # The inverted expectation.  The banner must be the ENCLOSURE banner, not a
        # per-backend one: selection is global and happens first, so the percentage
        # applies to the aggregate logical capacity of the whole subsystem rather
        # than being handed to each backend separately.
        for occupancy in (1, 40):
            res = run(binary, root, f"splitftl-{occupancy}", storage="SplitFTLSimple",
                      occupancy=occupancy)
            if not r.check(res["rc"] == 0,
                           f"SplitFTLSimple at {occupancy}% occupancy: preconditions and runs, "
                           f"rather than refusing -- N-20's empty body is gone",
                           f"rc={res['rc']}  {res['out'][-260:]}"):
                continue
            out = res["out"]
            m = re.search(r"Preconditioned enclosure stream (\d+): requested (\d+)% of (\d+) "
                          r"aggregate logical pages, target (\d+), populated (\d+)", out)
            if not r.check(m is not None,
                           f"SplitFTLSimple at {occupancy}%: reports an AGGREGATE preconditioning "
                           f"banner, so the percentage was applied to the whole subsystem and not "
                           f"handed to each backend",
                           out[-260:]):
                continue
            pct, aggregate, target, populated = (int(m.group(i)) for i in (2, 3, 4, 5))
            r.check(pct == occupancy,
                    f"SplitFTLSimple at {occupancy}%: the percentage acted on is the one configured",
                    f"reported {pct}%")
            r.check(target == (aggregate * pct + 50) // 100,
                    f"SplitFTLSimple at {occupancy}%: the aggregate target is half-up exact -- "
                    f"({aggregate}*{pct}+50)//100",
                    f"reported target {target}")
            r.check(populated == target,
                    f"SplitFTLSimple at {occupancy}%: populated equals target exactly, so nothing "
                    f"was silently clamped or dropped on the way to the backends",
                    f"target {target} populated {populated}")

        # ---- what IS still refused is named, and refused explicitly ----------
        # HOT_COLD is not implemented for preconditioning and must not be quietly
        # treated as uniform: that would hand the maintainer a different experiment
        # from the one they configured.
        hot = run(binary, root, "splitftl-hotcold", storage="SplitFTLSimple", occupancy=40,
                  distribution="RANDOM_HOTCOLD")
        if r.check(hot["rc"] not in (0, "TIMEOUT"),
                   "SplitFTLSimple with a hot/cold distribution at 40%: refused, rather than "
                   "silently preconditioning uniformly",
                   f"rc={hot['rc']}  {hot['out'][-260:]}"):
            r.check("current limitation" in hot["out"] or "N-22" in hot["out"],
                    "the hot/cold refusal states the limitation is current, not permanent",
                    hot["out"][-260:])

        # ---- the single-SSD path is unaffected ------------------------------
        single = run(binary, root, "single-40", storage="SingleSSD", occupancy=40, devices=1)
        r.check(single["rc"] == 0 and "Preconditioned stream" in single["out"],
                "SingleSSD at 40% occupancy: still preconditions normally, so the guard is scoped "
                "to the topologies that cannot",
                f"rc={single['rc']}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 78)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    print("=" * 78)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
