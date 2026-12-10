#!/usr/bin/env python3
"""Reproduce the preconditioning control matrix: occupancy x ideal-mapping."""
import re, shutil, subprocess, sys, tempfile
from pathlib import Path
import sys as _mqsim_sys
from pathlib import Path as _MqsimPath
_mqsim_sys.path.insert(0, str(_MqsimPath(__file__).resolve().parent.parent / "common"))
from live_exec import run_live_compat  # noqa: E402
REPO = Path(__file__).resolve().parent.parent.parent
BASE_CFG = REPO/"tests/nvme/common/base_ssdconfig.xml"
BASE_WL  = REPO/"tests/nvme/common/base_workload.xml"
BIN = REPO/"MQSim"
root = Path(tempfile.mkdtemp(prefix="precond-"))
print(f"{'occupancy':>10} {'ideal':>6} {'rc':>5} {'ran?':>5}  diagnostic")
try:
    for occ in (0, 5, 20):
        for ideal in ("true", "false"):
            d = root/f"o{occ}_{ideal}"; d.mkdir()
            s = BASE_CFG.read_text()
            s = re.sub(r"<Ideal_Mapping_Table>\w+</Ideal_Mapping_Table>",
                       f"<Ideal_Mapping_Table>{ideal}</Ideal_Mapping_Table>", s)
            s = re.sub(r"<Enabled_Preconditioning>\w+</Enabled_Preconditioning>",
                       "<Enabled_Preconditioning>true</Enabled_Preconditioning>", s)
            (d/"ssdconfig.xml").write_text(s)
            w = BASE_WL.read_text()
            w = re.sub(r"<Initial_Occupancy_Percentage>\d+</Initial_Occupancy_Percentage>",
                       f"<Initial_Occupancy_Percentage>{occ}</Initial_Occupancy_Percentage>", w)
            w = re.sub(r"<Total_Requests_To_Generate>\d+</Total_Requests_To_Generate>",
                       "<Total_Requests_To_Generate>200</Total_Requests_To_Generate>", w)
            (d/"workload.xml").write_text(w)
            try:
                p = run_live_compat([str(BIN), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=180, label=_MqsimPath(__file__).stem)
                rc, out = p.returncode, p.stdout + p.stderr
            except subprocess.TimeoutExpired as e:
                rc, out = "TIMEOUT", "did not terminate within 180 s"
            err = next((l.strip() for l in out.splitlines() if "ERROR" in l or "empty pool" in l), "")
            ran = "yes" if "preconditioning started" in out else "NO"
            print(f"{occ:>9}% {ideal:>6} {str(rc):>5} {ran:>5}  {err[:80]}")
            sys.stdout.flush()
finally:
    shutil.rmtree(root, ignore_errors=True)
