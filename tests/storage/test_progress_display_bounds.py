#!/usr/bin/env python3
"""The progress display must not compute a percentage it cannot know.

`IOFlowBase` reports progress as `serviced / total * 100` when `stop_time` is
zero.  `IOFlowKvGen` passes **both** zero: it ends when its generator is
exhausted, which neither number expresses.  The division was therefore
`n / 0.0`, and converting the resulting `inf` to `int` is undefined behaviour.

It was not harmless.  Measured on a tiny KvGen fixture before the fix:

    progress value printed : 2147483647   (INT_MAX)
    times printed          : 1872         (once per completion)

Because the bogus value always compared `>= next_progress_step`, the 5 % throttle
never engaged and a progress bar was emitted on **every** completion.  UBSan
named it exactly:

    IOFlowBase.cpp:502:19: runtime error: inf is outside the range of
    representable values of type 'int'

After the fix the same run prints `0` once.  What a flow with no knowable total
*should* display is a separate question and is deliberately not decided here; the
bar simply keeps the value it was constructed with.

These assertions need no sanitizer: a percentage outside 0..100, or a progress
line per completion, is the defect showing through ordinary stdout.
"""
from __future__ import annotations

import argparse
import importlib.util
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

failures = 0


def check(ok, what, detail=""):
    global failures
    if ok:
        print(f"  PASS   {what}")
    else:
        failures += 1
        print(f"  FAIL   {what}")
        if detail:
            print(f"           {detail}")
    return ok


def load_kv():
    spec = importlib.util.spec_from_file_location("kv_rt", REPO / "tests" / "kv" / "run_tests.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def run(binary: Path, root: Path, name: str, xml: str, ssdconfig: Path) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    shutil.copy(ssdconfig, d / "ssdconfig.xml")
    (d / "workload.xml").write_text(xml)
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=1800, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    pct = [int(m) for m in re.findall(r"\]\s+(-?\d+)% progress", p.stdout)]
    res = d / "workload_scenario_1.xml"
    return {"rc": p.returncode, "pct": pct,
            "xml": res.read_text() if res.exists() else ""}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()
    kv = load_kv()
    root = Path(tempfile.mkdtemp(prefix="mqsim-progress-"))
    try:
        # --- total == 0: IOFlowKvGen, which knows neither a stop time nor a count
        unknown = run(binary, root, "unknown_total",
                      kv.kvgen_xml(limit=1, max_io=1024), kv.SSDCONFIG)
        check(unknown["rc"] == 0, "a flow with no knowable total runs cleanly",
              f"rc={unknown['rc']}")
        check(all(0 <= v <= 100 for v in unknown["pct"]),
              "every printed percentage is within 0..100 — no non-finite conversion",
              f"values seen: {sorted(set(unknown['pct']))[:6]}")
        check(len(unknown["pct"]) <= 21,
              "the bar is not printed once per completion; the 5% throttle still engages",
              f"{len(unknown['pct'])} progress lines")
        check(unknown["xml"] != "", "the run still produces a result document")

        # --- total > 0: the ordinary case must be unaffected
        known = run(binary, root, "known_total",
                    kv.kvsession_xml(), kv.SSDCONFIG)
        check(known["rc"] == 0, "a flow with a known total runs cleanly", f"rc={known['rc']}")
        check(all(0 <= v <= 100 for v in known["pct"]),
              "and its percentages are within 0..100",
              f"values seen: {sorted(set(known['pct']))[:6]}")
        check(known["pct"] == sorted(known["pct"]),
              "and advance monotonically, so a known total still reports real progress",
              f"{known['pct'][:8]}")
        check(len(set(known["pct"])) > 1,
              "a known total reports more than one distinct percentage",
              f"distinct: {sorted(set(known['pct']))[:8]}")
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("=" * 74)
    print("RESULT: " + ("FAIL" if failures else "PASS"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
