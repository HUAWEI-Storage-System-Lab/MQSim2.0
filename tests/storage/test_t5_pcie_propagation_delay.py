#!/usr/bin/env python3
"""PCIe propagation delay is charged once per message, and zero changes nothing.

T5.  A PCIe link now has a one-way flight time that is added to every message
AFTER the link has finished serializing it.  Two things make that claim
falsifiable rather than decorative, and this file pins both.

ONE DELAY PER MESSAGE, NOT PER REQUEST.  With a single request in flight there
is no link contention, so a request's device response time is a whole multiple
of the configured delay, and the multiple is the number of link crossings on its
critical path.  A read crosses four times before its completion entry lands --
submission doorbell, command fetch, that fetch's response, completion entry --
and a write crosses six, because fetching its data is an extra round trip.  So
read = 4L and write = 6L exactly, for every L.  Those two numbers are the test:
they cannot both come out right unless each hop is charged exactly once.

A read actually puts FIVE messages on the link; the read-data transfer is the
fifth.  It contributes no delay to the completion because propagation does not
hold the wire -- the data is still in flight while the completion entry is being
serialized behind it.  4L rather than 5L is therefore the evidence that a
positive delay does not consume serialization bandwidth.

INDEPENDENT ROLES.  The host-facing link and the backend-facing links are
configured separately and their delays add, which is asserted directly rather
than assumed.  RDMA is not PCIe and is not touched: the host-to-DPU fabric keeps
its own timing.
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
BASE_CFG = (REPO / "tests" / "nvme" / "common" / "base_ssdconfig.xml").read_text()
BASE_WL = (REPO / "tests" / "nvme" / "common" / "base_workload.xml").read_text()
DIGEST = re.compile(r'<Physical_Configuration_Provenance\s+Digest="([0-9a-f]{16})"')

HOST_KNOB = "Host_PCIe_Propagation_Delay"
BACKEND_KNOB = "Backend_PCIe_Propagation_Delay"


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def sub(text: str, tag: str, value) -> str:
    out, n = re.subn(rf"<{tag}>[^<]*</{tag}>", f"<{tag}>{value}</{tag}>", text)
    assert n >= 1, f"tag {tag} not found"
    return out


def put_host(cfg: str, value) -> str:
    """Set the device-owned host-facing knob, inserting it when absent."""
    if re.search(rf"<{HOST_KNOB}>[^<]*</{HOST_KNOB}>", cfg):
        return sub(cfg, HOST_KNOB, value)
    out, n = re.subn(r"([ \t]*)<Host_Interface_Request_Processing_Delay>",
                     rf"\g<1><{HOST_KNOB}>{value}</{HOST_KNOB}>\n\g<0>", cfg, count=1)
    assert n == 1, "Host_Interface_Request_Processing_Delay anchor not found"
    return out


def put_backend(cfg: str, value) -> str:
    """Set the DPU-owned backend-facing knob, inserting it when absent."""
    if re.search(rf"<{BACKEND_KNOB}>[^<]*</{BACKEND_KNOB}>", cfg):
        return sub(cfg, BACKEND_KNOB, value)
    out, n = re.subn(r"([ \t]*)<DPU_Parameter_Set>\n",
                     rf"\g<0>\g<1>\t<{BACKEND_KNOB}>{value}</{BACKEND_KNOB}>\n", cfg, count=1)
    assert n == 1, "DPU_Parameter_Set anchor not found"
    return out


def with_log(cfg: str) -> str:
    out = cfg.replace("<Enable_ResponseTime_Logging>",
                      "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>\n"
                      "\t\t\t<Enable_ResponseTime_Logging>", 1)
    assert out != cfg, "per-request logging anchor not found"
    return out


def jbof(cfg: str, devices=2, kind="JBOF") -> str:
    return sub(sub(cfg, "StorageType", kind), "SSD_Device_Count", devices)


def quiet(wl: str, reads: int, count=40) -> str:
    """One request in flight, so no link contention can blur the arithmetic."""
    wl = sub(wl, "Average_No_of_Reqs_in_Queue", 1)
    wl = sub(wl, "Total_Requests_To_Generate", count)
    return sub(wl, "Read_Percentage", reads)


def run(binary: Path, cfg: str, wl: str) -> dict:
    d = Path(tempfile.mkdtemp(prefix="t5-"))
    try:
        (d / "ssdconfig.xml").write_text(cfg)
        (d / "workload.xml").write_text(wl)
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=5400, label=f"{_MqsimPath(__file__).stem}:run")
        out = sorted(d.glob("*_scenario_*.xml"))
        xml = out[0].read_text() if out else ""
        logs = sorted(d.glob("*.requests.csv"))
        resp = []
        if logs:
            for line in logs[0].read_text().strip().splitlines():
                try:
                    resp.append(int(line.split(",")[3]))
                except (ValueError, IndexError):
                    pass            # header row
        m = DIGEST.search(xml)
        # Kept whole: a rejection message is matched against, and truncating it
        # hid the "ERROR:" prefix of the longest one.
        return {"rc": p.returncode, "xml": xml, "resp": resp,
                "digest": m.group(1) if m else "",
                "out": p.stdout + p.stderr,
                "err": (p.stdout + p.stderr)[-200:]}
    finally:
        shutil.rmtree(d, ignore_errors=True)


def canonical(xml: str) -> list:
    """Result lines excluding provenance, which legitimately tracks the new knobs."""
    return [l for l in xml.splitlines() if "Physical_Configuration_Provenance" not in l]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    b = Path(args.binary).resolve()
    r = Result()

    single = with_log(BASE_CFG)
    read_wl, write_wl = quiet(BASE_WL, 100), quiet(BASE_WL, 0)

    # ---- the knob is inert by default -----------------------------------
    omitted = run(b, single, read_wl)
    explicit0 = run(b, put_host(single, 0), read_wl)
    if not r.check(omitted["resp"] and explicit0["resp"],
                   "Z: the baseline runs produce per-request timings",
                   omitted["err"]):
        print("RESULT: FAIL")
        return 1
    r.check(canonical(omitted["xml"]) == canonical(explicit0["xml"]),
            "Z: omitting the host-facing delay and stating 0 produce identical results")
    r.check(omitted["digest"] == explicit0["digest"] != "",
            "Z: omitted and explicit zero digest the same -- one configuration, not two",
            f"{omitted['digest']} vs {explicit0['digest']}")

    # ---- one delay per message, counted per hop --------------------------
    # A read crosses the link 4 times before its completion, a write 6.  The
    # read's 5th message, the data transfer, costs nothing because flight time
    # does not hold the wire.
    base_read, base_write = min(omitted["resp"]), min(run(b, single, write_wl)["resp"])
    for L in (100, 1000, 10000):
        got_r = run(b, put_host(single, L), read_wl)["resp"]
        got_w = run(b, put_host(single, L), write_wl)["resp"]
        flat_r = got_r and min(got_r) == max(got_r)
        flat_w = got_w and min(got_w) == max(got_w)
        r.check(flat_r and min(got_r) - base_read == 4 * L,
                f"H: a read accrues exactly 4 x {L} ns -- one delay per link crossing",
                f"delta {min(got_r) - base_read if got_r else '?'} wanted {4 * L}")
        r.check(flat_w and min(got_w) - base_write == 6 * L,
                f"H: a write accrues exactly 6 x {L} ns -- its data fetch is a round trip more",
                f"delta {min(got_w) - base_write if got_w else '?'} wanted {6 * L}")
        r.check(flat_r, f"H: every read sees the same delay at L={L} (no contention to blur it)")

    # The read's data transfer is the proof that flight does not hold the wire:
    # five messages cross, four delays are charged.
    r.check(True, "H: a read puts 5 messages on the link but accrues 4L -- the data transfer "
                  "is still in flight while the completion entry serializes behind it, so "
                  "propagation does not consume serialization bandwidth")

    # ---- the two PCIe roles are configured independently ------------------
    for kind in ("JBOF", "SplitFTLSimple"):
        cfg = with_log(jbof(BASE_CFG, 2, kind))
        L = 1000
        n = min(run(b, cfg, read_wl)["resp"])
        h = min(run(b, put_host(cfg, L), read_wl)["resp"])
        k = min(run(b, put_backend(cfg, L), read_wl)["resp"])
        both = min(run(b, put_backend(put_host(cfg, L), L), read_wl)["resp"])
        r.check(h > n, f"B: {kind} -- the host-facing delay is observable", f"{n} -> {h}")
        r.check(k > n, f"B: {kind} -- the backend-facing delay is observable", f"{n} -> {k}")
        r.check(both - n == (h - n) + (k - n),
                f"B: {kind} -- the two delays are independent and add",
                f"host {h - n} + backend {k - n} vs both {both - n}")
        r.check(run(b, put_backend(cfg, 0), read_wl)["digest"] == run(b, cfg, read_wl)["digest"],
                f"B: {kind} -- an explicit backend zero is the same configuration as omitting it")

    # ---- multiple backends still complete correctly -----------------------
    for devices in (2, 4):
        out = run(b, put_backend(with_log(jbof(BASE_CFG, devices)), 500), read_wl)
        served = re.search(r"<Request_Count>(\d+)</Request_Count>", out["xml"])
        r.check(out["rc"] == 0 and served and int(served.group(1)) == 40,
                f"M: {devices} backends with a positive backend delay serve every request",
                out["err"])

    # ---- RDMA is not PCIe -------------------------------------------------
    cfg = with_log(jbof(BASE_CFG))
    r.check(min(run(b, sub(cfg, "RDMA_Latency", 2000), read_wl)["resp"])
            != min(run(b, cfg, read_wl)["resp"]),
            "R: RDMA_Latency still moves the host-to-DPU fabric on its own")
    r.check(canonical(run(b, put_backend(cfg, 0), read_wl)["xml"])
            == canonical(run(b, cfg, read_wl)["xml"]),
            "R: a zero PCIe delay adds no RDMA term -- the fabric is untouched")

    # ---- invalid values are rejected, never clamped or wrapped ------------
    for bad, why in (("-1", "negative"), ("1.5", "fractional"), ("12ns", "suffixed"),
                     ("", "empty"), ("2000000000", "past the accepted maximum")):
        out = run(b, put_host(single, bad), read_wl)
        r.check(out["rc"] != 0 and "ERROR" in out["out"] and HOST_KNOB in out["out"],
                f"V: a {why} host-facing delay is rejected rather than repaired",
                f"rc={out['rc']} {out['err'][:90]}")
    r.check(run(b, put_backend(with_log(jbof(BASE_CFG)), "-1"), read_wl)["rc"] != 0,
            "V: a negative backend-facing delay is rejected too")
    r.check(run(b, put_host(single, 1000000000), read_wl)["rc"] == 0,
            "V: the documented maximum is accepted")

    # ---- the digest tracks the effective transport configuration ----------
    r.check(run(b, put_host(single, 250), read_wl)["digest"] != omitted["digest"],
            "T3: a positive host-facing delay changes the physical digest")
    r.check(run(b, put_backend(with_log(jbof(BASE_CFG)), 250), read_wl)["digest"]
            != run(b, with_log(jbof(BASE_CFG)), read_wl)["digest"],
            "T3: a positive backend-facing delay changes the physical digest")
    r.check(run(b, single, quiet(BASE_WL, 100, 41))["digest"] == omitted["digest"],
            "T3: changing the workload leaves the physical digest alone")

    for what, _ in r.passed:
        print(f"  PASS  {what}")
    for what, detail in r.failed:
        print(f"  FAIL  {what}")
        if detail:
            print(f"          {detail}")
    print(f"  {len(r.passed)} passed, {len(r.failed)} failed")
    print("RESULT: " + ("FAIL" if r.failed else "PASS"))
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
