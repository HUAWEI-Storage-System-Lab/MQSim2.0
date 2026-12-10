#!/usr/bin/env python3
"""The reported transfer-time statistic is a real duration, not a sentinel.

N-36.  NVMTransaction::statTransferTime is an accumulator that the PHY does +=
on.  It used to be initialized to INVALID_TIME (UINT64_MAX), a "not set"
sentinel, which broke both paths that touch it:

  WRITE -- the program site adds a double (the NVDDR2 data-in transfer time), so
           the accumulator was promoted to double first.  (double)UINT64_MAX
           rounds UP to exactly 2^64; adding a legitimate duration landed above
           UINT64_MAX; converting back to uint64_t was UNDEFINED BEHAVIOUR.  On
           this toolchain it saturated back to UINT64_MAX, so the sentinel
           survived every accumulation and reached the reported statistic.

  READ  -- the read sites add an integer, which is defined but wraps modulo
           2^64: UINT64_MAX + t == t - 1.  Every read understated its transfer
           time by exactly 1 ns.

The repair initializes the accumulator to zero, which is an accumulator's
identity element.

WHAT THIS TEST OBSERVES.  The defect was invisible to every existing oracle
because it corrupted only reported statistics, and the corrupted value was still
a well-formed integer.  What gave it away is that the number is not physically
possible: an average write transfer time of 1,271,310,319 us against a turnaround
time of 5,001,217 us.  So this test asserts the physical relationship that the
sentinel-derived value violates -- transfer time is part of turnaround time and
cannot exceed it -- plus the exact expected duration.

DERIVATION OF THE EXPECTED VALUE.  On this fixture a single-page write costs

    ProgramCommandTime[1]                            =  361 ns
    NVDDR2 data-in: 4096 B / 1 B width / 2 (DDR) * 1.25 ns = 2560 ns
                                                      -------
                                                        2921 ns

and the reporting getter divides by SIM_TIME_TO_MICROSECONDS_COEFF (1000) with
integer division, so the reported average is 2 us.  Both operands come from the
committed fixture's channel configuration; if that configuration changes this
number must be re-derived deliberately rather than adjusted to match.

THE READ SIDE.  The read correction is exactly 1 ns per transaction, which is
below the microsecond resolution of the reported statistic -- the read cell
therefore reports the same value before and after the fix, and this file can
only assert that it is sane and sentinel-free.  The proof that the read
wraparound is gone is in the unit oracle
tests/unit/test_nvm_transaction_transfer_accumulator, which observes the
accumulator directly (pre-fix: 0 + 290 -> 289; post-fix: 290).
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
FIXTURES = HERE / "fixtures"
BASE_CFG = FIXTURES / "gc_pressure.ssdconfig.xml"
BASE_WL = FIXTURES / "gc_pressure.workload.xml"

REQUESTS = 1                     # the audit established one request is sufficient
EXPECTED_WRITE_TRANSFER_US = 2   # 2921 ns / 1000; see the module docstring

# The value the corrupted statistic took on this fixture, kept so the specific
# regression is named rather than only bounded.
SENTINEL_DERIVED_US = 1271310319


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def field(xml: str, tag: str):
    m = re.search(rf"<{tag}>([^<]*)</{tag}>", xml)
    return m.group(1) if m else None


def attr(xml: str, name: str):
    m = re.search(rf'{name}="(\d+)"', xml)
    return int(m.group(1)) if m else None


def run(binary: Path, root: Path, name: str, read_percentage: int) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    d.joinpath("ssdconfig.xml").write_text(BASE_CFG.read_text())
    wl = BASE_WL.read_text()
    wl = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                f"<Total_Requests_To_Generate>{REQUESTS}</Total_Requests_To_Generate>", wl)
    wl = re.sub(r"<Read_Percentage>\d+</Read_Percentage>",
                f"<Read_Percentage>{read_percentage}</Read_Percentage>", wl)
    d.joinpath("workload.xml").write_text(wl)
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=900, label=f"{_MqsimPath(__file__).stem}:{name}:run")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "xml": ""}
    res = d / "workload_scenario_1.xml"
    return {"rc": rc, "out": out, "xml": res.read_text() if res.exists() else ""}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()

    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-n36-"))
    try:
        # ---- write path: where the undefined conversion happened ------------
        w = run(binary, root, "write", read_percentage=0)
        r.check(w["rc"] == 0, "write cell: the run completes", f"rc={w['rc']}")
        programs = attr(w["xml"], "Issued_UserIO_Flash_Program_Transaction")
        r.check(programs is not None and programs >= 1,
                "write cell: a flash PROGRAM transaction actually reached the PHY, so the "
                "accumulation site under test really executed",
                f"Issued_UserIO_Flash_Program_Transaction={programs}")

        transfer = field(w["xml"], "Average_Write_Transaction_Transfer_Time")
        turnaround = field(w["xml"], "Average_Write_Transaction_Turnaround_Time")
        transfer = int(transfer) if transfer is not None else None
        turnaround = int(turnaround) if turnaround is not None else None

        r.check(transfer == EXPECTED_WRITE_TRANSFER_US,
                f"write cell: average transfer time is exactly {EXPECTED_WRITE_TRANSFER_US} us "
                f"-- 361 ns program command + 2560 ns data-in = 2921 ns, reported in us",
                f"Average_Write_Transaction_Transfer_Time={transfer}")
        r.check(transfer is not None and turnaround is not None and transfer <= turnaround,
                "write cell: transfer time does not exceed turnaround time -- transfer is a "
                "component of turnaround, and the sentinel-derived value violated this by "
                "five orders of magnitude",
                f"transfer={transfer} turnaround={turnaround}")
        r.check(transfer != SENTINEL_DERIVED_US,
                f"write cell: the sentinel-derived statistic ({SENTINEL_DERIVED_US} us) is gone",
                f"Average_Write_Transaction_Transfer_Time={transfer}")

        # ---- read path: defined wraparound, same accumulator -----------------
        rd = run(binary, root, "read", read_percentage=100)
        r.check(rd["rc"] == 0, "read cell: the run completes", f"rc={rd['rc']}")
        reads = attr(rd["xml"], "Issued_UserIO_Flash_Read_Transaction")
        r.check(reads is not None and reads >= 1,
                "read cell: a flash READ transaction actually reached the PHY",
                f"Issued_UserIO_Flash_Read_Transaction={reads}")

        rtransfer = field(rd["xml"], "Average_Read_Transaction_Transfer_Time")
        rturnaround = field(rd["xml"], "Average_Read_Transaction_Turnaround_Time")
        rtransfer = int(rtransfer) if rtransfer is not None else None
        rturnaround = int(rturnaround) if rturnaround is not None else None

        r.check(rtransfer is not None and rtransfer > 0,
                "read cell: average read transfer time is a positive duration",
                f"Average_Read_Transaction_Transfer_Time={rtransfer}")
        r.check(rtransfer is not None and rturnaround is not None and rtransfer <= rturnaround,
                "read cell: read transfer time does not exceed read turnaround time",
                f"transfer={rtransfer} turnaround={rturnaround}")
        r.check(rtransfer != SENTINEL_DERIVED_US,
                "read cell: no sentinel-derived read statistic",
                f"Average_Read_Transaction_Transfer_Time={rtransfer}")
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
