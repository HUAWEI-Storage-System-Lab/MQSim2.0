#!/usr/bin/env python3
"""The DPU does not consume a backend completion the instant it appears.

T6, DPU side.  Backend_CQE_Processing_Delay holds a backend completion queue
entry between the moment it is visible to the DPU and the moment DPU software
acts on it.  Everything that follows from that act waits with it: the backend
command identifier, the submission credit, the completion-queue head and its
doorbell, the child callback up to the request engine, and the backlog drain.

ONE DELAY PER BACKEND ENTRY, NOT PER HOST REQUEST.  This is the assertion that
matters, and the one a serialized implementation would fail.  A host command
split across several backends produces one entry per fragment; each waits on its
own event, so they wait concurrently and the parent -- which completes on its
LAST child -- is later by D, not by D times the number of fragments.  The checks
below drive requests that split into roughly one, three and nine fragments and
require the same single D at each.

DEFAULT 1000, NOT ZERO.  Omitting the field now describes the same device as
stating 1000, which is a deliberate change: a DPU that consumed completions
instantly was never the intent.  Explicit zero still disables the wait and
reproduces the previous behaviour exactly.

INDEPENDENT OF THE HOST.  Host_Completion_Check_Delay times host software;
this times DPU software.  Both are configured separately and both are charged,
which is checked directly rather than assumed.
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
REPO = HERE.parent.parent

sys.path.insert(0, str(REPO / "tests" / "common"))
from live_exec import run_live  # noqa: E402
BASE_CFG = (REPO / "tests" / "nvme" / "common" / "base_ssdconfig.xml").read_text()
BASE_WL = (REPO / "tests" / "nvme" / "common" / "base_workload.xml").read_text()
DIGEST = re.compile(r'<Physical_Configuration_Provenance\s+Digest="([0-9a-f]{16})"')
DPU_KNOB = "Backend_CQE_Processing_Delay"
HOST_KNOB = "Host_Completion_Check_Delay"
DEFAULT_NS = 1000
# Every configuration shipped with the simulator that carries a DPU parameter set.
DISTRIBUTED = ["ssdconfig.xml", "ssdconfig2.xml",
               "tests/storage/fixtures/ssdconfig_splitftl.xml",
               "tests/storage/fixtures/ssdconfig_splitftl_test.xml",
               "tests/storage/fixtures/ssdconfig_calibrated_ssd.xml",
               "tests/storage/fixtures/ssdconfig_1ssd.xml"]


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


def put_dpu_tag(cfg: str, tag: str, value) -> str:
    """Set a DPU parameter, inserting it when the shipped configuration omits it."""
    if re.search(rf"<{tag}>[^<]*</{tag}>", cfg):
        return sub(cfg, tag, value)
    out, n = re.subn(r"([ \t]*)<DPU_Parameter_Set>\n",
                     rf"\g<0>\g<1>\t<{tag}>{value}</{tag}>\n", cfg, count=1)
    assert n == 1, "DPU_Parameter_Set anchor not found"
    return out


def put_dpu(cfg: str, value) -> str:
    return put_dpu_tag(cfg, DPU_KNOB, value)


def with_log(cfg: str) -> str:
    out = cfg.replace("<Enable_ResponseTime_Logging>",
                      "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>\n"
                      "\t\t\t<Enable_ResponseTime_Logging>", 1)
    assert out != cfg, "per-request logging anchor not found"
    return out


def dpu(kind="JBOF", devices=2) -> str:
    return with_log(sub(sub(BASE_CFG, "StorageType", kind), "SSD_Device_Count", devices))


def quiet(wl: str, reads=100, count=30, size=None) -> str:
    """One request in flight and no host-side delay, so only the DPU delay moves."""
    wl = sub(sub(wl, HOST_KNOB, 0), "Average_No_of_Reqs_in_Queue", 1)
    wl = sub(sub(wl, "Total_Requests_To_Generate", count), "Read_Percentage", reads)
    return sub(wl, "Average_Request_Size", size) if size else wl


def many_flows(wl: str, count: int, requests: int) -> str:
    m = re.search(r"(\t\t<IO_Flow_Parameter_Set_Synthetic>.*?</IO_Flow_Parameter_Set_Synthetic>\n)",
                  wl, re.S)
    block = m.group(1)
    out = ""
    for i in range(count):
        one = sub(sub(block, "Seed", i + 1), "Total_Requests_To_Generate", requests)
        out += one
    return wl.replace(block, out)


def run(binary: Path, cfg: str, wl: str) -> dict:
    # run_live() replaces a bare subprocess.run(capture_output=True)
    # -- silent for up to this call's own generous 5400s (90 min) ceiling.
    # Not previously wrapped in a TimeoutExpired handler either; preserved
    # as a graceful rc=None rather than reintroducing a crash-on-timeout
    # that has never actually been observed to fire.
    d = Path(tempfile.mkdtemp(prefix="t6d-"))
    try:
        (d / "ssdconfig.xml").write_text(cfg)
        (d / "workload.xml").write_text(wl)
        result = run_live([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                           cwd=d, stdin=subprocess.DEVNULL, timeout=5400,
                           label=d.name, phase="simulate", log_dir=d)
        out = sorted(d.glob("*_scenario_*.xml"))
        xml = out[0].read_text() if out else ""
        resp = []
        for q in sorted(d.glob("*.requests.csv")):
            for line in q.read_text().strip().splitlines():
                try:
                    resp.append(int(line.split(",")[3]))
                except (ValueError, IndexError):
                    pass
        frag = re.search(r'Host_Requests="(\d+)"\s+Fragments="(\d+)"', xml)
        m = DIGEST.search(xml)
        stdout = result.stdout_path.read_text(errors="replace") if result.stdout_path else ""
        stderr = result.stderr_path.read_text(errors="replace") if result.stderr_path else ""
        return {"rc": None if result.timed_out else result.returncode, "xml": xml, "resp": resp,
                "fragments": (int(frag.group(1)), int(frag.group(2))) if frag else None,
                "digest": m.group(1) if m else "",
                "csv": {q.name: q.read_text() for q in sorted(d.glob("*.requests.csv"))},
                "out": stdout + stderr}
    finally:
        shutil.rmtree(d, ignore_errors=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    b = Path(args.binary).resolve()
    r = Result()

    jbof = dpu("JBOF", 2)
    wl = quiet(BASE_WL)

    zero = run(b, put_dpu(jbof, 0), wl)
    if not r.check(zero["resp"], "D: the zero-delay run produces per-request timings",
                   zero["out"][-200:]):
        print("RESULT: FAIL")
        return 1
    base = min(zero["resp"])

    # ---- the default is 1000, and omitting it says the same thing ---------
    omitted = run(b, jbof, wl)
    explicit = run(b, put_dpu(jbof, DEFAULT_NS), wl)
    r.check(omitted["csv"] == explicit["csv"],
            f"D: omitting the field is the same configuration as stating {DEFAULT_NS}")
    r.check(omitted["resp"] and min(omitted["resp"]) - base == DEFAULT_NS,
            f"D: the built-in fallback really is {DEFAULT_NS} ns, not zero",
            f"delta {min(omitted['resp']) - base if omitted['resp'] else '?'}")
    for path in DISTRIBUTED:
        text = (REPO / path).read_text()
        r.check(f"<{DPU_KNOB}>{DEFAULT_NS}</{DPU_KNOB}>" in text,
                f"D: the shipped {path} states {DEFAULT_NS} ns explicitly")

    # ---- one delay per backend entry, at every configured value ----------
    for D in (0, 500, DEFAULT_NS, 3000):
        got = run(b, put_dpu(jbof, D), wl)["resp"]
        r.check(got and min(got) == max(got) and min(got) - base == D,
                f"T: a backend completion is consumed exactly {D} ns after it is visible",
                f"delta {min(got) - base if got else '?'} wanted {D}")

    # ---- a parent with many children waits ONCE, not once per child ------
    # Larger requests split across more backends; the delay must not accumulate.
    for size, label in ((8, "~1"), (64, "~3"), (256, "~9")):
        w = quiet(BASE_WL, size=size)
        z = run(b, put_dpu(dpu("JBOF", 4), 0), w)
        g = run(b, put_dpu(dpu("JBOF", 4), 3000), w)
        per = (g["fragments"][1] / g["fragments"][0]) if g["fragments"] else 0
        r.check(z["resp"] and g["resp"] and min(g["resp"]) - min(z["resp"]) == 3000,
                f"P: a host request splitting into {label} backend entries still waits 3000 ns "
                f"once -- the entries are delayed concurrently, not one after another "
                f"(measured {per:.1f} fragments/request)",
                f"delta {min(g['resp']) - min(z['resp']) if z['resp'] and g['resp'] else '?'}")

    # ---- both topologies, two and four backends --------------------------
    for kind in ("JBOF", "SplitFTLSimple"):
        for devices in (2, 4):
            cfg = dpu(kind, devices)
            z = run(b, put_dpu(cfg, 0), wl)
            g = run(b, put_dpu(cfg, 3000), wl)
            r.check(g["rc"] == 0 and len(g["resp"]) == 30,
                    f"M: {kind} x{devices} completes every request under a DPU delay",
                    f"rc={g['rc']} rows={len(g['resp'])} {g['out'][-120:]}")
            r.check(z["resp"] and g["resp"] and min(g["resp"]) - min(z["resp"]) == 3000,
                    f"M: {kind} x{devices} charges the DPU delay exactly once")

    # ---- host and DPU delays are independent and both apply --------------
    hostonly = run(b, put_dpu(jbof, 0), sub(quiet(BASE_WL), HOST_KNOB, 2000))
    dpuonly = run(b, put_dpu(jbof, 2000), wl)
    both = run(b, put_dpu(jbof, 2000), sub(quiet(BASE_WL), HOST_KNOB, 2000))
    h = min(hostonly["resp"]) - base if hostonly["resp"] else -1
    d_ = min(dpuonly["resp"]) - base if dpuonly["resp"] else -1
    bo = min(both["resp"]) - base if both["resp"] else -1
    r.check(h == 2000, "I: the host-side delay still works on its own", f"{h}")
    r.check(d_ == 2000, "I: the DPU-side delay works on its own", f"{d_}")
    r.check(bo == h + d_,
            "I: with both configured each is charged once and they add",
            f"host {h} + dpu {d_} vs both {bo}")

    # ---- backpressure: a small backend queue under sustained load --------
    tight = put_dpu(put_dpu_tag(sub(dpu("JBOF", 2), "Queue_Fetch_Size", 2),
                                "Backend_Queue_Depth", 4), 3000)
    load = sub(sub(BASE_WL, HOST_KNOB, 0), "Total_Requests_To_Generate", 600)
    drained = run(b, tight, load)
    r.check(drained["rc"] == 0 and len(drained["resp"]) == 600,
            "B: a 4-deep backend queue under sustained load drains with a delayed "
            "consumer -- no lost completion, no stuck credit, no deadlock",
            f"rc={drained['rc']} rows={len(drained['resp'])} {drained['out'][-150:]}")
    r.check(run(b, tight, load)["csv"] == drained["csv"],
            "B: that run is deterministic")

    # ---- multiple host flows ---------------------------------------------
    mf = run(b, put_dpu(jbof, 1500), many_flows(sub(BASE_WL, HOST_KNOB, 0), 4, 120))
    served = [int(x) for x in re.findall(r"<Request_Count>(\d+)</Request_Count>", mf["xml"])]
    r.check(mf["rc"] == 0 and len(served) == 4 and all(s == 120 for s in served),
            "F: four host flows all complete under a DPU delay", f"{served}")

    # ---- SingleSSD has no DPU, so the parameter cannot reach it ----------
    single = with_log(BASE_CFG)
    s0 = run(b, put_dpu(single, 0), wl)
    for D in (DEFAULT_NS, 9000):
        r.check(run(b, put_dpu(single, D), wl)["csv"] == s0["csv"],
                f"S: SingleSSD is untouched by the DPU parameter at {D} ns")

    # ---- rejected, never repaired ----------------------------------------
    for bad, why in (("-1", "negative"), ("2.5", "fractional"), ("7us", "suffixed"),
                     ("", "empty"), ("2000000000", "past the accepted maximum")):
        out = run(b, put_dpu(jbof, bad), wl)
        r.check(out["rc"] != 0 and DPU_KNOB in out["out"],
                f"V: a {why} backend processing delay is rejected rather than repaired",
                f"rc={out['rc']} {out['out'][-110:]}")
    r.check(run(b, put_dpu(jbof, 1000000000), wl)["rc"] == 0,
            "V: the documented maximum is accepted")

    # ---- the digest carries the effective DPU timing ---------------------
    r.check(omitted["digest"] == explicit["digest"] != "",
            "T3: omitted and explicit 1000 digest the same")
    r.check(zero["digest"] != omitted["digest"],
            "T3: an explicit zero digests differently from the 1000 default")
    r.check(run(b, put_dpu(jbof, 500), wl)["digest"] not in
            (zero["digest"], omitted["digest"]),
            "T3: a third value digests differently again")
    r.check(run(b, jbof, quiet(BASE_WL, count=31))["digest"] == omitted["digest"],
            "T3: changing the workload leaves the physical digest alone")
    r.check(run(b, jbof, wl)["digest"] == omitted["digest"],
            "T3: canonicalization is deterministic across runs")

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
