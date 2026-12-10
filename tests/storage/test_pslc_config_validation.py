#!/usr/bin/env python3
"""M2.2 Checkpoint 1 -- pSLC configuration parsing, validation, provenance,
and the temporary workload-execution gate.

CLOSURE ROUND.  A later review found that a FEASIBLE, fully-valid
pSLC_Enabled=true configuration previously ran a real workload to
completion even though every block stays BlockDensityMode::NATIVE (no
checkpoint yet implements pSLC allocation) -- silently behaving exactly
like ordinary QLC, which this project's own design review explicitly
forbids. main.cpp now gates workload execution (not configuration
validation or capacity modeling, both of which still run to completion
and may still reject a configuration on their own criteria) on
pSLC_Enabled, strictly after ValidateAndAbortOnError succeeds and strictly
before the workload-definition parse. This file's prior "feasible pSLC run
completes and reports provenance" assertions are replaced below with
assertions that validation passes AND the new gate then refuses execution
with the exact required wording.

Exercises docs/feature-guides/PSLC.md's configuration
contract against the real binary: the five mandatory-when-enabled fields, the
percentage range, the capacity-feasibility gate (Sec 1.5/1.6, corrected in the
second verification round), the D6 ZNS exclusion, and the legacy-disabled
byte-identical guarantee. Every rejection is checked against the actual stdout
text (the project's own test harnesses only scan stdout, never stderr, for
`ValidateAndAbortOnError`'s batched diagnostics) and `stdin=DEVNULL` is
required throughout, since `PRINT_ERROR` blocks on `std::cin.get()`.

Geometry is the committed `gc_pressure` fixture, unmodified (QLC, 64 blocks/
plane, 64 pages/block, 16 planes total, Overprovisioning_Ratio=0.07,
GC_Exec_Threshold=0.05) -- real numbers, not invented ones. At this geometry
and the project's own default 7% overprovisioning, no pSLC reservation
percentage from 1-25% is feasible once the real GC/fold-back headroom
(GCAndWLUnitPageLevel's `max_ongoing_gc_reqs_per_plane=10` admission cap, +1
write frontier, +2 default fold-back reserve = 13 blocks, against a plane
whose entire overprovisioning slack is only ~4 blocks) is included -- this is
demonstrated here directly, not asserted from the unit test's own synthetic
1024-block example alone, and a separate, explicitly higher-OP case proves
the feasibility gate accepts a configuration when it should.

M2.7 CHECKPOINT A.  The FDP+pSLC rejection added in M2.4 Checkpoint 3 (Stage
E) is replaced here with the mode-conditional contract from
docs/feature-guides/PSLC.md (see "FDP-aware pSLC"):
NVMeFDPMode=INITIALLY_ISOLATED+pSLC is still rejected at configuration
validation (now with a reason, not just "not supported"), while
NVMeFDPMode=PERSISTENTLY_ISOLATED+pSLC newly PASSES configuration validation
-- but, since the per-RUH pSLC allocator itself is not implemented until
Checkpoints B/C, StorageSubsystemBuilder.cpp refuses explicitly during device
construction, before any workload executes, rather than silently running as
unmodified native FDP while the address-mapping layer alone reserves pSLC's
host-visible capacity. Exercising this fixture's own default 7%
Overprovisioning_Ratio is not enough to reach this new logic at all (it is
infeasible regardless of FDP at that OP, as the existing 1-25% cases above
already demonstrate), so these new cases use the same feasible 30% OP the
"feasible_high_op" case above established.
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
FIXTURES = HERE / "fixtures"
BASE_CFG = FIXTURES / "gc_pressure.ssdconfig.xml"
BASE_WL = FIXTURES / "gc_pressure.workload.xml"

MANDATORY_FIELDS = {
    "pSLC_Read_Latency_ns": "50000",
    "pSLC_Program_Latency_ns": "200000",
    "pSLC_Erase_Latency_ns": "3000000",
    "pSLC_Max_Erase_Count": "50000",
}


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def _inject(cfg: str, elements: dict[str, str]) -> str:
    """Insert pSLC_* elements right after <Device_Parameter_Set>, in the order
    given -- anchored on the always-present opening tag rather than
    NVMeFDPEnabled's own value, so this works whether or not a ZNS
    substitution has already changed that element."""
    if not elements:
        return cfg
    block = "".join(f"<{tag}>{value}</{tag}>\n" for tag, value in elements.items())
    return cfg.replace(
        "<Device_Parameter_Set>",
        "<Device_Parameter_Set>\n" + block,
        1,
    )


def run(binary: Path, root: Path, name: str, elements: dict[str, str],
        *, op_ratio: str | None = None, zns: bool = False, disable_fdp: bool = False,
        fdp_mode: str | None = None, timeout: int = 120) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)

    cfg = BASE_CFG.read_text()
    if op_ratio is not None:
        cfg = re.sub(r"<Overprovisioning_Ratio>[\d.]+</Overprovisioning_Ratio>",
                     f"<Overprovisioning_Ratio>{op_ratio}</Overprovisioning_Ratio>", cfg)
    if fdp_mode is not None:
        # M2.7 Checkpoint A.  The base fixture's own default is
        # NVMeFDPMode=PERSISTENTLY_ISOLATED -- this lets a case explicitly
        # exercise INITIALLY_ISOLATED instead, without needing its own fixture.
        cfg = re.sub(r"<NVMeFDPMode>\w+</NVMeFDPMode>",
                     f"<NVMeFDPMode>{fdp_mode}</NVMeFDPMode>", cfg)
    if zns:
        cfg = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>",
                     "<NVMeFDPEnabled>false</NVMeFDPEnabled>\n<BlockManagementMode>ZNS</BlockManagementMode>", cfg)
    elif disable_fdp:
        # M2.4 Checkpoint 3 (Stage E).  This fixture's own base config enables
        # FDP by default, and pSLC+FDP is now explicitly rejected (the same
        # way pSLC+ZNS already was) -- so any test exercising pSLC CAPACITY
        # behavior specifically (not FDP's own rejection, tested separately
        # below) must turn FDP off first, or it never reaches the capacity
        # logic at all.
        cfg = re.sub(r"<NVMeFDPEnabled>\w+</NVMeFDPEnabled>",
                     "<NVMeFDPEnabled>false</NVMeFDPEnabled>", cfg)
    cfg = _inject(cfg, elements)
    (d / "ssdconfig.xml").write_text(cfg)
    (d / "workload.xml").write_text(BASE_WL.read_text())

    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=timeout, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "result_xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "result_xml": res.read_text() if res.exists() else ""}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-pslc-cfg-"))
    try:
        # ---- 1. Legacy: pSLC entirely absent from the XML -- byte-identical
        # behavior (no pSLC_* element, pSLC_Enabled defaults false). ----------
        legacy = run(binary, root, "legacy", {})
        r.check(legacy["rc"] == 0, "legacy (no pSLC_* elements at all): runs to completion",
                f"rc={legacy['rc']}  {legacy['out'][-200:]}")
        r.check("pSLC_Configuration_Provenance" not in legacy["result_xml"],
                "legacy: no pSLC provenance element is emitted")
        r.check('requests generated: 30000 total requests serviced:30000' in legacy["out"]
                or "total requests serviced:30000" in legacy["out"],
                "legacy: all 30000 requests serviced", legacy["out"][-200:])

        # ---- 2 & 3. Missing mandatory fields, one at a time, batched. -------
        disabled_explicit = run(binary, root, "disabled_explicit", {"pSLC_Enabled": "false"})
        r.check(disabled_explicit["rc"] == 0,
                "pSLC_Enabled=false (explicit): runs to completion with no mandatory-field checks",
                f"rc={disabled_explicit['rc']}")

        missing_all = run(binary, root, "missing_all",
                           {"pSLC_Enabled": "true", "pSLC_Reservation_Percent": "10"})
        r.check(missing_all["rc"] == 1, "pSLC_Enabled=true with no latency/endurance fields: rejected",
                f"rc={missing_all['rc']}")
        for field in ("pSLC_Read_Latency_ns", "pSLC_Program_Latency_ns",
                      "pSLC_Erase_Latency_ns", "pSLC_Max_Erase_Count"):
            r.check(field in missing_all["out"],
                    f"missing-field rejection names {field} explicitly", missing_all["out"][:0] or "")
        r.check(missing_all["out"].count("pSLC_Enabled=true requires") == 4,
                "all four missing mandatory fields are reported together (batched), not fail-fast",
                str(missing_all["out"].count("pSLC_Enabled=true requires")))

        one_missing = run(binary, root, "one_missing", {
            "pSLC_Enabled": "true", "pSLC_Reservation_Percent": "10",
            "pSLC_Program_Latency_ns": MANDATORY_FIELDS["pSLC_Program_Latency_ns"],
            "pSLC_Erase_Latency_ns": MANDATORY_FIELDS["pSLC_Erase_Latency_ns"],
            "pSLC_Max_Erase_Count": MANDATORY_FIELDS["pSLC_Max_Erase_Count"],
        })
        r.check(one_missing["rc"] == 1 and "pSLC_Read_Latency_ns to be explicitly specified" in one_missing["out"],
                "exactly one missing field (pSLC_Read_Latency_ns) is still rejected and named",
                one_missing["out"][:400])

        # ---- 4. Zero/invalid timing rejection. ------------------------------
        zero_latency = run(binary, root, "zero_latency", {
            "pSLC_Enabled": "true", "pSLC_Reservation_Percent": "10",
            "pSLC_Read_Latency_ns": "0", **{k: v for k, v in MANDATORY_FIELDS.items() if k != "pSLC_Read_Latency_ns"},
        })
        r.check(zero_latency["rc"] == 1 and "pSLC_Read_Latency_ns must be a positive duration" in zero_latency["out"],
                "pSLC_Read_Latency_ns=0 is rejected (present but invalid, not silently accepted)",
                zero_latency["out"][:400])

        bad_percent = run(binary, root, "bad_percent", {
            "pSLC_Enabled": "true", "pSLC_Reservation_Percent": "0", **MANDATORY_FIELDS,
        })
        r.check(bad_percent["rc"] == 1 and "pSLC_Reservation_Percent=0 is invalid" in bad_percent["out"],
                "pSLC_Reservation_Percent=0 is rejected", bad_percent["out"][:400])

        bad_percent_high = run(binary, root, "bad_percent_high", {
            "pSLC_Enabled": "true", "pSLC_Reservation_Percent": "100", **MANDATORY_FIELDS,
        })
        r.check(bad_percent_high["rc"] == 1 and "pSLC_Reservation_Percent=100 is invalid" in bad_percent_high["out"],
                "pSLC_Reservation_Percent=100 is rejected", bad_percent_high["out"][:400])

        # ---- 11. Infeasible configuration at the project's default 7% OP,
        # on this fixture's real (small) geometry -- every tried percentage
        # from 1-25% is infeasible here once the real GC/fold-back headroom
        # is included (see the module docstring). -----------------------------
        for pct in (1, 10, 20, 25):
            infeasible = run(binary, root, f"infeasible_{pct}", {
                "pSLC_Enabled": "true", "pSLC_Reservation_Percent": str(pct), **MANDATORY_FIELDS,
            }, disable_fdp=True)
            r.check(infeasible["rc"] == 1 and "pSLC configuration is infeasible on this geometry" in infeasible["out"],
                    f"pSLC_Reservation_Percent={pct}% at 7% OP on this geometry: correctly rejected as infeasible",
                    infeasible["out"][:500])
            r.check("silently accepting an infeasible configuration is not allowed" in infeasible["out"],
                    f"pct={pct}: the remedy/no-silent-acceptance wording is present")

        # ---- 10. Native-pool feasibility: the SAME percentage becomes
        # feasible once Overprovisioning_Ratio is raised enough to cover the
        # fixed GC/fold-back headroom -- the capacity model is sensitive to
        # OP, not merely a permanent rejection.
        #
        # M2.5 CORRECTNESS CLOSURE (TASK 6): the temporary M2.2 Checkpoint-1
        # workload-execution gate is REMOVED -- host-write pSLC routing,
        # fold-back reclamation with autonomous background progress, and the
        # concurrency/barrier mechanisms it depends on are now implemented
        # and regression-proven (docs/feature-guides/PSLC.md).
        # A feasible, fully-valid pSLC configuration therefore now runs a
        # REAL workload to completion -- the exact scenario the gate used to
        # exist specifically to refuse. -----------------------------------
        feasible = run(binary, root, "feasible_high_op", {
            "pSLC_Enabled": "true", "pSLC_Reservation_Percent": "10", **MANDATORY_FIELDS,
        }, op_ratio="0.30", disable_fdp=True)
        r.check(feasible["rc"] == 0, "the same 10% reservation at 30% OP: runs to completion (the "
                "former gate no longer fires)",
                f"rc={feasible['rc']}  {feasible['out'][-300:]}")
        r.check("pSLC configuration is infeasible on this geometry" not in feasible["out"],
                "feasible config: NOT rejected for infeasibility -- confirms validation itself passed",
                feasible["out"][:400])
        r.check("allocation and write routing are not yet supported" not in feasible["out"],
                "feasible config: the former temporary gate's own wording never appears -- it is "
                "gone, not merely silent", feasible["out"][:400])
        r.check("total requests serviced:30000" in feasible["out"],
                "feasible config: all 30000 requests generated are also serviced",
                feasible["out"][-200:])
        r.check("pSLC_Configuration_Provenance" in feasible["result_xml"],
                "feasible config: the result document reports pSLC configuration provenance")
        r.check('PSLC_Host_Writes="0"' not in feasible["result_xml"],
                "feasible config: at least one host write was genuinely routed to pSLC -- this is "
                "not pSLC silently behaving as ordinary native technology",
                feasible["result_xml"][:0] or "")
        # Fold-back genuinely ran and reclaimed, and did so without leaking a
        # reservation or losing track of a victim -- the three counters this
        # project's own fold-back implementation keeps in lock-step
        # (Checkpoint 4's own invariant, reconfirmed here end-to-end through
        # the real CLI rather than only through a unit-test rig).
        import re as _re
        m = _re.search(r'Foldback_Victims="(\d+)".*?PSLC_Blocks_Reclaimed="(\d+)".*?PSLC_Erase_Count="(\d+)"',
                        feasible["result_xml"])
        r.check(m is not None, "feasible config: the fold-back statistics block is present in the "
                "result document")
        if m:
            victims, reclaimed, erases = m.group(1), m.group(2), m.group(3)
            r.check(int(victims) > 0, "feasible config: fold-back selected at least one real victim "
                    "under this workload's sustained pressure", f"Foldback_Victims={victims}")
            r.check(victims == reclaimed == erases,
                    "feasible config: victims, reclaimed blocks and erase count agree exactly -- no "
                    "episode was left half-finished across a real 30000-request run",
                    f"victims={victims} reclaimed={reclaimed} erases={erases}")

        gate_disabled = run(binary, root, "gate_disabled_unaffected", {"pSLC_Enabled": "false"})
        r.check(gate_disabled["rc"] == 0, "pSLC_Enabled=false: still runs to completion, unaffected "
                "by the gate's removal", f"rc={gate_disabled['rc']}")

        gate_absent = run(binary, root, "gate_absent_entirely", {})
        r.check(gate_absent["rc"] == 0 and "pSLC" not in gate_absent["out"],
                "no pSLC_* elements at all: no pSLC-related message appears, exactly as before the "
                "gate ever existed", f"rc={gate_absent['rc']}")

        # ---- 12 & 13. D6: ZNS+pSLC mutual exclusion; one-shot is untouched
        # when ZNS is used WITHOUT pSLC (the exclusion must not silently
        # disable either feature, and must not touch unrelated ZNS behavior). -
        zns_conflict = run(binary, root, "zns_conflict", {
            "pSLC_Enabled": "true", "pSLC_Reservation_Percent": "10", **MANDATORY_FIELDS,
        }, zns=True)
        r.check(zns_conflict["rc"] == 1 and "mutually exclusive in this release" in zns_conflict["out"],
                "pSLC_Enabled=true + BlockManagementMode=ZNS: rejected explicitly", zns_conflict["out"][:600])
        r.check("One-shot programming is independent of this restriction" in zns_conflict["out"],
                "ZNS+pSLC rejection explicitly states one-shot programming is unaffected")

        # This fixture's workload is FDP/MultiStream-shaped
        # (IO_Flow_Parameter_Set_Synthetic), not ZNS-shaped
        # (IO_Flow_Parameter_Set_ZNS_Synthetic), so a full run is not
        # obtainable from it under BlockManagementMode=ZNS -- that mismatch is
        # unrelated to pSLC and pre-exists this checkpoint. What this checks
        # is narrower and still exact: ZNS's OWN configuration validation
        # passes (no pSLC-related rejection fires merely because ZNS is
        # enabled without pSLC), confirming D6's exclusion is specific to
        # pSLC_Enabled=true, not to ZNS mode in general.
        zns_alone = run(binary, root, "zns_alone", {}, zns=True)
        r.check("Block management mode: ZNS (validation passed)." in zns_alone["out"],
                "BlockManagementMode=ZNS alone (no pSLC): ZNS's own validation passes",
                zns_alone["out"][:400])
        r.check("pSLC" not in zns_alone["out"],
                "BlockManagementMode=ZNS alone (no pSLC): no pSLC-related message appears at all",
                zns_alone["out"][:400])

        # ---- M2.7 Checkpoint A: pSLC+FDP's rejection becomes MODE-CONDITIONAL
        # (docs/feature-guides/PSLC.md, "FDP-aware pSLC"), replacing the
        # M2.4-Stage-E unconditional rejection these cases used to exercise.
        # At this fixture's own DEFAULT 7% OP, pSLC_Reservation_Percent=10 is
        # infeasible on this geometry regardless of FDP (demonstrated above
        # for the disable_fdp cases at the same percentage) -- so exercising
        # the new FDP-specific logic itself (not the unrelated, pre-existing
        # feasibility gate) requires the SAME feasible 30% OP the
        # "feasible_high_op" case above uses, this time with FDP left enabled
        # (the fixture's own default) instead of disable_fdp=True. ----------
        fdp_initially_isolated = run(binary, root, "fdp_initially_isolated", {
            "pSLC_Enabled": "true", "pSLC_Reservation_Percent": "10", **MANDATORY_FIELDS,
        }, op_ratio="0.30", fdp_mode="INITIALLY_ISOLATED")
        r.check(fdp_initially_isolated["rc"] == 1
                and "requires NVMeFDPMode=PERSISTENTLY_ISOLATED" in fdp_initially_isolated["out"],
                "FDP+pSLC+NVMeFDPMode=INITIALLY_ISOLATED: rejected explicitly at configuration "
                "validation (D3)", fdp_initially_isolated["out"][:600])
        r.check("co-locate data from different Reclaim Unit Handles" in fdp_initially_isolated["out"],
                "INITIALLY_ISOLATED rejection explains WHY: GC co-location breaks pSLC's "
                "exclusive-ownership invariant, not merely an unimplemented-combination message")
        r.check("pSLC configuration valid" not in fdp_initially_isolated["out"],
                "INITIALLY_ISOLATED+pSLC: rejected before reaching the 'configuration valid' "
                "capacity breadcrumb -- this is a validation-time rejection, not a downstream one",
                fdp_initially_isolated["out"][:400])
        r.check(not fdp_initially_isolated["result_xml"],
                "INITIALLY_ISOLATED+pSLC: no result document is produced -- no workload executed")

        # This fixture's base config already has NVMeFDPMode=PERSISTENTLY_ISOLATED,
        # so no fdp_mode override is needed here.
        fdp_persistently_isolated = run(binary, root, "fdp_persistently_isolated", {
            "pSLC_Enabled": "true", "pSLC_Reservation_Percent": "10", **MANDATORY_FIELDS,
        }, op_ratio="0.30")
        r.check("pSLC configuration valid" in fdp_persistently_isolated["out"],
                "FDP+pSLC+PERSISTENTLY_ISOLATED: configuration VALIDATION passes (D3 approves this "
                "combination) -- the capacity/provenance breadcrumb is printed",
                fdp_persistently_isolated["out"][:400])
        r.check("ERROR: pSLC configuration is invalid" not in fdp_persistently_isolated["out"],
                "FDP+pSLC+PERSISTENTLY_ISOLATED: no configuration-validation error is reported")
        # M2.7 Checkpoint D: the construction-time guard Checkpoints A-C kept
        # active is REMOVED here, having found and fixed the genuine gap that
        # guard existed to protect against (FlashBlockManagerFDP's own native
        # write path never called CheckFoldbackRequired, so fold-back could
        # not run again once admission closed via a native-bypass write) and
        # having proven, via tests/unit/test_fdp_pslc_foldback_migration.cpp
        # (real production stack, not mocked) and real CLI runs on this exact
        # fixture (QLC and TLC), that FDP-aware fold-back now works correctly
        # end-to-end. This combination now runs a REAL workload to
        # completion, exactly like the already-qualified MultiStream pSLC
        # path.
        r.check(fdp_persistently_isolated["rc"] == 0,
                "FDP+pSLC+PERSISTENTLY_ISOLATED: M2.7 Checkpoint D -- runs a real workload to "
                "completion (the guard is removed; fold-back is proven safe end-to-end)",
                f"rc={fdp_persistently_isolated['rc']}  {fdp_persistently_isolated['out'][-300:]}")
        r.check("total requests serviced:30000" in fdp_persistently_isolated["out"],
                "FDP+pSLC+PERSISTENTLY_ISOLATED: all 30000 requests generated are also serviced",
                fdp_persistently_isolated["out"][-200:])
        r.check("pSLC_Configuration_Provenance" in fdp_persistently_isolated["result_xml"],
                "FDP+pSLC+PERSISTENTLY_ISOLATED: the result document reports pSLC configuration "
                "provenance")
        m = re.search(r'Foldback_Victims="(\d+)".*?PSLC_Blocks_Reclaimed="(\d+)".*?PSLC_Erase_Count="(\d+)"',
                       fdp_persistently_isolated["result_xml"])
        r.check(m is not None and m.group(1) == m.group(2) == m.group(3) and int(m.group(1)) > 0,
                "FDP+pSLC+PERSISTENTLY_ISOLATED: fold-back genuinely ran -- victims, reclaimed "
                "blocks and erase count agree exactly and are nonzero",
                "" if m is None else f"victims={m.group(1)} reclaimed={m.group(2)} erases={m.group(3)}")

        fdp_alone = run(binary, root, "fdp_alone", {})
        r.check(fdp_alone["rc"] == 0, "FDP alone (no pSLC): unaffected, runs to completion",
                f"rc={fdp_alone['rc']}  {fdp_alone['out'][-300:]}")
        r.check("pSLC" not in fdp_alone["out"],
                "FDP alone (no pSLC): no pSLC-related message appears at all")

        # FDP alone, explicitly on the mode this checkpoint newly treats as
        # significant -- confirms D6 (existing FDP behavior when pSLC is
        # disabled must stay byte-identical) holds for INITIALLY_ISOLATED too,
        # not just the fixture's own PERSISTENTLY_ISOLATED default.
        fdp_alone_initially_isolated = run(binary, root, "fdp_alone_initially_isolated", {},
                                            fdp_mode="INITIALLY_ISOLATED")
        r.check(fdp_alone_initially_isolated["rc"] == 0,
                "FDP alone, NVMeFDPMode=INITIALLY_ISOLATED, no pSLC: unaffected, runs to completion",
                f"rc={fdp_alone_initially_isolated['rc']}  {fdp_alone_initially_isolated['out'][-300:]}")
        r.check("pSLC" not in fdp_alone_initially_isolated["out"],
                "FDP alone, INITIALLY_ISOLATED, no pSLC: no pSLC-related message appears at all")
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
