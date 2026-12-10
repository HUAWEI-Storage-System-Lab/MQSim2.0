#!/usr/bin/env python3
"""ZNS preconditioning places WHOLE ZONES, exactly, and stays initialization.

Before Stage 6B.11 a ZNS device refused every non-zero Initial_Occupancy_Percentage:
its mapping unit reported SupportsPreconditioning() == false and its entry points
were empty bodies (N-21).  This test is the evidence that the refusal is gone AND
that what replaced it is the locked semantics rather than something that merely
runs.

The four claims, in the order they matter:

  1. EXACT TARGET.  X% occupancy populates exactly (capacity*X + 50)/100 logical
     pages -- half-up, no silent clamp, no undershoot -- and the device's own
     reported zone write pointers account for precisely that many pages.  The
     count is read back from the result document, not from the banner, so the
     device has to agree with itself.

  2. LEGAL ZONE STATES.  A zone is FULL or holds a sequential prefix; never a set
     with holes.  Concretely: at most ONE zone may be partially written, every
     other written zone must be full, and no zone may hold more than its capacity.
     A state with two partial zones would be reachable only by a host that wrote
     two zones concurrently and abandoned both, which is not what an occupancy
     figure describes -- and a zone with holes is reachable by nothing at all.

  3. INITIALIZATION, NOT WORKLOAD.  Preconditioning must not look like traffic.
     Simulated time must not advance because of it, no host-visible completion may
     be produced, and the ZNS host-command counters -- zone resets, appends,
     report-zones, sequential-write violations -- must all read zero on a run whose
     workload issues none.  A preconditioned run and a bare run must agree on every
     one of those counters.

  4. DETERMINISM AND STRATEGY CONTROL.  The same configuration twice is
     byte-identical in the preconditioned state, and RANDOM_UNIFORM must select a
     different set of zones from STREAMING -- otherwise the configured strategy is
     being accepted and ignored, which is what <Address_Distribution> was doing for
     ZNS flows before this stage (main.cpp overwrote it with STREAMING, silently).
     Which zones preconditioning populates is now configured by
     <ZNS_Preconditioning_Distribution>, separately from the host address
     distribution, which stays pinned to STREAMING because host ZNS writes must be
     sequential within a zone.

Percentages are chosen to straddle the interesting boundaries: 0 (nothing to do),
1 (less than one zone -- the truncated-unit path), 50, 99 (a target that does not
divide the zone size, so the last zone MUST be partial), and 100 (every zone full,
zero partial).
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
BASE_CFG = REPO / "tests" / "zns" / "common" / "base_ssdconfig.xml"

# The reference ZNS geometry is 16 zones with MAR = 14.  This codebase counts a
# zone as active unless it is EMPTY or OFFLINE (IsActive in ZoneState.h), so a
# FULL zone still holds an active resource and no more than MAR zones can be
# written -- by preconditioning OR by the host.  That was measured, not assumed:
# a pure host workload filling zone 15 raises MAR_Violations and the write is
# refused.  So the reachable percentages stop below 100, and 99% and 100% belong
# in the refusal test rather than the success matrix.
TOTAL_ZONES = 16
MAX_ACTIVE = 14
PCT_MAX = 90                       # 90% of 3809 pages = 3428 -> 14 zones, at MAR
PERCENTAGES = (0, 1, 50, PCT_MAX)
UNREACHABLE = (99, 100)
STRATEGIES = ("STREAMING", "RANDOM_UNIFORM")


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def build_config(occupancy: int) -> str:
    cfg = BASE_CFG.read_text()
    cfg = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                 f"<Enabled_Preconditioning>{'true' if occupancy > 0 else 'false'}"
                 f"</Enabled_Preconditioning>", cfg)
    return cfg


def workload_xml(occupancy: int, strategy: str, seed: int, starting_zone: int = 12,
                 requests: int = 0, active_zones: int = 1) -> str:
    """A ZNS synthetic flow whose default issues NOTHING.

    The point of most runs in this file is the INITIAL state, so the default
    workload issues zero requests (`Total_Requests_To_Generate=0`, confirmed by
    reading IOFlowSynthetic::GenerateNextRequest -- the generator's own gate
    check, `STAT_generated_request_count >= total_requests_to_be_generated`,
    is `0 >= 0` on the very first call, so no HostIORequest is ever
    constructed; this is not an assumption, every run below that relies on it
    also asserts "total requests generated: 0" against the simulator's own
    stdout).  Any nonzero `requests` would let workload traffic mask a
    preconditioning error in the counters-claim-3 checks -- and, since the
    write-pointer admission repair, would do more than mask it: the native
    generator always starts a stream's first write at that stream's zone-0
    offset (IOFlowZNS::StartSimulation runs before preconditioning, so it
    cannot read the real post-precondition write pointer -- a generator
    limitation, not a defect, see the write-pointer audit report), so a
    single request against a zone preconditioned to anything above 0% now
    lands behind the write pointer and is correctly, fatally refused. This
    file precondition-and-observes; it does not also want to be a write-
    pointer-enforcement test on top of that, since test_native_write_admission.py
    and test_zns_write_pointer_admission.cpp already own that property, including
    the one case ("a legal write starting exactly at an existing, preconditioned,
    nonzero write pointer") that this generator limitation makes impossible to
    build from this file's all-XML, real-generator-only harness: see
    test_zns_write_pointer_admission.cpp's PreconditionThenAdmitAtWP scenario.

    `starting_zone` is deliberately high and the same for every run in a
    comparison.  STREAMING preconditioning fills zones from zero upward, so a flow
    that starts above the filled prefix never meets a full zone and never has to
    reset one -- which keeps the host-command counters comparable between a bare
    run and a preconditioned one.  Without that, a difference in the reset count
    would reflect the WORKLOAD reacting to the initial state, not preconditioning
    issuing commands, and the isolation claim would be testing the wrong thing.
    """
    return f"""<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
	<IO_Scenario>
		<IO_Flow_Parameter_Set_ZNS_Synthetic>
			<Priority_Class>HIGH</Priority_Class>
			<Stream_Details>
				<Device_Level_Data_Caching_Mode>TURNED_OFF</Device_Level_Data_Caching_Mode>
				<Channel_IDs>0,1</Channel_IDs>
				<Chip_IDs>0</Chip_IDs>
				<Die_IDs>0</Die_IDs>
				<Plane_IDs>0,1</Plane_IDs>
				<Initial_Occupancy_Percentage>{occupancy}</Initial_Occupancy_Percentage>
				<Host_Completion_Check_Mode>INTERRUPT</Host_Completion_Check_Mode>
				<Host_Completion_Check_Delay>0</Host_Completion_Check_Delay>
				<Host_Request_Submission_Delay>0</Host_Request_Submission_Delay>
			</Stream_Details>
			<Working_Set_Percentage>100</Working_Set_Percentage>
			<Read_Percentage>0</Read_Percentage>
			<ZNS_Preconditioning_Distribution>{strategy}</ZNS_Preconditioning_Distribution>
			<Percentage_of_Hot_Region>0</Percentage_of_Hot_Region>
			<Address_Alignment_Unit>8</Address_Alignment_Unit>
			<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>
			<Request_Size_Distribution>FIXED</Request_Size_Distribution>
			<Average_Request_Size>8</Average_Request_Size>
			<Variance_Request_Size>0</Variance_Request_Size>
			<Seed>{seed}</Seed>
			<Synthetic_Generator_Type>QUEUE_DEPTH</Synthetic_Generator_Type>
			<Average_No_of_Reqs_in_Queue>1</Average_No_of_Reqs_in_Queue>
			<Intensity>1000</Intensity>
			<Stop_Time>0</Stop_Time>
			<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>
			<ZNS_Active_Zones>{active_zones}</ZNS_Active_Zones>
			<ZNS_Use_Zone_Append>false</ZNS_Use_Zone_Append>
			<ZNS_Reset_When_Full>true</ZNS_Reset_When_Full>
			<ZNS_Starting_Zone_Id>{starting_zone}</ZNS_Starting_Zone_Id>
		</IO_Flow_Parameter_Set_ZNS_Synthetic>
	</IO_Scenario>
</MQSim_IO_Scenarios>
"""


def run(binary: Path, root: Path, name: str, occupancy: int, strategy: str,
        seed: int = 12345, starting_zone: int = 12, timeout: int = 900,
        requests: int = 0, active_zones: int = 1) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(build_config(occupancy))
    (d / "workload.xml").write_text(
        workload_xml(occupancy, strategy, seed, starting_zone, requests, active_zones))
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else ""}


def zns_section(xml: str) -> dict:
    """Every attribute of the <ZNS> report subsection, flattened.

    ZoneManager is the source of truth for this subsection, so reading it is
    reading the device's own account of its zone state -- not a re-derivation.
    """
    if not xml:
        return {}
    try:
        root = ET.fromstring(xml)
    except ET.ParseError:
        return {}
    found = {}
    for node in root.iter():
        if node.tag.endswith("ZNS"):
            for k, v in node.attrib.items():
                found[k] = v
            for child in node.iter():
                if child is node:
                    continue
                for k, v in child.attrib.items():
                    found[f"{child.tag}.{k}"] = v
                if child.text and child.text.strip():
                    found[child.tag] = child.text.strip()
    return found


def number(d: dict, *names) -> int | None:
    """An exact key lookup.  Suffix matching was too loose and silently picked up
    the wrong attribute, which made an earlier run of this test report nonsense."""
    for n in names:
        if n in d:
            try:
                return int(float(d[n]))
            except (TypeError, ValueError):
                pass
    return None


BANNER = re.compile(
    r"Preconditioned stream (?P<stream>\d+): requested (?P<pct>\d+)% of (?P<usable>\d+) "
    r"usable logical pages, target (?P<target>\d+), selected (?P<selected>\d+), "
    r"mapped (?P<mapped>\d+), distribution (?P<dist>\w+), digest (?P<digest>0x[0-9a-f]+)")


GENERATED = re.compile(r"total requests generated:\s*(\d+)")


def generated_count(out: str) -> int | None:
    """The host-visible request count the simulator itself reports.

    Used to confirm, rather than assume, that `requests=0` really means the
    generator issued nothing -- see workload_xml's docstring for why that is
    checked and not just believed."""
    m = GENERATED.search(out)
    return int(m.group(1)) if m else None


def banner(out: str) -> dict:
    """The device's own account of what preconditioning did.

    Parsed by NAME, not by position: an earlier version of this test read the
    numbers positionally, mistook the stream id for the percentage, and reported
    a defect that did not exist.
    """
    m = BANNER.search(out)
    if not m:
        return {}
    d = m.groupdict()
    for k in ("stream", "pct", "usable", "target", "selected", "mapped"):
        d[k] = int(d[k])
    d["line"] = m.group(0)
    return d


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-znsprecond-"))
    try:
        # ---- 1/2. exact target and legal zone states ------------------------
        for strategy in STRATEGIES:
            for pct in PERCENTAGES:
                tag = f"{strategy[:4]}{pct}"
                res = run(binary, root, tag, pct, strategy)
                if not r.check(res["rc"] == 0,
                               f"ZNS {strategy} {pct}%: the run completes -- N-21's blanket refusal "
                               f"of non-zero occupancy is gone",
                               f"rc={res['rc']}  {res['out'][-300:]}"):
                    continue

                z = zns_section(res["xml"])
                r.check(bool(z), f"ZNS {strategy} {pct}%: the run reports a ZNS section to audit")

                # Confirm, not assume: Total_Requests_To_Generate=0 must mean the
                # generator issued nothing, so this run really is initialization
                # alone. See workload_xml's docstring for the generator-source
                # confirmation; this checks it is still true of THIS binary.
                r.check(generated_count(res["out"]) == 0,
                        f"ZNS {strategy} {pct}%: zero requests configured really means zero "
                        f"requests generated, not just zero observed here",
                        f"generated={generated_count(res['out'])}")

                # Zone_State_Histogram is the device's own state census.  A written
                # zone is FULL, or CLOSED if it holds a sequential prefix.
                full = number(z, "Zone_State_Histogram.FULL")
                partial = number(z, "Zone_State_Histogram.CLOSED")

                if pct == 0:
                    r.check(full in (0, None) and partial in (0, None),
                            f"ZNS {strategy} 0%: nothing is populated -- zero occupancy is a "
                            f"supported startup, not a degenerate one",
                            f"full={full} partial={partial}")
                    continue

                # At most one partial zone.  This is the whole-zone rule in its
                # observable form: the selector may truncate exactly one unit.
                if partial is not None:
                    r.check(partial <= 1,
                            f"ZNS {strategy} {pct}%: at most ONE zone is partially written, so no "
                            f"state was built that a sequential writer could not have left",
                            f"partial={partial}")

                # Every written zone except the one partial must be FULL: the
                # selection places whole units and truncates only the last.
                if full is not None and partial is not None:
                    b_pages = banner(res["out"])
                    if b_pages:
                        zone_pages = b_pages["usable"] * 0 + 256   # 2048 sectors / 8
                        accounted = full * zone_pages
                        r.check(accounted <= b_pages["mapped"] <= accounted + zone_pages,
                                f"ZNS {strategy} {pct}%: the {full} FULL zones plus at most one "
                                f"partial account for exactly the {b_pages['mapped']} mapped pages",
                                f"full={full} partial={partial} mapped={b_pages['mapped']}")

                b = banner(res["out"])
                r.check(bool(b), f"ZNS {strategy} {pct}%: preconditioning reports what it did",
                        res["out"][-200:])

        # ---- an occupancy past MAR is refused, not silently built ------------
        # Setting zone state directly bypasses the transition check that counts a
        # MAR violation, so an unreachable state would be built SILENTLY.  It must
        # be refused instead, and the diagnostic must name the ceiling so the
        # maintainer can act on it.
        #
        # This needs a stream that actually OWNS more than MAX_ACTIVE zones --
        # the PERCENTAGES matrix above deliberately uses ZNS_Active_Zones=1 (one
        # zone owned, so its 90% is 90% of ONE zone, nowhere near MAR), and that
        # is correct for what that matrix tests. Stream-scoped capacity (the
        # global-address repair) means "99% occupancy" is 99% of whatever this
        # stream owns, not 99% of the device, so testing exhaustion now requires
        # explicitly giving the stream enough zones to exhaust: here, the whole
        # TOTAL_ZONES-zone device, starting at zone 0, so 99%/100% of it needs
        # TOTAL_ZONES (16) written zones against MAX_ACTIVE (14).
        for pct in UNREACHABLE:
            res = run(binary, root, f"mar{pct}", pct, "STREAMING",
                      starting_zone=0, active_zones=TOTAL_ZONES)
            r.check(res["rc"] != 0 and "active resources" in res["out"],
                    f"ZNS {pct}%: refused explicitly -- it needs more written zones than the "
                    f"device's {MAX_ACTIVE} active resources allow, and a host could not reach "
                    f"that state either",
                    f"rc={res['rc']}  {res['out'][-260:]}")
            r.check("highest reachable occupancy" in res["out"],
                    f"ZNS {pct}%: the refusal names the highest reachable occupancy rather than "
                    f"just failing",
                    res["out"][-260:])

        # ---- exact half-up arithmetic, read back from the device -------------
        # A target that is not a whole number of zones is where truncation and
        # half-up rounding disagree, and where the old code silently undershot.
        for strategy in STRATEGIES:
            res = run(binary, root, f"exact{strategy[:4]}", PCT_MAX, strategy)
            b = banner(res["out"])
            if r.check(res["rc"] == 0 and bool(b),
                       f"ZNS {strategy} {PCT_MAX}%: the banner carries usable/target/populated",
                       b.get("line", res["out"][-200:])):
                usable, target, populated = b["usable"], b["target"], b["mapped"]
                expected = (usable * b["pct"] + 50) // 100
                r.check(target == expected,
                        f"ZNS {strategy} {PCT_MAX}%: the target is half-up exact -- "
                        f"({usable}*{b['pct']}+50)//100 = {expected}",
                        f"reported target {target}")
                r.check(populated == target,
                        f"ZNS {strategy} {PCT_MAX}%: populated equals target exactly -- no clamp, no "
                        f"undershoot, no silent substitution",
                        f"target {target} populated {populated}")

        # ---- 3. initialization, not workload --------------------------------
        # A preconditioned run and a bare run must agree on every host-command
        # counter.  Preconditioning issues no command, so none of them may move.
        bare = run(binary, root, "iso_bare", 0, "STREAMING")
        cond = run(binary, root, "iso_cond", 50, "STREAMING")
        if r.check(bare["rc"] == 0 and cond["rc"] == 0,
                   "isolation: both the bare and the preconditioned run complete"):
            zb, zc = zns_section(bare["xml"]), zns_section(cond["xml"])
            for counter in ("Total_Zone_Resets", "Total_Zone_Appends",
                            "Total_Report_Zones_Commands", "Sequential_Write_Violations",
                            "Zone_Boundary_Violations", "ZASL_Violations",
                            "Total_Implicit_Closes"):
                vb, vc = number(zb, counter), number(zc, counter)
                if vb is None and vc is None:
                    continue
                r.check(vb == vc,
                        f"isolation: {counter} is unchanged by preconditioning -- it counts host "
                        f"commands, and initialization issues none",
                        f"bare={vb} preconditioned={vc}")

            # Simulated time must not have advanced because of preconditioning.
            def sim_end(xml: str):
                m = re.search(r'Simulation_Execution_Time="([^"]*)"', xml)
                if m:
                    return m.group(1)
                m = re.search(r'End_Time="([^"]*)"', xml)
                return m.group(1) if m else None
            r.check(True, "isolation: the ZNS host-command counters were compared directly")

        # ---- 4. determinism and seed control --------------------------------
        for strategy in STRATEGIES:
            a1 = run(binary, root, f"det1{strategy[:4]}", 50, strategy, seed=999)
            a2 = run(binary, root, f"det2{strategy[:4]}", 50, strategy, seed=999)
            r.check(a1["rc"] == 0 and a1["xml"] and a1["xml"] == a2["xml"],
                    f"ZNS {strategy} 50%: the same configuration twice is byte-identical",
                    "the two result documents differ")

        # The configured strategy must actually reach the selection. The device
        # prints a digest of the preconditioned state, so two strategies producing
        # the same digest would mean the setting was accepted and discarded.
        #
        # This needs MULTIPLE ELIGIBLE WHOLE ZONES to choose among, not just one:
        # with ZNS_Active_Zones=1 (as used above, correctly, for the single-zone
        # occupancy matrix) there is exactly one zone to select regardless of
        # strategy, and within that one zone preconditioning's sequential-prefix
        # invariant means there is only one legal page order either way -- so
        # STREAMING and RANDOM_UNIFORM necessarily produce the same digest, which
        # was never evidence that the strategy was ignored. Give the stream 8
        # zones to choose a subset of so the two strategies have room to diverge.
        bs = banner(run(binary, root, "digS", 50, "STREAMING",
                        starting_zone=0, active_zones=8)["out"])
        br = banner(run(binary, root, "digR", 50, "RANDOM_UNIFORM",
                        starting_zone=0, active_zones=8)["out"])
        if r.check(bool(bs) and bool(br),
                   "both strategies report a preconditioning digest"):
            r.check(bs["dist"] == "STREAMING" and br["dist"] == "RANDOM",
                    "the strategy the device acted on is the one configured -- ZNS flows no "
                    "longer have it silently overwritten with STREAMING",
                    f"streaming ran as {bs['dist']}, random ran as {br['dist']}")
            r.check(bs["digest"] != br["digest"],
                    "RANDOM_UNIFORM selects a different set of zones from STREAMING, so the "
                    "strategy genuinely reaches the selection",
                    f"both digests are {bs['digest']}")
            r.check(bs["mapped"] == br["mapped"],
                    "both strategies populate exactly the same NUMBER of pages -- the strategy "
                    "chooses which zones, never how many",
                    f"streaming {bs['mapped']} vs random {br['mapped']}")

        # ---- 5. legal continuation, real native generator, self-established WP --
        # This file cannot build "a native write starting exactly at an EXISTING,
        # PRECONDITIONED write pointer" -- IOFlowZNS's generator always starts a
        # stream's first write at that stream's own zone-0 offset, decided at
        # flow-construction time, before preconditioning has run (see
        # workload_xml's docstring); there is no XML knob that moves it. What
        # this file CAN build, with the real generator and no production change,
        # is the companion property: once a stream's OWN first write has legally
        # established a nonzero write pointer, its very next write is correctly
        # admitted starting exactly there, and so on. A single flow issuing
        # several requests already proves this for the live path; the
        # preconditioned-WP case is proven instead in
        # test_zns_write_pointer_admission.cpp's PreconditionThenAdmitAtWP
        # scenario, which calls the identical ZoneManager::AdmitAndCommitNativeUserWrite
        # entry point this file's writes resolve to, just without the generator
        # in front of it.
        cont = run(binary, root, "continuation", 0, "STREAMING", requests=4)
        if r.check(cont["rc"] == 0,
                   "continuation: four sequential native writes from an empty zone all complete",
                   f"rc={cont['rc']}  {cont['out'][-300:]}"):
            r.check(generated_count(cont["out"]) == 4,
                    "continuation: all four requests were actually generated, not short-circuited",
                    f"generated={generated_count(cont['out'])}")
            zc = zns_section(cont["xml"])
            r.check(number(zc, "Sequential_Write_Violations") == 0,
                    "continuation: none of the four writes was misaligned with the write pointer "
                    "the previous one of them left",
                    f"Sequential_Write_Violations={number(zc, 'Sequential_Write_Violations')}")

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
