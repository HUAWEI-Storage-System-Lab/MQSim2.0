#!/usr/bin/env python3
"""N-42 left the preconditioned device physically collapsed; this watches for that.

WHY THIS FILE EXISTS SEPARATELY FROM THE DIGEST TESTS.  N-42 changed the
preconditioned device by a factor of forty-two -- at 1% occupancy a plane
consumed 2 physical blocks where the density model asks for 84 -- and every
existing preconditioning digest stayed byte-identical through the repair.  That
is not luck: the digest is an FNV hash over the SELECTED LOGICAL LPA SET
(`selected_digest` in FTL.cpp), which the bounded-memory selector determines and
which N-42 never touched.  The existing oracles are blind to the thing that
actually broke, so a future regression could restore the packed 2-block state
with the whole suite still green.

WHAT THE DEFECT DID.  The steady-state solver diverged at low load and returned
a NaN distribution.  `model_average` became NaN, and because every comparison
with NaN is false it passed the `model_average <= 0.0` guard into

    ceil(lpas_placed_in_plane / (model_average * pages_per_block))

whose NaN-to-unsigned conversion is undefined and yielded 0 on this platform.
The following clamp raised that 0 to `minimum_blocks_to_hold_data` -- the
FULLY PACKED figure, the fewest blocks that can physically hold the data with no
invalid pages at all.  So the device came up dense instead of steady-state
fragmented.

THE OBSERVABLE, AND WHY IT IS THIS ONE.  The result document reports no
free-block, pool-size or per-block-fill statistic -- it was checked, tag by tag
-- so the physical state has to be observed through its consequence.  Blocks
consumed by preconditioning are blocks the workload cannot have, so the
consequence is how much headroom the device has left, and the visible proxy for
headroom is whether ordinary host writing has to garbage-collect.

  packed (the defect)   ~2 blocks/plane consumed, ~82 spare -> a short workload
                        never reaches the GC threshold
  density model (fixed) the availability cap is reached, ~0 spare -> the same
                        short workload collects garbage almost immediately

The request count below is derived from the fixture rather than tuned: 20,000
single-page writes spread over 8 planes is about 2,500 pages, roughly 5 blocks
per plane.  Five blocks cannot exhaust the ~82 spare blocks the packed state
leaves, and cannot fail to exhaust the ~0 the density model leaves.  The
threshold therefore sits between the two states by construction, with a margin
of more than an order of magnitude on the packed side.

This test is written to FAIL on the pre-6B.12 tree, and it does: measured
GC executions at 1% occupancy are 0 before the repair and 16 after.
"""
from __future__ import annotations

import argparse
import math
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

# The geometry the N-42 reproduction was measured on.  Standalone, page-level,
# RGA -- the configuration whose expected values are recorded in
# docs/stabilization/maintainer-review/stage6b12_n42_solver.md.
GEOMETRY = {
    "Flash_Channel_Count": 4,
    "Chip_No_Per_Channel": 1,
    "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 128,
    "Page_No_Per_Block": 512,
}
PLANES = (GEOMETRY["Flash_Channel_Count"] * GEOMETRY["Chip_No_Per_Channel"]
          * GEOMETRY["Die_No_Per_Chip"] * GEOMETRY["Plane_No_Per_Die"])
PAGES_PER_BLOCK = GEOMETRY["Page_No_Per_Block"]
OVERPROVISIONING = 0.07
GC_THRESHOLD = 0.05
SEED = 1

# See the module docstring for the derivation.
REQUESTS = 20000


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def run(binary: Path, root: Path, name: str, *, occupancy: int,
        requests: int = REQUESTS, timeout: int = 1800) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)

    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<StorageType>\w+</StorageType>", "<StorageType>SingleSSD</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 "<SSD_Device_Count>1</SSD_Device_Count>", cfg)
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
    wl = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{SEED}</Seed>", wl)
    wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0,1,2,3</Channel_IDs>", wl)
    wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>", wl)
    wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", "<Die_IDs>0</Die_IDs>", wl)
    wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>", wl)
    (d / "workload.xml").write_text(wl)

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "ftl": {}}

    res = d / "workload_scenario_1.xml"
    ftl = {}
    if res.exists():
        m = re.search(r"<[\w.]*\.FTL\b([^>]*)>", res.read_text())
        if m:
            ftl = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))
    return {"rc": rc, "out": out, "ftl": ftl}


def gc_executions(r: dict) -> int:
    return int(r["ftl"].get("Total_GC_Executions", "0"))


def usable_pages(r: dict) -> int | None:
    m = re.search(r"requested \d+% of (\d+) usable logical pages", r["out"])
    return int(m.group(1)) if m else None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-n42-layout-"))
    try:
        # ---- the control: no preconditioning, same workload -------------------
        # Whatever the 1% run does must be attributable to the INITIAL STATE, not
        # to the workload.  On an empty device this traffic must not collect
        # garbage, or the discriminator below would prove nothing.
        empty = run(binary, root, "occ0", occupancy=0)
        if not r.check(empty["rc"] == 0, "0% occupancy: the control run completes",
                       f"rc={empty['rc']}  {empty['out'][-240:]}"):
            return report(r)
        r.check(gc_executions(empty) == 0,
                "0% occupancy: the workload alone never reaches the garbage-collection "
                "threshold, so any collection at 1% comes from the preconditioned state",
                f"Total_GC_Executions={gc_executions(empty)}")

        # ---- the regression oracle -------------------------------------------
        low = run(binary, root, "occ1", occupancy=1)
        if not r.check(low["rc"] == 0, "1% occupancy: the run completes",
                       f"rc={low['rc']}  {low['out'][-240:]}"):
            return report(r)

        # The solver's invariant guards must not have fired.  They are defence in
        # depth; if one speaks on a supported configuration that is a defect.
        for phrase, why in (
            ("non-finite mean", "model_average reached the block calculation non-finite"),
            ("steady-state block-status solver failed", "the solver failed to produce a solution"),
            ("modelled valid pages per block", "valid_pages_per_block was not usable"),
            ("not representable", "the block requirement could not be converted"),
        ):
            r.check(phrase not in low["out"],
                    f"1% occupancy: no invariant guard fired -- {why}",
                    low["out"][-240:])

        # The derived expectation.  A plane holds `usable/PLANES` of the selected
        # pages; packed they need ceil(that / pages_per_block) blocks, which is the
        # figure the NaN path collapsed to.  The density model asks for many times
        # more, so the spare capacity differs by orders of magnitude and the fixed
        # workload below separates the two.
        usable = usable_pages(low)
        if r.check(usable is not None, "1% occupancy: the run reports its usable page count",
                   low["out"][-240:]):
            lpas_per_plane = (usable * 1 // 100) / PLANES
            packed_blocks = math.ceil(lpas_per_plane / PAGES_PER_BLOCK)
            pages_written_per_plane = REQUESTS / PLANES
            blocks_written_per_plane = pages_written_per_plane / PAGES_PER_BLOCK
            print(f"  [derivation] usable={usable} pages, ~{lpas_per_plane:.0f} selected "
                  f"pages/plane, packed = {packed_blocks} block(s)/plane; the workload adds "
                  f"~{blocks_written_per_plane:.1f} block(s)/plane")
            r.check(blocks_written_per_plane < 0.5 * (GEOMETRY["Block_No_Per_Plane"] - packed_blocks),
                    "the workload is far too small to exhaust the headroom a PACKED "
                    "preconditioned device would leave, so garbage collection at 1% cannot "
                    "be an artefact of workload size",
                    f"{blocks_written_per_plane:.1f} blocks written vs "
                    f"{GEOMETRY['Block_No_Per_Plane'] - packed_blocks} spare when packed")

        gc_low = gc_executions(low)
        r.check(gc_low > 0,
                "1% occupancy: the preconditioned device garbage-collects under a short "
                "workload -- the initial state occupies the blocks the density model asks "
                "for, and is NOT collapsed to the fully packed minimum (N-42)",
                f"Total_GC_Executions={gc_low}; 0 means the packed 2-block state is back")

        # ---- a second point, so this is not one numerical coincidence ---------
        mid = run(binary, root, "occ10", occupancy=10)
        if r.check(mid["rc"] == 0, "10% occupancy: the run completes",
                   f"rc={mid['rc']}  {mid['out'][-240:]}"):
            gc_mid = gc_executions(mid)
            r.check(gc_mid > 0,
                    "10% occupancy: the same physical consequence holds away from the "
                    "extreme low end",
                    f"Total_GC_Executions={gc_mid}")
            # NO MONOTONICITY IS ASSERTED, deliberately.  Both occupancies ask
            # the density model for more blocks than the plane has spare, so
            # both are limited by the same availability cap and consume the
            # same number of blocks; what differs is how many valid pages each
            # block holds, and how many collections a given workload provokes
            # from that is second-order GC dynamics, not a headroom ordering.
            # Measured on this fixture the counts are 16 at 1% and 14 at 10% --
            # close, and in the opposite order to a naive expectation.  An
            # ordering assertion here would be a guess dressed as an invariant.
            print(f"  [observed] garbage collections: 1% -> {gc_low}, 10% -> {gc_mid} "
                  f"(both capped at the plane's available blocks; no ordering is implied)")
    finally:
        shutil.rmtree(root, ignore_errors=True)
    return report(r)


def report(r: Result) -> int:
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
