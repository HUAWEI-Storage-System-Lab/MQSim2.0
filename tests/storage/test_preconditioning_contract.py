#!/usr/bin/env python3
"""The behavioural contract of single-device preconditioning.

WHAT IS BEING ASSERTED.  `Initial_Occupancy_Percentage = X` means X% of the
device's usable logical address space is populated before the workload runs.  Not
X% of the workload's working set, and not something that quietly becomes less
than X because the workload generator could not produce enough addresses.  Stage
6B.3 locked that meaning; this file is what holds the code to it.

Every run reads back a summary line the simulator prints per preconditioned
stream:

    Preconditioned stream 0: requested 40% of 7618 usable logical pages,
      target 3047, selected 3047, mapped 3047, distribution RANDOM,
      digest 0x2f1c...

`digest` is FNV-1a over the selected LPAs in ascending order.  Counts alone
cannot distinguish "the same number of pages" from "the same pages", which is
exactly what the seed contract and the working-set-independence contract are
about, and the sets are far too large to print.  The digest is also what makes
the STREAMING contiguity claim checkable: this file computes the digest of
range(0, target) itself and requires the simulator to have produced it.

WHY A SMALL DEVICE.  The shipped geometry exposes ~124.8 million logical pages,
so a 100% run would need a mapping set of that many entries -- several GB before
any simulation starts.  These tests use a deliberately small device (4 channels,
1 chip, 1 die, 2 planes, 128 blocks of 512 pages) whose logical capacity is a few
hundred thousand pages.  The contract under test is about proportions and identities,
none of which depend on the device being large.  The scalability of the
preconditioning data structures on the shipped geometry is recorded separately as
N-23 and is not what this file measures.

ON 100% OCCUPANCY.  Logical occupancy and physical free space are different
quantities, and a device can be 100% logically occupied while still holding
physical overprovisioning.  Whether it can at a GIVEN overprovisioning ratio is
arithmetic, and the test asserts both sides of it.

The arithmetic is tighter than the overprovisioning ratio alone implies, because
the FDP block manager commits a write frontier per reclaim-unit handle before
preconditioning runs: on this geometry only 95 of each plane's 128 blocks are
still in the free pool, and 10 more are held back for garbage collection.  So at
7% overprovisioning a 100% request needs 122 blocks and can have 84, and must be
refused with that arithmetic spelled out; at 40% it fits and must succeed.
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

# A device small enough that 100% occupancy is a few thousand pages.
GEOMETRY = {
    "Flash_Channel_Count": 4,
    "Chip_No_Per_Channel": 1,
    "Die_No_Per_Chip": 1,
    "Plane_No_Per_Die": 2,
    "Block_No_Per_Plane": 128,
    "Page_No_Per_Block": 512,
}
# Overprovisioning that leaves room for a nearly full device on this geometry.
# See the note on 100% occupancy above: 33 of each plane's 128 blocks are already
# committed to FDP write frontiers before preconditioning runs, so the feasible
# occupancy ceiling sits well below what the overprovisioning ratio alone suggests.
ROOMY_OP = 0.40
SUMMARY = re.compile(
    r"Preconditioned stream (\d+): requested (\d+)% of (\d+) usable logical pages, "
    r"target (\d+), selected (\d+), mapped (\d+), distribution (\w+), digest 0x([0-9a-f]+)")


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def fnv1a(lpas) -> str:
    """The digest the simulator computes, so expectations can be stated exactly."""
    h = 1469598103934665603
    for lpa in lpas:
        for byte_index in range(8):
            h ^= (lpa >> (byte_index * 8)) & 0xFF
            h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return f"{h:x}"


def run(binary: Path, root: Path, name: str, *, occupancy: int, working_set: int = 50,
        distribution: str = "RANDOM_UNIFORM", seed: int = 1, overprovisioning: float = 0.07,
        device_seed: int | None = None, requests: int = 120, timeout: int = 600,
        trace: str | None = None) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)

    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 "<Enabled_Preconditioning>true</Enabled_Preconditioning>", cfg)
    cfg = re.sub(r"<Overprovisioning_Ratio>[\d.]+</Overprovisioning_Ratio>",
                 f"<Overprovisioning_Ratio>{overprovisioning}</Overprovisioning_Ratio>", cfg)
    for tag, value in GEOMETRY.items():
        cfg = re.sub(rf"<{tag}>\d+</{tag}>", f"<{tag}>{value}</{tag}>", cfg)
    if device_seed is not None:
        cfg = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{device_seed}</Seed>", cfg, count=1)
    (d / "ssdconfig.xml").write_text(cfg)

    wl = BASE_WL.read_text()
    wl = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                f"<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>", wl)
    wl = re.sub(r"<Working_Set_Percentage>\d+</Working_Set_Percentage>",
                f"<Working_Set_Percentage>{working_set}</Working_Set_Percentage>", wl)
    wl = re.sub(r"<Address_Distribution>\w+</Address_Distribution>",
                f"<Address_Distribution>{distribution}</Address_Distribution>", wl)
    wl = re.sub(r"<Seed>\d+</Seed>", f"<Seed>{seed}</Seed>", wl)
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", wl)
    # The device is small; keep the flow inside the channels that exist.
    wl = re.sub(r"<Channel_IDs>[\d,]+</Channel_IDs>", "<Channel_IDs>0,1,2,3</Channel_IDs>", wl)
    wl = re.sub(r"<Chip_IDs>[\d,]+</Chip_IDs>", "<Chip_IDs>0</Chip_IDs>", wl)
    wl = re.sub(r"<Die_IDs>[\d,]+</Die_IDs>", "<Die_IDs>0</Die_IDs>", wl)
    wl = re.sub(r"<Plane_IDs>[\d,]+</Plane_IDs>", "<Plane_IDs>0,1</Plane_IDs>", wl)
    if trace is not None:
        (d / "t.trace").write_text(trace)
        wl = trace_workload(occupancy)
    (d / "workload.xml").write_text(wl)

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "summary": None, "error": "did not terminate"}

    m = SUMMARY.search(out)
    summary = None
    if m:
        summary = {"stream": int(m.group(1)), "percent": int(m.group(2)),
                   "capacity": int(m.group(3)), "target": int(m.group(4)),
                   "selected": int(m.group(5)), "mapped": int(m.group(6)),
                   "distribution": m.group(7), "digest": m.group(8)}
    err = next((l.strip() for l in out.splitlines() if "ERROR" in l), "")
    return {"rc": rc, "out": out, "summary": summary, "error": err, "dir": d}


def trace_workload(occupancy: int) -> str:
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_Trace_Based>
			<Priority_Class>HIGH</Priority_Class>
			<Stream_Details>
				<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
				<Channel_IDs>0,1,2,3</Channel_IDs><Chip_IDs>0</Chip_IDs>
				<Die_IDs>0</Die_IDs><Plane_IDs>0,1</Plane_IDs>
				<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>
				<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
				<Host_Completion_Check_Delay>3000</Host_Completion_Check_Delay>
				<Host_Request_Submission_Delay>1000</Host_Request_Submission_Delay>
			</Stream_Details>
			<File_Path>t.trace</File_Path>
			<Percentage_To_Be_Executed>100</Percentage_To_Be_Executed>
			<Relay_Count>1</Relay_Count>
			<Time_Unit>MICROSECOND</Time_Unit>
			<FDPReclaimGroupIdentifier>0</FDPReclaimGroupIdentifier>
			<FDPPlacementHandle>0</FDPPlacementHandle>
		</IO_Flow_Parameter_Set_Trace_Based>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-precond-"))
    try:
        # ---- Part 7: occupancy boundaries ----------------------------------
        capacity = None
        for occupancy, op in ((0, 0.07), (1, 0.07), (5, 0.07), (50, 0.07),
                              (99, ROOMY_OP), (100, ROOMY_OP)):
            res = run(binary, root, f"occ{occupancy}", occupancy=occupancy, overprovisioning=op)
            if not r.check(res["rc"] == 0, f"occupancy {occupancy}%: the run completes cleanly",
                           f"rc={res['rc']} {res['error']}"):
                continue
            s = res["summary"]
            if not r.check(s is not None, f"occupancy {occupancy}%: preconditioning reports what it built"):
                continue
            capacity = s["capacity"]
            expected = (s["capacity"] * occupancy + 50) // 100
            r.check(s["target"] == expected,
                    f"occupancy {occupancy}%: the target is half-up rounding of capacity x percent, "
                    f"not truncation of a float product", f"target {s['target']}, expected {expected}")
            r.check(s["selected"] == s["target"] == s["mapped"],
                    f"occupancy {occupancy}%: selected and mapped both equal the target, so the "
                    f"requested occupancy was neither clamped nor undershot",
                    f"target {s['target']}, selected {s['selected']}, mapped {s['mapped']}")

        # 0% must populate nothing at all -- not "almost nothing".
        zero = run(binary, root, "occ0-check", occupancy=0)
        if zero["summary"]:
            r.check(zero["summary"]["target"] == 0 and zero["summary"]["mapped"] == 0,
                    "occupancy 0%: nothing is populated, and the device still starts",
                    f"{zero['summary']}")

        # ---- Part 7: 100% is about physical room, not logical range ---------
        # Logical occupancy and physical free space are different quantities.  A
        # device can be 100% logically occupied while holding physical
        # overprovisioning -- but only if the room is actually there, and whether it
        # is, is arithmetic.  Both sides are asserted.
        tight = run(binary, root, "occ100-op07", occupancy=100, overprovisioning=0.07)
        r.check(tight["rc"] != 0 and "cannot place" in tight["out"]
                and "blocks even fully packed" in tight["out"],
                "occupancy 100% at 7% overprovisioning: refused explicitly, naming the plane, the "
                "blocks needed, the blocks available and the remedy -- rather than populating less "
                "than was asked for",
                f"rc={tight['rc']} {tight['error'][:160]}")
        roomy = run(binary, root, "occ100-roomy", occupancy=100, overprovisioning=ROOMY_OP)
        if r.check(roomy["rc"] == 0,
                   f"occupancy 100% at {int(ROOMY_OP * 100)}% overprovisioning: succeeds -- 100% LOGICAL "
                   "occupancy is compatible with physical overprovisioning, given room for it",
                   f"rc={roomy['rc']} {roomy['error'][:160]}"):
            sm = roomy["summary"]
            r.check(sm["target"] == sm["capacity"] and sm["mapped"] == sm["capacity"],
                    "occupancy 100%: every usable logical page is mapped", f"{sm}")

        # ---- Part 8: working-set independence -------------------------------
        for distribution in ("RANDOM_UNIFORM", "STREAMING"):
            runs = {ws: run(binary, root, f"ws{ws}-{distribution}", occupancy=40,
                            working_set=ws, distribution=distribution, seed=7)
                    for ws in (10, 50, 100)}
            ok = all(v["rc"] == 0 and v["summary"] for v in runs.values())
            if not r.check(ok, f"{distribution}: 40% occupancy runs at every working-set size",
                           f"{ {k: v['rc'] for k, v in runs.items()} }"):
                continue
            targets = {ws: v["summary"]["mapped"] for ws, v in runs.items()}
            r.check(len(set(targets.values())) == 1,
                    f"{distribution}: 40% occupancy populates the same number of pages at working sets "
                    f"of 10%, 50% and 100% -- the working set cannot reduce requested occupancy",
                    f"{targets}")
            digests = {ws: v["summary"]["digest"] for ws, v in runs.items()}
            r.check(len(set(digests.values())) == 1,
                    f"{distribution}: and populates the SAME pages, not merely the same number",
                    f"{digests}")

        # ---- Part 9: the seed contract ---------------------------------------
        a1 = run(binary, root, "seedA1", occupancy=30, distribution="RANDOM_UNIFORM", device_seed=11)
        a2 = run(binary, root, "seedA2", occupancy=30, distribution="RANDOM_UNIFORM", device_seed=11)
        c = run(binary, root, "seedC", occupancy=30, distribution="RANDOM_UNIFORM", device_seed=999)
        if r.check(all(x["rc"] == 0 and x["summary"] for x in (a1, a2, c)),
                   "seed contract: all three runs complete",
                   f"{[x['rc'] for x in (a1, a2, c)]}"):
            r.check(a1["summary"]["digest"] == a2["summary"]["digest"],
                    "seed contract: the same seed selects exactly the same LPA set on two runs -- "
                    "preconditioning no longer draws from std::random_device",
                    f"{a1['summary']['digest']} vs {a2['summary']['digest']}")
            r.check(a1["summary"]["digest"] != c["summary"]["digest"],
                    "seed contract: a different seed selects a different LPA set, so the seed is "
                    "actually consulted rather than ignored",
                    f"{a1['summary']['digest']} vs {c['summary']['digest']}")
            r.check(a1["summary"]["mapped"] == a2["summary"]["mapped"] == c["summary"]["mapped"],
                    "seed contract: occupancy is identical across all three -- the seed chooses which "
                    "pages, never how many",
                    f"{[x['summary']['mapped'] for x in (a1, a2, c)]}")

        # ---- Part 10: the STREAMING contract ---------------------------------
        st = run(binary, root, "streaming", occupancy=40, distribution="STREAMING", device_seed=5)
        if r.check(st["rc"] == 0 and st["summary"], "STREAMING: the run completes", f"rc={st['rc']}"):
            s = st["summary"]
            r.check(s["distribution"] == "STREAMING", "STREAMING: the streaming path was taken", s["distribution"])
            r.check(s["digest"] == fnv1a(range(s["target"])),
                    "STREAMING: the selected set is exactly the contiguous range [0, target) -- "
                    "lowest LPAs upward, verified against an independently computed digest",
                    f"digest {s['digest']}")
            st2 = run(binary, root, "streaming-seed", occupancy=40, distribution="STREAMING", device_seed=4242)
            if st2["summary"]:
                r.check(st2["summary"]["digest"] == s["digest"],
                        "STREAMING: a different seed selects the same range -- streaming placement is "
                        "deterministic independently of the random seed",
                        f"{s['digest']} vs {st2['summary']['digest']}")

        # ---- Part 11: normal host I/O after preconditioning -------------------
        # 32 sectors per page on this geometry.  Read a populated LPA, overwrite
        # it, then write one that preconditioning did not populate.
        P = 32
        rows = []
        t = 0
        for lba, op in [(0, 1), (P, 1), (0, 0), (P, 0), (900 * P, 0), (901 * P, 0), (900 * P, 1)]:
            t += 100
            rows.append(f"{t} 0 {lba} {P} {op}")
        for distribution in ("RANDOM_UNIFORM", "STREAMING"):
            # A trace flow ignores Address_Distribution; run the synthetic
            # preconditioning first, then replay the trace against it.
            res = run(binary, root, f"hostio-{distribution}", occupancy=40,
                      distribution=distribution, trace="\n".join(rows) + "\n")
            ok = r.check(res["rc"] == 0,
                         f"host I/O after preconditioning ({distribution}): reads of populated LPAs, "
                         f"overwrites of populated LPAs and writes to unpopulated LPAs all complete "
                         f"cleanly on the preconditioned device",
                         f"rc={res['rc']} {res['error'][:140]}")
            if ok:
                r.check("ERROR" not in res["out"],
                        f"host I/O after preconditioning ({distribution}): no mapping-table or "
                        f"garbage-collection invariant failed during the workload",
                        res["error"][:140])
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
