#!/usr/bin/env python3
"""FTL::PerformPrecondition must not read an uninitialized LPA.

Stage 6A found the STREAMING branch of `FTL::PerformPrecondition` searching the
preconditioning LPA set with an **uninitialized** key, while the value it wanted
-- `first_lpa_streaming` -- was computed on the line above and never read
anywhere in the file:

    FTL.cpp:682:51: warning: variable 'lpa' is uninitialized when passed as a
    const reference argument here [-Wuninitialized-const-reference]

WHY THIS IS A COMPILE TEST.  The defect sits in Step 4 of preconditioning, the
CMT warm-up.  Step 4 runs only when `Ideal_Mapping_Table` is false, and it is
downstream of Step 3, which on every geometry tried either fails the run or does
not terminate (tracked internally; not reachable from a public checkout's
own test fixtures).
Until those are fixed the branch cannot be reached at run time, so the honest
regression is the diagnostic itself.  It discriminates: the parent commit emits
it, this one does not.

Only `src/ssd/FTL.cpp` is compiled, with the project's own flags and include
path, so the check costs a couple of seconds and names one file.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
MODULES = ["host", "host/IOFlows", "communication", "split_ftl", "nvm_chip",
           "nvm_chip/FlashMemory", "storage_subsystem", "sim", "ssd", "utils",
           "kvgen", "kvgen/moe"]
TARGET = "src/ssd/FTL.cpp"

failures = 0


def check(ok, what, detail=""):
    global failures
    if ok:
        print(f"  PASS  {what}")
    else:
        failures += 1
        print(f"  FAIL  {what}")
        if detail:
            print(f"          {detail}")


def main() -> int:
    print("MQSIM-UNIT-TRIGGER build no_uninitialized_reads")
    cmd = ["g++", "-std=c++17", "-Wall", "-Wextra", "-Wpedantic", "-fsyntax-only"]
    cmd += [f"-I{REPO}/src/{m}" for m in MODULES] + [f"-I{REPO}/src"]
    cmd += [str(REPO / TARGET)]
    r = subprocess.run(cmd, capture_output=True, text=True)

    check(r.returncode == 0, f"{TARGET} compiles", r.stderr[-400:])

    hits = sorted({line.strip() for line in r.stderr.splitlines()
                   if ": warning:" in line and "uninitialized" in line})
    check(not hits,
          f"{TARGET} reports no uninitialized read",
          "\n          ".join(hits[:6]))

    print(f"  (diagnostics scanned: {len(r.stderr.splitlines())} lines)")
    print("RESULT: " + ("FAIL" if failures else "PASS"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
