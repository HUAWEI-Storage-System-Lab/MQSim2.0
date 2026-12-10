#!/usr/bin/env python3
"""N-17 mechanism: does Step 1 hang exactly when occupancy >= working set?

Step 1 loops `while lpa_set.size() < ratio * available_logical_pages`, and the
set only grows on a DISTINCT LPA.  A flow whose Working_Set_Percentage is W can
never produce more than W% of the logical pages, so any requested occupancy at
or above W must spin forever.  Prediction: 9/10 terminates, 11/10 and 20/10 hang,
and 20/50 terminates again -- the same occupancy, now below its working set.
"""
import re, shutil, subprocess, sys, tempfile
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402
REPO = Path(__file__).resolve().parent.parent.parent
root = Path(tempfile.mkdtemp(prefix="n17-"))
print(f"{'occupancy':>10} {'workingset':>11} {'rc':>8}  outcome")
try:
    for occ, ws in ((9, 10), (11, 10), (20, 10), (20, 50), (40, 50)):
        d = root/f"o{occ}w{ws}"; d.mkdir()
        s = (REPO/"tests/nvme/common/base_ssdconfig.xml").read_text()
        s = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                   "<Enabled_Preconditioning>true</Enabled_Preconditioning>", s)
        (d/"ssdconfig.xml").write_text(s)
        w = (REPO/"tests/nvme/common/base_workload.xml").read_text()
        w = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                   f"<Initial_Occupancy_Percentage>{occ}</Initial_Occupancy_Percentage>", w)
        w = re.sub(r"<Working_Set_Percentage>\d+</Working_Set_Percentage>",
                   f"<Working_Set_Percentage>{ws}</Working_Set_Percentage>", w)
        w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                   "<Total_Requests_To_Generate>200</Total_Requests_To_Generate>", w)
        (d/"workload.xml").write_text(w)
        try:
            p = run_live_compat([str(REPO/"MQSim"), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=200, label=_MqsimPath(__file__).stem)
            out = p.stdout + p.stderr
            err = next((l.strip() for l in out.splitlines() if "ERROR" in l), "")
            note = err[:60] or "completed"
            rc = p.returncode
        except subprocess.TimeoutExpired:
            rc, note = "TIMEOUT", "did not terminate within 200 s"
        print(f"{occ:>9}% {ws:>10}% {str(rc):>8}  {note}")
        sys.stdout.flush()
finally:
    shutil.rmtree(root, ignore_errors=True)
