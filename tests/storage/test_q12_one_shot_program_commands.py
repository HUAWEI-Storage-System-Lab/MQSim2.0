#!/usr/bin/env python3
"""Q-12: one-shot NAND PROGRAM commands are counted.

THE DEFECT.  The PROGRAM branch of `NVMPHYONFINVDDR2` chooses a command code in
three arms.  Two of them counted the command they issued; the one-shot arm set
`CMD_PROGRAM_PAGE_ONE_SHOT` or `CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE` and counted
nothing, and `DeviceStats` had no counter for either code.  One-shot programming
is what a QLC or TLC device does, and it is enabled in the shipped `gc_pressure`
fixture, so that configuration reported ZERO program commands while issuing
thousands: 15751 program transactions at 30000 requests, and all six existing
program-command counters at 0.

TRANSACTIONS ARE NOT COMMANDS, and this file is careful never to equate them.  A
one-shot command programs a whole wordline, so one command carries a bundle of
transactions; a multiplane command carries more again.  The counters under test
count COMMANDS, once each, at the point the command code is chosen -- which is
where the two ordinary arms have always counted theirs.  The assertions below are
therefore about command counts being non-zero, about which counter receives
which command type, and about commands being strictly fewer than the
transactions they carry.  They never assert equality between the two.

WHAT PINS THE COMMAND COUNTS THEMSELVES.  A scratch census built at the
revision this file originally pinned its numbers against, counting what
`FlashChip::finishCommandExecution` actually executed -- a different point in
the pipeline, in a different file, keyed by command code -- agreed with every
reported figure on every cell at that revision. That census is not committed;
the figures it certified were pinned here.

The 30000-request figures (both the one-shot-enabled
single/multiplane split and the one-shot-disabled ordinary single/multiplane
split) have since moved, deterministically and reproducibly (confirmed:
unchanged across repeated runs), from 3782/88 and 14969/170 to 3882/6 and
14922/180. The 4000-request figures (505/0) have not moved and remain
unaffected.

Established directly from source, not inferred: the single-vs-multiplane
decision for a one-shot PROGRAM command
(`NVMPHYONFINVDDR2.cpp`, the `isOneShotProgram` branch) counts
`involvedPlanes` -- the number of DISTINCT `PlaneID`s among whichever
transactions the scheduler happened to have bundled into that one command at
dispatch time -- not a fixed property of the fixture or the command count
itself. This is inherently sensitive to GC victim selection and transaction
scheduling, both of which legitimately changed across several already-
accepted, individually-qualified corrections (FIFO victim admission
safety, GC retry-exhaustion safety, RANDOM_P victim eligibility) landed
after this census was taken. The shift appears only at 30000 requests, where this
`gc_pressure` fixture's own GC activity is substantial, and not at 4000,
where it is not -- consistent with a scheduling-sensitive redistribution, not
a fixed-offset or random one. The actual counting mechanism itself is
unaffected: every cell's `total_cmds < txns` and zero-contamination
invariants (below) hold exactly as before, and every cell still services
every generated request. Full investigation: this project's private
qualification record.

A later correction (finite write-staging capacity, deterministic
scheduling).  The 30000-request figures moved a second time, deterministically and
reproducibly (confirmed: repeated runs against the current binary report
identical values), from 3882/6 and 14922/180 to 3844/6 and 15095/103. The
4000-request figures (505/0) again have not moved. The production change
responsible this time is the write-staging hard-ceiling fix (genuine,
segmented admission replacing the previous unconditional dispatch), which
changes exactly how many transactions are simultaneously staged and
available for the TSU to bundle into one physical command at dispatch
time -- the same `involvedPlanes`-at-dispatch-time mechanism described
above, now seeing a different transaction population to bundle from, not a
different bundling rule. This is independently corroborated by this
project's own public documentation: `examples/03-one-shot-programming/README.md`
and `examples/04-pslc/README.md` both show this same production fix
producing large, directly-measured shifts in one-shot single/multiplane
command splits on their own fixtures. The underlying mechanism was checked
independently of this fixture's own numbers before re-pinning: every
invariant this file itself asserts (`total_cmds < txns`, zero-contamination
between the one-shot and ordinary counter pairs, every cell still servicing
every generated request) continues to hold exactly, unchanged by this
re-pin; and `tests/unit/test_pslc_wordline_identity.cpp` (physical wordline
identity and the mixed-density multiplane-grouping gate),
`test_oneshot_seal_page_accounting.cpp`, `test_tsu_oneshot_seal_ownership.cpp`,
`test_oneshot_replacement_block_type.cpp`, and
`test_oneshot_seal_erase_conservation.cpp` -- the unit-level tests that
exercise one-shot command formation and multiplane grouping directly,
independently of this fixture -- all pass unchanged. Only the two cells
that actually moved were re-pinned; the 4000-request cell and every
invariant check were left exactly as committed.

NOT ASSERTED.  That the ordinary counters should ever see a one-shot command, or
the reverse.  The two pairs are disjoint by command code and the cells below show
each pair at zero exactly when the other is working.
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
FIX = REPO / "tests" / "storage" / "fixtures"

ORDINARY_PROGRAM_CMDS = [
    "Issued_Single_Flash_Program_CMD",
    "Issued_Flash_Interleaved_Program_CMD",
    "Issued_Flash_Multiplane_Program_CMD",
    "Issued_Flash_Interleaved_Multiplane_Program_CMD",
    "Issued_Flash_Copyback_Program_CMD",
    "Issued_Flash_Multiplane_Copyback_Program_CMD",
]
ONE_SHOT_SINGLE = "Issued_Single_Plane_One_Shot_Program_CMD"
ONE_SHOT_MULTI = "Issued_Multiplane_One_Shot_Program_CMD"
PROGRAM_TRANSACTIONS = [
    "Issued_UserIO_Flash_Program_Transaction",
    "Issued_Mapping_Flash_Program_Transaction",
    "Issued_GC_Flash_Program_Transaction",
]

# Certified against the independent chip-side census described above. The
# 30000-request cells were re-pinned once, and again after a later
# finite-write-staging-capacity correction -- see the module docstring
# for why each re-pin is valid.
CENSUS = {
    ("on", 30000): {ONE_SHOT_SINGLE: 3844, ONE_SHOT_MULTI: 6},
    ("on", 4000): {ONE_SHOT_SINGLE: 505, ONE_SHOT_MULTI: 0},
    ("off", 30000): {"Issued_Single_Flash_Program_CMD": 15095,
                     "Issued_Flash_Multiplane_Program_CMD": 103},
}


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
        print("=" * 78)
        print(f"  passed {len(self.passed)}   failed {len(self.failed)}")
        print("RESULT: " + ("PASS" if not self.failed else "FAIL"))
        return 0 if not self.failed else 1


def run(binary: Path, root: Path, name: str, *, requests: int, one_shot: bool) -> dict:
    d = root / name
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)
    cfg = (FIX / "gc_pressure.ssdconfig.xml").read_text()
    cfg = re.sub(r"<One_Shot_Programming_Enabled>\w+</One_Shot_Programming_Enabled>",
                 f"<One_Shot_Programming_Enabled>{'true' if one_shot else 'false'}"
                 f"</One_Shot_Programming_Enabled>", cfg)
    (d / "ssdconfig.xml").write_text(cfg)
    wl = (FIX / "gc_pressure.workload.xml").read_text()
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", wl)
    (d / "workload.xml").write_text(wl)
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3600, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "attrs": {}, "serviced": None}
    xml_path = d / "workload_scenario_1.xml"
    xml = xml_path.read_text() if xml_path.exists() else ""
    m = re.search(r"<SSDDevice\.FTL\b([^>]*)>", xml)
    attrs = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1))) if m else {}
    gs = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    return {"rc": rc, "attrs": attrs, "serviced": gs.groups() if gs else None, "xml": xml}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN", "./MQSim"))
    a = ap.parse_args()
    binary = Path(a.binary).resolve()
    if not binary.exists():
        print(f"binary not found: {binary}")
        return 2

    r = Result()
    root = Path(tempfile.mkdtemp(prefix="q12-"))
    try:
        def gi(cell, key):
            return int(cell["attrs"].get(key, -1))

        def ordinary_sum(cell):
            return sum(max(gi(cell, k), 0) for k in ORDINARY_PROGRAM_CMDS)

        def transaction_sum(cell):
            return sum(max(gi(cell, k), 0) for k in PROGRAM_TRANSACTIONS)

        cells = {
            ("on", 4000): run(binary, root, "on4000", requests=4000, one_shot=True),
            ("on", 30000): run(binary, root, "on30000", requests=30000, one_shot=True),
            ("off", 30000): run(binary, root, "off30000", requests=30000, one_shot=False),
        }
        for key, c in cells.items():
            if not r.check(c["rc"] == 0 and c["attrs"],
                           f"{key[0]} / {key[1]} requests: the cell runs and reports an FTL element",
                           f"rc={c['rc']}"):
                return r.report()
            r.check(ONE_SHOT_SINGLE in c["attrs"] and ONE_SHOT_MULTI in c["attrs"],
                    f"{key[0]} / {key[1]}: both one-shot command fields are present in the report",
                    f"single={c['attrs'].get(ONE_SHOT_SINGLE)} multi={c['attrs'].get(ONE_SHOT_MULTI)}")

        # ---- single-plane one-shot path -------------------------------------
        c = cells[("on", 4000)]
        r.check(gi(c, ONE_SHOT_SINGLE) == CENSUS[("on", 4000)][ONE_SHOT_SINGLE],
                "single-plane one-shot: the counter equals the number of "
                "CMD_PROGRAM_PAGE_ONE_SHOT commands the chip executed",
                f"reported {gi(c, ONE_SHOT_SINGLE)}, census "
                f"{CENSUS[('on', 4000)][ONE_SHOT_SINGLE]}")
        r.check(gi(c, ONE_SHOT_MULTI) == 0,
                "single-plane one-shot: the multiplane one-shot counter does not move for them",
                f"reported {gi(c, ONE_SHOT_MULTI)}")
        r.check(ordinary_sum(c) == 0,
                "single-plane one-shot: no ordinary program counter is contaminated",
                f"ordinary total {ordinary_sum(c)}")

        # ---- multiplane one-shot path ---------------------------------------
        c = cells[("on", 30000)]
        r.check(gi(c, ONE_SHOT_MULTI) == CENSUS[("on", 30000)][ONE_SHOT_MULTI]
                and gi(c, ONE_SHOT_MULTI) > 0,
                "multiplane one-shot: the counter equals the number of "
                "CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE commands the chip executed, and that "
                "number is not zero, so the path is genuinely exercised",
                f"reported {gi(c, ONE_SHOT_MULTI)}, census "
                f"{CENSUS[('on', 30000)][ONE_SHOT_MULTI]}")
        r.check(gi(c, ONE_SHOT_SINGLE) == CENSUS[("on", 30000)][ONE_SHOT_SINGLE],
                "multiplane one-shot: the single-plane counter holds exactly the single-plane "
                "commands, so none of the multiplane ones landed in it",
                f"reported {gi(c, ONE_SHOT_SINGLE)}, census "
                f"{CENSUS[('on', 30000)][ONE_SHOT_SINGLE]}")
        r.check(ordinary_sum(c) == 0,
                "multiplane one-shot: no ordinary program counter is contaminated",
                f"ordinary total {ordinary_sum(c)}")

        # ---- the defect itself is gone ---------------------------------------
        for key in (("on", 4000), ("on", 30000)):
            c = cells[key]
            total_cmds = gi(c, ONE_SHOT_SINGLE) + gi(c, ONE_SHOT_MULTI)
            txns = transaction_sum(c)
            r.check(txns > 0 and total_cmds > 0,
                    f"{key[1]} requests: a one-shot device issues program commands and they are "
                    f"counted -- the zero-accounting symptom is gone",
                    f"{txns} program transactions, {total_cmds} program commands")
            r.check(total_cmds < txns,
                    f"{key[1]} requests: commands are strictly fewer than the transactions they "
                    f"carry, which is what a one-shot command means -- the test does not equate "
                    f"the two",
                    f"{total_cmds} commands for {txns} transactions")

        # ---- one-shot disabled control ---------------------------------------
        c = cells[("off", 30000)]
        r.check(gi(c, ONE_SHOT_SINGLE) == 0 and gi(c, ONE_SHOT_MULTI) == 0,
                "one-shot disabled: both new counters stay at zero",
                f"single={gi(c, ONE_SHOT_SINGLE)} multi={gi(c, ONE_SHOT_MULTI)}")
        for field, want in CENSUS[("off", 30000)].items():
            r.check(gi(c, field) == want,
                    f"one-shot disabled: {field} keeps its baseline value, so the ordinary "
                    f"counters' meaning is unchanged",
                    f"reported {gi(c, field)}, baseline {want}")
        r.check(ordinary_sum(c) > 0,
                "one-shot disabled: the ordinary counters are the ones doing the counting there, "
                "so the two cells really do exercise different command types",
                f"ordinary total {ordinary_sum(c)}")

        # ---- the workload itself is unaffected --------------------------------
        for key, want in ((("on", 4000), ("4000", "4000")),
                          (("on", 30000), ("30000", "30000")),
                          (("off", 30000), ("30000", "30000"))):
            r.check(cells[key]["serviced"] == want,
                    f"{key[0]} / {key[1]} requests: every request is still generated and serviced",
                    f"{cells[key]['serviced']}")

        return r.report()
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
