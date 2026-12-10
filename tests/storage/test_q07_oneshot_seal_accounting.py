#!/usr/bin/env python3
"""Q-07: one-shot sealing must invalidate the pages it abandons in the block.

WHAT WENT WRONG.  A one-shot wordline can only be programmed as a whole, so a
write that lands in a wordline which is then never filled causes
`SealOneShotWordline` to advance `Current_page_write_index` to the next wordline
boundary and give up on the pages in between.  Advancing the watermark is
correct.  What was not correct is that the abandoned pages were booked FREE ->
INVALID in the PLANE record only: the block that owns them kept its
`Invalid_page_count` and left their bits clear in `Invalid_page_bitmap`.

Two things followed, and this harness pins both at the system level.

  * The abandoned pages sat below the write index still reporting VALID, while
    nothing ever programmed them, so their flash metadata stayed NO_LPA.  Once
    the block had no program outstanding, garbage collection could select it, and
    the mapping barrier read NO_LPA out of one of those pages and indexed
    `GlobalMappingTable` with it -- a raw array, so undefined behaviour reached
    before the diagnostic that reported it.  That is the failure this fixture
    used to abort with.

  * `AddErasedBlockToPool` returns `block->Invalid_page_count` free pages to the
    plane.  That counter was short by the abandoned count, so every erase of such
    a block leaked those pages out of the free pool permanently.

WHY THESE CELLS.  The abort is not a function of request count alone: it happens
the first time a block carrying an abandoned page is erased, which depends on the
placement handle as well.  On the pre-fix tree handles 0 and 3 abort at 8000
requests while handles 1 and 2 survive to 9000, so a single cell would have
pinned only one arm of the defect.  The matrix below covers each handle on both
sides of its own threshold, and the named cells are the minimal reproducers
recorded with the defect.

The two diagnostics added with the fix -- the invalid-LPA guard in front of the
global mapping table, and the block-versus-plane invalid page invariant -- are
asserted absent rather than merely 'the run passed', so that a future regression
that trips either one is reported here as itself rather than as a silent change.
"""
from __future__ import annotations

import argparse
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

# The geometry test_gc_copies_per_ruh uses: one channel, one chip, one die, two
# planes, which is the smallest shape that still drives the free block pool under
# the GC threshold on this fixture.
GEO = {"Flash_Channel_Count": 1, "Chip_No_Per_Channel": 1,
       "Die_No_Per_Chip": 1, "Plane_No_Per_Die": 2}

# Every diagnostic that means this defect, or one of the guards placed around it,
# has fired.  None of them may appear in a passing run.
FORBIDDEN = (
    ("Inconsistency in the global mapping table",
     "the GC barrier reached the mapping table with a page that was never programmed"),
    ("Invalid LPA",
     "the invalid-LPA guard in front of the global mapping table fired"),
    ("disagrees with the sum over its blocks",
     "a page was invalidated in the plane record but not in the block that owns it"),
    ("ran out of free pages",
     "the plane exhausted its free pages, which is how the seal accounting leak ends"),
)


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def make_config(dst: Path):
    s = BASE_CFG.read_text()
    for k, v in GEO.items():
        s = re.sub(rf"<{k}>\d+</{k}>", f"<{k}>{v}</{k}>", s)
    dst.write_text(s)


def make_workload(dst: Path, handle: int, requests: int):
    w = BASE_WL.read_text()
    w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
               f"<Total_Requests_To_Generate>{requests}</Total_Requests_To_Generate>", w)
    w = re.sub(r"<FDPPlacementHandle>\d+</FDPPlacementHandle>",
               f"<FDPPlacementHandle>{handle}</FDPPlacementHandle>", w)
    for tag, n in (("Channel_IDs", GEO["Flash_Channel_Count"]),
                   ("Chip_IDs", GEO["Chip_No_Per_Channel"]),
                   ("Die_IDs", GEO["Die_No_Per_Chip"]),
                   ("Plane_IDs", GEO["Plane_No_Per_Die"])):
        w = re.sub(rf"<{tag}>[^<]*</{tag}>",
                   f"<{tag}>" + ",".join(str(i) for i in range(n)) + f"</{tag}>", w)
    dst.write_text(w)


def run(binary: Path, root: Path, name: str, handle: int, requests: int) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    make_config(d / "ssdconfig.xml")
    make_workload(d / "workload.xml", handle, requests)
    # stdin must be closed: PRINT_ERROR waits on std::cin.get() before exiting, so
    # a run that hits one would otherwise hang instead of failing.
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3000, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    out = p.stdout + p.stderr
    res = d / "workload_scenario_1.xml"
    xml = res.read_text() if res.exists() else ""
    m = re.search(r"total requests generated:\s*(\d+)\s*total requests serviced:\s*(\d+)", out)
    gc = re.search(r'Total_GC_Executions="(\d+)"', xml)
    return {"rc": p.returncode, "out": out, "xml": xml,
            "generated": int(m.group(1)) if m else -1,
            "serviced": int(m.group(2)) if m else -1,
            "gc": int(gc.group(1)) if gc else 0}


def check_cell(r: Result, res: dict, label: str, requests: int):
    r.check(res["rc"] == 0, f"{label}: the run completes", f"rc={res['rc']}")
    for needle, why in FORBIDDEN:
        r.check(needle not in res["out"], f"{label}: {why}", "")
    r.check(res["generated"] == requests and res["serviced"] == requests,
            f"{label}: every one of the {requests} requests is generated and serviced",
            f"generated {res['generated']}, serviced {res['serviced']}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    a = ap.parse_args()
    binary = Path(a.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="mqsim-q07-"))
    try:
        # The minimal reproducers recorded with the defect. Handle 1 at 8000
        # requests passed and at 8200 did not, so 8200 is the smallest cell of
        # this fixture that reaches the abort.
        for label, handle, requests in (("handle 1 / 8200 requests", 1, 8200),
                                        ("handle 1 / 12000 requests", 1, 12000),
                                        ("handle 0 / 8000 requests", 0, 8000),
                                        ("handle 3 / 8000 requests", 3, 8000)):
            res = run(binary, root, f"repro_h{handle}_{requests}", handle, requests)
            check_cell(r, res, label, requests)

        # Garbage collection has to have actually run, or none of the above says
        # anything: the defect is only reachable once GC erases a block that
        # carries a page the seal abandoned.
        deep = run(binary, root, "gc_depth", 1, 12000)
        r.check(deep["gc"] > 0,
                "the reproducer really does collect garbage, so the GC path that reaches "
                "an abandoned page is exercised",
                f"Total_GC_Executions={deep['gc']}")

        # Every handle, either side of its own pre-fix threshold.
        for handle in (0, 1, 2, 3):
            for requests in (8000, 9000):
                res = run(binary, root, f"m_h{handle}_{requests}", handle, requests)
                check_cell(r, res, f"handle {handle} / {requests} requests", requests)

        # GC migration contract. A migration read legitimately starts with no LPA
        # and learns it from the media on completion, so the property worth
        # asserting is that the write it goes on to submit never carries NO_LPA.
        # That is observable without touching production: such a write would put
        # NO_LPA metadata on a page the block calls valid, and the next barrier
        # over that block trips the invalid-LPA guard. A GC-heavy run that
        # completes with the guard silent is that assertion.
        r.check(deep["rc"] == 0 and deep["gc"] > 0
                and not any(n in deep["out"] for n, _ in FORBIDDEN),
                "GC migration resolves the LPA before submitting its write: a GC-heavy run "
                "completes with no page reaching the mapping path without one",
                f"rc={deep['rc']}, Total_GC_Executions={deep['gc']}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 74)
    for what, _ in r.passed:
        print(f"  PASS   {what}")
    for what, detail in r.failed:
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    print("=" * 74)
    print(f"  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("PASS" if not r.failed else "FAIL"))
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
