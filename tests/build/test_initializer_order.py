#!/usr/bin/env python3
"""No constructor's initialiser list may be written out of declaration order.

Stage 6A recorded eleven `-Wreorder-ctor` sites as N-12:

    HostSystem.cpp, IOFlowBase.cpp, IOFlowSynthetic.cpp, IOFlowTraceBased.cpp,
    AddressMappingUnitBase.cpp, FTL.cpp, FlashBlockManagerBase.cpp,
    GCAndWLUnitBase.cpp, HostInterfaceSATA.cpp, NVMTransactionFlash.cpp,
    TSUBase.cpp

WHAT N-12 IS, AND IS NOT.  Members initialise in DECLARATION order whatever the
initialiser list says, so a mismatch is dangerous only when one initialiser READS
another member of the same object: that member may not be initialised yet.  Every
one of the eleven lists was checked, by reading each initialiser and by compiling
each translation unit under -Wuninitialized, and not one initialiser expression
named a member -- all of them are constructor parameters or literals.  Several
parameters shadow the member they initialise (`sharing_mode`, FTL's
`block_no_per_plane`), and in a mem-initialiser's expression the parameter is
what name lookup finds, so those are safe too.

N-12 was therefore a maintainability defect, not a behavioural one, and the
repair reordered initialiser text only -- no declaration moved, no value changed.
The proof is that the binary is byte-identical across the repair: the compiler
was already emitting declaration-order initialisation, so there was nothing for
the reordering to change.

N-12 is NOT the GC/WL builder binding.  Q-11 was once filed as "one site of
N-12"; the N-46 audit proved that wrong -- its mechanism was a builder call-site
arity defect -- and Q-11 is closed by N-46.  Nothing in this check touches it.

WHY A BUILD TEST.  The property is a diagnostic over production translation
units, so it cannot live in tests/unit, which compiles test sources.  The scan
covers every production TU rather than the eleven, because a twelfth site added
later is the same defect.  -fsyntax-only, in parallel; nothing is written and the
build tree is untouched.
"""
from __future__ import annotations

import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
MODULES = ["host", "host/IOFlows", "communication", "split_ftl", "nvm_chip",
           "nvm_chip/FlashMemory", "storage_subsystem", "sim", "ssd", "utils",
           "kvgen", "kvgen/moe"]

# The eleven N-12 sites, named so that a scan which silently stopped covering
# them cannot pass.  This is a floor on coverage, not the scan itself.
N12_SITES = [
    "src/host/HostSystem.cpp",
    "src/host/IOFlows/IOFlowBase.cpp",
    "src/host/IOFlows/IOFlowSynthetic.cpp",
    "src/host/IOFlows/IOFlowTraceBased.cpp",
    "src/ssd/AddressMappingUnitBase.cpp",
    "src/ssd/FTL.cpp",
    "src/ssd/FlashBlockManagerBase.cpp",
    "src/ssd/GCAndWLUnitBase.cpp",
    "src/ssd/HostInterfaceSATA.cpp",
    "src/ssd/NVMTransactionFlash.cpp",
    "src/ssd/TSUBase.cpp",
]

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


def sources():
    found = sorted(p for p in (REPO / "src").glob("*.cpp"))
    for m in MODULES:
        found += sorted((REPO / "src" / m).glob("*.cpp"))
    return found


def scan(path: Path):
    cmd = ["g++", "-std=c++17", "-Wno-everything", "-Wreorder-ctor", "-fsyntax-only",
           "-fno-caret-diagnostics"]
    cmd += [f"-I{REPO}/src/{m}" for m in MODULES] + [f"-I{REPO}/src", str(path)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    hits = [ln.strip() for ln in r.stderr.splitlines() if "[-Wreorder-ctor]" in ln]
    return path, r.returncode, hits


def main() -> int:
    print("MQSIM-UNIT-TRIGGER build initializer_order_matches_declaration_order")
    files = sources()

    with ThreadPoolExecutor(max_workers=8) as pool:
        results = list(pool.map(scan, files))

    scanned = {str(p.relative_to(REPO)) for p, _, _ in results}
    broken = [str(p.relative_to(REPO)) for p, rc, _ in results if rc != 0]
    hits = sorted(h for _, _, hh in results for h in hh)

    # Preservation / non-vacuity: a scan that compiled nothing, or that stopped
    # reaching the recorded sites, would report "no warnings" and mean nothing.
    check(not broken,
          f"all {len(files)} production translation units compile, so the scan is not "
          f"green merely because the compiler gave up",
          ", ".join(broken[:5]))
    missing = [s for s in N12_SITES if s not in scanned]
    check(not missing,
          "every translation unit N-12 was recorded against is still in the scan",
          ", ".join(missing))

    check(not hits,
          "no constructor initialiser list is written out of declaration order",
          "\n          ".join(h.replace(str(REPO) + "/", "") for h in hits[:12]))

    print(f"  (scanned {len(files)} translation units, {len(hits)} reorder sites)")
    print("RESULT: " + ("FAIL" if failures else "PASS"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
