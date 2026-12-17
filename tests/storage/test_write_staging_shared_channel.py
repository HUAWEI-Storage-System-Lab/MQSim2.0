#!/usr/bin/env python3
"""Write staging must not start a second command on a channel that one of its
chips has just taken.

THE DEFECT.  A TURNED_OFF write is held back from the flash (its transactions
carry StagingTransferPending) until its data has crossed into the SRAM staging
buffer.  When that transfer completes, DataCacheManagerFlashSimple calls
TSUBase::RetryPendingTransactions, which offered every chip on every idle
channel a dispatch.  It tested the channel once, before its first chip, and
then called processChipRequests for every chip on it.  When chip 0 issued a
command, the channel turned BUSY, and chip 1 -- whose transaction became ready
in the same transfer -- was issued a command on the busy channel.  The PHY
stopped the run with "Bus 0: starting communication on a busy flash channel!".
Every other dispatch loop (Schedule, handleChannelIdleSignal) stops a channel
at its first dispatch; the retry now does the same, and the chip that did not
get the channel is served by the channel-idle signal that follows.

THE FIXTURE is the smallest geometry that shows it: one channel, two chips,
one die, one plane, and a single 8 KiB TURNED_OFF write.  CWDP places its two
pages on chip 0 and chip 1 of the same channel, and both become ready when the
one staging transfer completes.  A two-channel, one-chip-per-channel twin of
the same device and workload is the control: it never had two chips on a
channel, and it runs on either tree.

A sustained variant (2000 mixed requests at queue depth 8) checks that the
chip left waiting by the retry is still served: every request completes.

DIFFERENTIAL.  Pass --prefix-binary with a build of the parent revision and
the 1x2 cases are required to FAIL there with the busy-channel error, while
the 2x1 control still passes.  That arm is opt-in.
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

HERE = Path(__file__).resolve().parent
FIXTURES = HERE / "fixtures"
sys.path.insert(0, str(HERE.parent / "common"))
from live_exec import run_live_compat  # noqa: E402

SSDCONFIG = FIXTURES / "shared_channel_2chip.ssdconfig.xml"
WORKLOAD = FIXTURES / "shared_channel_2chip.workload.xml"

BUSY_CHANNEL = "starting communication on a busy flash channel"
POLICIES = ("PRIORITY_OUT_OF_ORDER", "OUT_OF_ORDER")
SUSTAINED_REQUESTS = 2000

# What the trigger depends on, checked against the committed fixture.
EXPECTED_CFG = {
    "Caching_Mechanism": "SIMPLE",
    "Flash_Channel_Count": "1",
    "Chip_No_Per_Channel": "2",
    "Die_No_Per_Chip": "1",
    "Plane_No_Per_Die": "1",
    "Page_Capacity": "4096",
    "Plane_Allocation_Scheme": "CWDP",
    "One_Shot_Programming_Enabled": "false",
}
EXPECTED_WL = {
    "Device_Level_Data_Caching_Mode": "TURNED_OFF",
    "Channel_IDs": "0",
    "Chip_IDs": "0,1",
    "Read_Percentage": "0",
    "Average_Request_Size": "16",       # sectors: two 4 KiB pages
    "Total_Requests_To_Generate": "1",
}


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def field(xml: str, tag: str):
    m = re.search(rf"<{tag}>([^<]*)</{tag}>", xml)
    return m.group(1) if m else None


def setf(xml: str, tag: str, value: str) -> str:
    out, n = re.subn(rf"<{tag}>[^<]*</{tag}>", f"<{tag}>{value}</{tag}>", xml)
    if n != 1:
        raise RuntimeError(f"fixture has {n} <{tag}> elements, expected 1")
    return out


def build(root: Path, name: str, policy: str, geometry: str, sustained: bool) -> Path:
    """geometry '1x2' is the fixture as committed; '2x1' is its control twin."""
    d = root / name
    d.mkdir(parents=True)
    cfg = setf(SSDCONFIG.read_text(), "Transaction_Scheduling_Policy", policy)
    wl = WORKLOAD.read_text()
    if geometry == "2x1":
        cfg = setf(cfg, "Flash_Channel_Count", "2")
        cfg = setf(cfg, "Chip_No_Per_Channel", "1")
        wl = setf(wl, "Channel_IDs", "0,1")
        wl = setf(wl, "Chip_IDs", "0")
    if sustained:
        wl = setf(wl, "Total_Requests_To_Generate", str(SUSTAINED_REQUESTS))
        wl = setf(wl, "Average_No_of_Reqs_in_Queue", "8")
        wl = setf(wl, "Read_Percentage", "30")
    (d / "ssdconfig.xml").write_text(cfg)
    (d / "workload.xml").write_text(wl)
    return d


def run(binary: Path, d: Path, timeout: int = 600) -> dict:
    try:
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d,
                            timeout=timeout, label=f"{Path(__file__).stem}:{d.name}")
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return {"rc": "TIMEOUT", "out": "", "serviced": None}
    m = re.findall(r"total requests serviced:(\d+)", out)
    return {"rc": rc, "out": out, "serviced": int(m[-1]) if m else None}


def cases():
    for policy in POLICIES:
        for geometry in ("1x2", "2x1"):
            for sustained in (False, True):
                yield policy, geometry, sustained


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    ap.add_argument("--prefix-binary",
                    help="optional: a build without the fix, required to FAIL the 1x2 cases")
    a = ap.parse_args()
    if not a.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(a.binary).resolve()

    r = Result()
    cfg, wl = SSDCONFIG.read_text(), WORKLOAD.read_text()
    for tag, want in EXPECTED_CFG.items():
        got = field(cfg, tag)
        r.check(got == want, f"fixture ssdconfig {tag} = {want}", f"got {got}")
    for tag, want in EXPECTED_WL.items():
        got = field(wl, tag)
        r.check(got == want, f"fixture workload {tag} = {want}", f"got {got}")

    root = Path(tempfile.mkdtemp(prefix="mqsim-shared-channel-"))
    try:
        for policy, geometry, sustained in cases():
            tag = f"{policy} {geometry} {'sustained' if sustained else 'single write'}"
            want = SUSTAINED_REQUESTS if sustained else 1
            d = build(root, f"cur_{policy}_{geometry}_{int(sustained)}", policy, geometry, sustained)
            res = run(binary, d)
            r.check(res["rc"] == 0, f"{tag}: runs to completion", f"rc={res['rc']}  {res['out'][-200:]}")
            r.check(BUSY_CHANNEL not in res["out"],
                    f"{tag}: no command is started on a busy flash channel", res["out"][-200:])
            r.check(res["serviced"] == want,
                    f"{tag}: all {want} requests are serviced (on 1x2, so the chip the retry "
                    f"left waiting was served later)", f"serviced={res['serviced']}")

        if a.prefix_binary:
            pre = Path(a.prefix_binary).resolve()
            for policy, geometry, sustained in cases():
                tag = f"{policy} {geometry} {'sustained' if sustained else 'single write'}"
                d = build(root, f"pre_{policy}_{geometry}_{int(sustained)}", policy, geometry, sustained)
                res = run(pre, d)
                if geometry == "1x2":
                    r.check(res["rc"] != 0 and BUSY_CHANNEL in res["out"],
                            f"{tag}: DIFFERENTIAL -- the unfixed binary stops with the "
                            f"busy-channel error", f"rc={res['rc']}  {res['out'][-200:]}")
                else:
                    r.check(res["rc"] == 0,
                            f"{tag}: DIFFERENTIAL -- the one-chip-per-channel control runs on "
                            f"the unfixed binary too", f"rc={res['rc']}  {res['out'][-200:]}")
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
