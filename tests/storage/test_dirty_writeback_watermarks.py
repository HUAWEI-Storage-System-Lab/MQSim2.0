#!/usr/bin/env python3
"""Data_Cache_Dirty_Writeback_{Low,High}_Watermark must be finite and satisfy
0 <= Low < High <= 1.

THE GAP THIS CLOSES.  DeviceParameterSet.cpp parsed both watermarks with
std::stod() and no validation at all.  triggerProactiveWriteback() consumes
them as `capacity * watermark` thresholds and only ever starts writeback once
occupancy exceeds the high threshold, stopping once it falls back to the low
threshold -- a model that is only coherent when 0 <= Low < High <= 1.  A
non-finite value (inf/nan from malformed XML), a High above 1, a Low below 0,
or Low >= High all produce a threshold pair that cannot bound writeback
correctly (e.g. Low >= High never stops writeback once started, or a High > 1
threshold can never be reached, effectively disabling proactive writeback
silently).  These are now rejected at parse time instead of surfacing as
silent, wrong runtime behavior.

THE POLICY THIS TEST PINS.
  - Both watermarks must be finite (not NaN or +-inf).
  - 0 <= Low < High <= 1 must hold; equality (Low == High) is rejected too,
    since it collapses the hysteresis band to nothing.
  - The repository's own actual watermark values (0.3 / 0.1, used by every
    committed example and test fixture) and the engine's built-in defaults
    (0.8 / 0.6) must both continue to be accepted unchanged.
"""
from __future__ import annotations

import argparse
import os
import re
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


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        print(f"  {'PASS' if ok else 'FAIL'}  {what}")
        if not ok and detail:
            print(f"          {detail}")
        return ok


def watermark_config(low: str, high: str) -> str:
    s = BASE_CFG.read_text()
    s = re.sub(r"<Data_Cache_Dirty_Writeback_High_Watermark>[^<]*</Data_Cache_Dirty_Writeback_High_Watermark>",
               f"<Data_Cache_Dirty_Writeback_High_Watermark>{high}</Data_Cache_Dirty_Writeback_High_Watermark>", s)
    s = re.sub(r"<Data_Cache_Dirty_Writeback_Low_Watermark>[^<]*</Data_Cache_Dirty_Writeback_Low_Watermark>",
               f"<Data_Cache_Dirty_Writeback_Low_Watermark>{low}</Data_Cache_Dirty_Writeback_Low_Watermark>", s)
    return s


def run(binary: Path, root: Path, name: str, cfg_xml: str) -> dict:
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(cfg_xml)
    (d / "workload.xml").write_text(BASE_WL.read_text())
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=120, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": ""}
    return {"rc": p.returncode, "out": p.stdout + p.stderr}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()

    r = Result()
    with tempfile.TemporaryDirectory(prefix="mqsim-watermark-") as tmp:
        root = Path(tmp)

        # --- Case A: Low >= High is rejected ---
        res = run(binary, root, "A_low_ge_high", watermark_config("0.5", "0.3"))
        r.check(res["rc"] != 0,
               "A: Low (0.5) >= High (0.3) is rejected",
               f"rc={res['rc']}")
        r.check("Low_Watermark" in res["out"] and "High_Watermark" in res["out"],
               "A: the rejection names both watermark parameters",
               res["out"][-400:])

        # --- Case A2: Low == High is rejected (collapsed band) ---
        res = run(binary, root, "A2_low_eq_high", watermark_config("0.4", "0.4"))
        r.check(res["rc"] != 0,
               "A2: Low == High (0.4 == 0.4) is rejected",
               f"rc={res['rc']}")

        # --- Case B: High > 1 is rejected ---
        res = run(binary, root, "B_high_over_one", watermark_config("0.1", "1.5"))
        r.check(res["rc"] != 0,
               "B: High (1.5) > 1 is rejected",
               f"rc={res['rc']}")

        # --- Case C: Low < 0 is rejected ---
        res = run(binary, root, "C_low_below_zero", watermark_config("-0.2", "0.8"))
        r.check(res["rc"] != 0,
               "C: Low (-0.2) < 0 is rejected",
               f"rc={res['rc']}")

        # --- Case D: non-finite High (NaN) is rejected ---
        res = run(binary, root, "D_nan_high", watermark_config("0.1", "nan"))
        r.check(res["rc"] != 0,
               "D: a non-finite High_Watermark ('nan') is rejected",
               f"rc={res['rc']}")
        r.check("finite" in res["out"],
               "D: the rejection explains the finiteness requirement",
               res["out"][-400:])

        # --- Case E: non-finite Low (inf) is rejected ---
        res = run(binary, root, "E_inf_low", watermark_config("inf", "0.8"))
        r.check(res["rc"] != 0,
               "E: a non-finite Low_Watermark ('inf') is rejected",
               f"rc={res['rc']}")

        # --- Case F: the repository's own actual values (0.3 / 0.1) still work ---
        res = run(binary, root, "F_repo_values", watermark_config("0.1", "0.3"))
        r.check(res["rc"] == 0,
               "F: the repository's own watermark values (Low=0.1, High=0.3) are accepted",
               f"rc={res['rc']}\n{res['out'][-600:]}")
        r.check("total requests serviced:2000" in res["out"],
               "F: the run completes and services all requests",
               res["out"][-400:])

        # --- Case G: the engine's built-in default values (0.8 / 0.6) still work ---
        res = run(binary, root, "G_engine_defaults", watermark_config("0.6", "0.8"))
        r.check(res["rc"] == 0,
               "G: the engine's default watermark values (Low=0.6, High=0.8) are accepted",
               f"rc={res['rc']}\n{res['out'][-600:]}")

    print(f"\n{'='*70}\n  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT: " + ("PASS" if not r.failed else "FAIL"))
    return 0 if not r.failed else 1


if __name__ == "__main__":
    sys.exit(main())
