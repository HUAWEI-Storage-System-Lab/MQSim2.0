#!/usr/bin/env python3
"""P2.0 seed audit Fix 2: IOFlowSynthetic's read_ratio parameter-shadowing bug.

IOFlowSynthetic's constructor meant to turn Read_Percentage=0 into a sentinel
(this->read_ratio = -1.0) so request generation never draws a READ. Its body
wrote `read_ratio = -1.0;` with no `this->` -- inside the constructor body the
unqualified name resolves to the constructor PARAMETER, which the member-
initializer-list had already copied into this->read_ratio, so the assignment
updated a local about to go out of scope and this->read_ratio stayed 0.0.

The consumption site (IOFlowSynthetic.cpp) compares with <=, against a
continuous draw in [0,1): this->read_ratio == 0.0 and == -1.0 are observably
different only on the exact-0.0 draw (astronomically unlikely), so the bug
was real but had no practical effect through this harness's sample sizes --
confirmed by the 0% case below requiring the full generated population to
be WRITE, same as it already was, across thousands of draws.

This test drives the real simulator binary end to end -- not a unit test
against the constructor in isolation -- and reads back the actual generated
per-request type sequence via Enable_PerRequest_Logging, exactly as the P2.0
seed audit's own Phase 2 harness did.
"""
from __future__ import annotations

import argparse
import hashlib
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

REPO = Path(__file__).resolve().parent.parent.parent
BASE_CFG = REPO / "tests/nvme/common/base_ssdconfig.xml"
BASE_WL = REPO / "tests/nvme/common/base_workload.xml"


def set_per_request_logging(cfg: str) -> str:
    if "<Enable_PerRequest_Logging>" in cfg:
        return re.sub(r"<Enable_PerRequest_Logging>\w+</Enable_PerRequest_Logging>",
                       "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>", cfg)
    return re.sub(r"(<Enable_ResponseTime_Logging>\w+</Enable_ResponseTime_Logging>)",
                  r"\1\n\t\t\t <Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>",
                  cfg, count=1)


def set_read_percentage(wl: str, pct: int) -> str:
    return re.sub(r"<Read_Percentage>\d+</Read_Percentage>",
                  f"<Read_Percentage>{pct}</Read_Percentage>", wl)


def set_seed(cfg_or_wl: str, seed: int) -> str:
    return re.sub(r"<Seed>\d+</Seed>", f"<Seed>{seed}</Seed>", cfg_or_wl, count=1)


def run(binary: Path, root: Path, name: str, cfg: str, wl: str):
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    (d / "ssdconfig.xml").write_text(cfg)
    (d / "workload.xml").write_text(wl)
    p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=180, label=f"{_MqsimPath(__file__).stem}:{name}:run")
    matches = list(d.glob("*.flow0.requests.csv"))
    req_text = matches[0].read_text() if matches else None
    res = d / "workload_scenario_1.xml"
    xml_sha = hashlib.sha256(res.read_bytes()).hexdigest() if res.exists() else None
    return p.returncode, req_text, xml_sha


def types_of(req_text: str):
    rows = req_text.splitlines()[1:]
    return [r.split(",")[7] for r in rows if r.strip()]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()

    base_cfg = set_per_request_logging(BASE_CFG.read_text())
    base_wl = BASE_WL.read_text()

    failures = []
    root = Path(tempfile.mkdtemp(prefix="p2-readratio-"))

    # ---- 0% reads: strictly write requests ----
    cfg0 = set_seed(base_cfg, 4001)
    wl0 = set_seed(set_read_percentage(base_wl, 0), 4001)
    rc, req, _ = run(binary, root, "r0", cfg0, wl0)
    if rc != 0 or req is None:
        failures.append(f"0% reads: run failed (rc={rc}, log present={req is not None})")
    else:
        t = types_of(req)
        n_read = t.count("READ")
        if n_read != 0:
            failures.append(f"0% reads: {n_read}/{len(t)} requests were READ, expected 0")
        print(f"  0% reads:   {len(t)} requests, {n_read} READ, {t.count('WRITE')} WRITE")

    # ---- 100% reads: strictly read requests ----
    cfg100 = set_seed(base_cfg, 4002)
    wl100 = set_seed(set_read_percentage(base_wl, 100), 4002)
    rc, req, _ = run(binary, root, "r100", cfg100, wl100)
    if rc != 0 or req is None:
        failures.append(f"100% reads: run failed (rc={rc}, log present={req is not None})")
    else:
        t = types_of(req)
        n_write = t.count("WRITE")
        if n_write != 0:
            failures.append(f"100% reads: {n_write}/{len(t)} requests were WRITE, expected 0")
        print(f"  100% reads: {len(t)} requests, {t.count('READ')} READ, {n_write} WRITE")

    # ---- intermediate ratio: existing mixed behavior is preserved ----
    cfg50 = set_seed(base_cfg, 4003)
    wl50 = set_seed(set_read_percentage(base_wl, 50), 4003)
    rc, req, _ = run(binary, root, "r50", cfg50, wl50)
    if rc != 0 or req is None:
        failures.append(f"50% reads: run failed (rc={rc}, log present={req is not None})")
    else:
        t = types_of(req)
        n_read, n_write = t.count("READ"), t.count("WRITE")
        if n_read == 0 or n_write == 0:
            failures.append(f"50% reads: expected a mix, got {n_read} READ / {n_write} WRITE")
        print(f"  50% reads:  {len(t)} requests, {n_read} READ, {n_write} WRITE")

    # ---- same-seed reproducibility, at the fixed field (0% reads) ----
    rc_a, req_a, sha_a = run(binary, root, "repro_a", cfg0, wl0)
    rc_b, req_b, sha_b = run(binary, root, "repro_b", cfg0, wl0)
    if rc_a != 0 or rc_b != 0:
        failures.append(f"same-seed reproducibility: a run failed (rc_a={rc_a}, rc_b={rc_b})")
    elif sha_a != sha_b or req_a != req_b:
        failures.append("same-seed reproducibility: two runs of the identical 0%-read "
                        "configuration produced different output")
    else:
        print(f"  same-seed reproducibility (0% reads): byte-identical, result {sha_a[:16]}")

    print("=" * 70)
    for f in failures:
        print(f"  FAIL   {f}")
    if failures:
        print("RESULT: FAIL")
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
