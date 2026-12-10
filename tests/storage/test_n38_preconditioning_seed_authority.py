#!/usr/bin/env python3
"""N-38: one decision, one seed authority -- the device's, on both paths.

THE DEFECT.  Preconditioning chooses which logical pages a device starts
populated with, and the Stage 6B.3 RNG contract gives that choice ONE authority:
`FTL::preconditioning_seed`, taken from the device seed, with every generator
preconditioning needs drawn from `preconditioning_seed++`.  The standalone path
obeys it.  The enclosure path did not -- `DPUDevice::PerformPreconditioning` took
its global selection seed from `stat->random_address_generator_seed`, which that
same contract lists as a WORKLOAD generator's seed.

Two authorities for one decision, pointing opposite ways: the device seed moved
the standalone selection and not the enclosure's, and the flow seed moved the
enclosure's and not the standalone one.  Worse for anything but a synthetic
workload -- only `IOFlowSynthetic` ever writes that field, so a trace enclosure
selected from the struct default 0 and NO configuration could change it.

WHY THIS IS NOT N-37.  N-37 was the selection SOURCE: a standalone trace used to
seed its selection from its own accessed LPAs, so the composition depended on the
workload.  That is fixed, and this file holds it constant rather than retesting
it: case D checks that an enclosure trace and an enclosure synthetic flow select
the IDENTICAL set at one device seed, which is the N-37 invariant still holding,
and only THEN asks whether the seed reaches that selection.  Cases B and C use a
synthetic flow on both paths, where N-37's trace coupling cannot apply at all.

THE WITNESS IS THE DIGEST, NOT THE COUNT.  The count was already right on both
paths before the repair -- it is the exact half-up target either way -- so only
the selected-set digest can tell whether the seed was consulted.  The enclosure
banner now prints the same FNV-1a over its selected system LPAs that the
standalone banner prints over its selected LPAs; before the repair it printed
counts alone, which is why the contract was unfalsifiable on that path.

NOT PINNED HERE.  The standalone and enclosure capacity bases differ by one page
on this geometry (487588 usable versus 487587 aggregate), so the two paths need
not select identical sets at every seed even with one authority -- at device seed
7 they do, at device seed 1 they do not.  That is a separate recorded divergence
and this file asserts neither equality nor inequality between the paths.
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

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(HERE))

import test_preconditioning_contract as H  # noqa: E402
import test_n37_preconditioning_occupancy_source as N37  # noqa: E402
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

ENCLOSURE_SUMMARY = re.compile(
    r"Preconditioned enclosure stream (\d+): requested (\d+)% of (\d+) aggregate logical pages, "
    r"target (\d+), populated (\d+), strategy (\w+), policy (\w+), digest 0x([0-9a-f]+)")

# The standalone 40% selection at device seed 1 on the contract-oracle geometry,
# recorded by the N-37 closeout.  Pinned so that a change to the standalone path
# cannot hide behind this file passing.
STANDALONE_40_SEED1 = "9dd12480cf733f0b"


class Result:
    def __init__(self) -> None:
        self.passed: list[tuple[str, str]] = []
        self.failed: list[tuple[str, str]] = []

    def check(self, ok: bool, what: str, detail: str = "") -> bool:
        (self.passed if ok else self.failed).append((what, detail))
        return ok

    def report(self) -> int:
        for what, _ in self.passed:
            print(f"  PASS   {what}")
        for what, detail in self.failed:
            print(f"  FAIL   {what}")
            if detail:
                print(f"           {detail}")
        print("=" * 74)
        print(f"  passed {len(self.passed)}   failed {len(self.failed)}")
        print("RESULT: " + ("PASS" if not self.failed else "FAIL"))
        return 0 if not self.failed else 1


def enclosure(binary: Path, root: Path, name: str, *, backends: int, occupancy: int,
              flow_seed: int, device_seed: int, trace: str | None = None) -> dict:
    """One enclosure cell, built from the same base files the contract oracle uses."""
    d = root / name
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)

    cfg = (REPO / "tests" / "nvme" / "common" / "base_ssdconfig.xml").read_text()
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 "<Enabled_Preconditioning>true</Enabled_Preconditioning>", cfg)
    cfg = re.sub(r"<Overprovisioning_Ratio>[\d.]+</Overprovisioning_Ratio>",
                 "<Overprovisioning_Ratio>0.07</Overprovisioning_Ratio>", cfg)
    for tag, value in H.GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    cfg = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{device_seed}</Seed>", cfg, count=1)
    cfg = re.sub(r"<StorageType>\w+</StorageType>", "<StorageType>JBOF</StorageType>", cfg)
    cfg = re.sub(r"<SSD_Device_Count>\d+</SSD_Device_Count>",
                 f"<SSD_Device_Count>{backends}</SSD_Device_Count>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)

    if trace is not None:
        (d / "t.trace").write_text(trace)
        wl = H.trace_workload(occupancy)
        wl = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{flow_seed}</Seed>", wl)
    else:
        wl = (REPO / "tests" / "nvme" / "common" / "base_workload.xml").read_text()
        wl = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                    f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>", wl)
        wl = re.sub(r"<Address_Distribution>\w+</Address_Distribution>",
                    "<Address_Distribution>RANDOM_UNIFORM</Address_Distribution>", wl)
        wl = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{flow_seed}</Seed>", wl)
        wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                    "<Total_Requests_To_Generate>120</Total_Requests_To_Generate>", wl)
        wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0,1,2,3</Channel_IDs>", wl)
        wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>", wl)
        wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", "<Die_IDs>0</Die_IDs>", wl)
        wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>", wl)
    (d / "workload.xml").write_text(wl)

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=900, label=f"{_MqsimPath(__file__).stem}:{name}:enclosure")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "summary": None, "error": "did not terminate"}

    m = ENCLOSURE_SUMMARY.search(out)
    summary = None
    if m:
        summary = {"stream": int(m.group(1)), "percent": int(m.group(2)),
                   "capacity": int(m.group(3)), "target": int(m.group(4)),
                   "populated": int(m.group(5)), "strategy": m.group(6),
                   "policy": m.group(7), "digest": m.group(8)}
    return {"rc": rc, "summary": summary, "out": out,
            "error": next((l.strip() for l in out.splitlines() if "ERROR" in l), "")}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN", "./MQSim"))
    args = ap.parse_args()
    binary = Path(args.binary).resolve()
    if not binary.exists():
        print(f"binary not found: {binary}")
        return 2

    r = Result()
    root = Path(tempfile.mkdtemp(prefix="n38-"))
    OCC = 40
    try:
        def enc(name, **kw):
            return enclosure(binary, root, name, backends=1, occupancy=OCC, **kw)

        base = enc("base", flow_seed=1, device_seed=1)
        if not r.check(base["rc"] == 0 and base["summary"] is not None,
                       "the enclosure reports a selected-set digest, so the seed contract is "
                       "observable on this path at all",
                       f"rc={base['rc']} {base['error'][:140]}"):
            return r.report()

        # ---- A: determinism -------------------------------------------------
        again = enc("again", flow_seed=1, device_seed=1)
        r.check(again["summary"] is not None
                and again["summary"]["digest"] == base["summary"]["digest"],
                "A: the same configuration selects the same set twice",
                f"{base['summary']['digest']} vs "
                f"{again['summary']['digest'] if again['summary'] else None}")

        # ---- B: the device seed is consulted --------------------------------
        other_device = enc("other-device", flow_seed=1, device_seed=7)
        if r.check(other_device["rc"] == 0 and other_device["summary"] is not None,
                   "B: a second device seed runs cleanly",
                   f"rc={other_device['rc']} {other_device['error'][:140]}"):
            r.check(other_device["summary"]["digest"] != base["summary"]["digest"],
                    "B: a different DEVICE seed selects a different set -- the device seed is "
                    "the authority the 6B.3 RNG contract names, and it reaches this path",
                    f"device seed 1 -> {base['summary']['digest']}, "
                    f"device seed 7 -> {other_device['summary']['digest']}")

        # ---- C: the workload's generator seed is NOT consulted ---------------
        other_flow = enc("other-flow", flow_seed=9, device_seed=1)
        if r.check(other_flow["rc"] == 0 and other_flow["summary"] is not None,
                   "C: a second flow seed runs cleanly",
                   f"rc={other_flow['rc']} {other_flow['error'][:140]}"):
            r.check(other_flow["summary"]["digest"] == base["summary"]["digest"],
                    "C: a different FLOW seed selects the SAME set -- initial occupancy is a "
                    "property of the device, so a workload generator's seed must not decide it",
                    f"flow seed 1 -> {base['summary']['digest']}, "
                    f"flow seed 9 -> {other_flow['summary']['digest']}")

        # ---- D: a trace enclosure, which is where the old authority was absent
        trace = N37.narrow_trace()
        t1 = enc("trace-d1", flow_seed=1, device_seed=1, trace=trace)
        t7 = enc("trace-d7", flow_seed=1, device_seed=7, trace=trace)
        if r.check(t1["rc"] == 0 and t1["summary"] is not None
                   and t7["rc"] == 0 and t7["summary"] is not None,
                   "D: trace enclosure cells run cleanly",
                   f"rc {t1['rc']}/{t7['rc']} {t1['error'][:100]} {t7['error'][:100]}"):
            r.check(t1["summary"]["digest"] != t7["summary"]["digest"],
                    "D: a TRACE enclosure selection moves with the device seed -- it is reachable "
                    "by configuration at all, which it was not while the authority was a field "
                    "only a synthetic flow ever writes",
                    f"device seed 1 -> {t1['summary']['digest']}, "
                    f"device seed 7 -> {t7['summary']['digest']}")
            # N-37 held constant: the selection is the same whatever the workload is.
            r.check(t1["summary"]["digest"] == base["summary"]["digest"],
                    "D: and at one device seed a trace and a synthetic flow select the IDENTICAL "
                    "set, so B and C are about the seed and not about N-37's selection source",
                    f"trace {t1['summary']['digest']} vs synthetic {base['summary']['digest']}")

        # ---- E: the seed chooses which pages, never how many ------------------
        targets = {c["summary"]["target"] for c in (base, other_device, other_flow, t1, t7)
                   if c["summary"] is not None}
        r.check(len(targets) == 1,
                "E: every seed and every workload type hits the one exact target -- the seed "
                "chooses which pages, never how many",
                f"targets seen: {sorted(targets)}")

        # ---- F: the standalone path is untouched ------------------------------
        s1 = H.run(binary, root, "sa-d1", occupancy=OCC, seed=1, device_seed=1)
        s7 = H.run(binary, root, "sa-d7", occupancy=OCC, seed=1, device_seed=7)
        s9 = H.run(binary, root, "sa-f9", occupancy=OCC, seed=9, device_seed=1)
        if r.check(all(c["rc"] == 0 and c["summary"] is not None for c in (s1, s7, s9)),
                   "F: the standalone cells run cleanly"):
            r.check(s1["summary"]["digest"] == STANDALONE_40_SEED1,
                    "F: the standalone 40% selection is unchanged, digest for digest",
                    f"got {s1['summary']['digest']}, recorded {STANDALONE_40_SEED1}")
            r.check(s7["summary"]["digest"] != s1["summary"]["digest"],
                    "F: standalone still moves with the device seed -- so B is not vacuous, the "
                    "two device seeds genuinely select different sets",
                    f"{s1['summary']['digest']} vs {s7['summary']['digest']}")
            r.check(s9["summary"]["digest"] == s1["summary"]["digest"],
                    "F: standalone still ignores the flow seed",
                    f"{s1['summary']['digest']} vs {s9['summary']['digest']}")

        return r.report()
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
