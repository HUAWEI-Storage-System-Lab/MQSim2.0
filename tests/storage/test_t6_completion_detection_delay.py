#!/usr/bin/env python3
"""A completion entry is not consumed the instant it becomes visible.

T6.  Host_Completion_Check_Delay used to be added to a reported number and
nothing else: the completion path ran the moment the entry landed in host
memory, and the configured delay was asserted afterwards onto request_delay.
It now holds the entry at the visibility boundary, so the delay is simulated
time -- the command identifier, the submission-queue credit and the next request
all wait with it, because every one of them follows from consumption.

ONE DELAY PER COMPLETION, not per message.  A request produces exactly one
completion entry however many times it crossed the link, so with a single
request in flight its device response time grows by exactly D, flat, at every D.
That is the difference from T5's propagation delay, which is charged per message
and so shows up as a multiple.

COUNTED ONCE.  Both device_response_time and request_delay move by exactly D,
never 2D: the statistical adjustment that used to stand in for the wait is gone
now that the wait actually happens.  Against the pre-T6 build the end-to-end
request_delay is unchanged and the completion timestamp is D later, which is the
whole intended semantic change.

NOT A POLLER.  There is no interval and no tick: an entry waits D from its own
visibility, never for the next sweep of anything.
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
KNOB = "Host_Completion_Check_Delay"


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


def drop(text: str, tag: str) -> str:
    out, n = re.subn(rf"[ \t]*<{tag}>[^<]*</{tag}>\s*\n", "", text)
    assert n >= 1, f"tag {tag} not found"
    return out


def with_log(cfg: str) -> str:
    out = cfg.replace("<Enable_ResponseTime_Logging>",
                      "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>\n"
                      "\t\t\t<Enable_ResponseTime_Logging>", 1)
    assert out != cfg, "per-request logging anchor not found"
    return out


def flows(wl: str, count: int, requests: int) -> str:
    """Replicate the shipped flow block, each with its own seed."""
    m = re.search(r"(\t\t<IO_Flow_Parameter_Set_Synthetic>.*?</IO_Flow_Parameter_Set_Synthetic>\n)",
                  wl, re.S)
    block = m.group(1)
    out = ""
    for i in range(count):
        one = sub(block, "Seed", i + 1)
        one = sub(one, "Total_Requests_To_Generate", requests)
        out += one
    return wl.replace(block, out)


def quiet(wl: str, reads: int, count=40) -> str:
    """One request in flight: no queueing, so D appears unblurred."""
    wl = sub(wl, "Average_No_of_Reqs_in_Queue", 1)
    wl = sub(wl, "Total_Requests_To_Generate", count)
    return sub(wl, "Read_Percentage", reads)


def run(binary: Path, cfg: str, wl: str) -> dict:
    d = Path(tempfile.mkdtemp(prefix="t6-"))
    try:
        (d / "ssdconfig.xml").write_text(cfg)
        (d / "workload.xml").write_text(wl)
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=5400, label=f"{_MqsimPath(__file__).stem}:run")
        out = sorted(d.glob("*_scenario_*.xml"))
        xml = out[0].read_text() if out else ""
        logs = sorted(d.glob("*.requests.csv"))
        rows = []
        if logs:
            for line in logs[0].read_text().strip().splitlines():
                parts = line.split(",")
                try:
                    rows.append(tuple(int(parts[i]) for i in range(5)))
                except (ValueError, IndexError):
                    pass            # header
        return {"rc": p.returncode, "xml": xml, "rows": rows,
                "csv": {q.name: q.read_text() for q in sorted(d.glob("*.requests.csv"))},
                "err": (p.stdout + p.stderr)[-300:]}
    finally:
        shutil.rmtree(d, ignore_errors=True)


def counts(xml: str) -> list:
    """(generated, serviced) per flow, from the result document."""
    gen = [int(x) for x in re.findall(r"<Request_Count>(\d+)</Request_Count>", xml)]
    srv = [int(x) for x in re.findall(r"<Serviced_Request_Count>(\d+)</Serviced_Request_Count>", xml)]
    return list(zip(gen, srv)) if srv else [(g, g) for g in gen]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    b = Path(args.binary).resolve()
    r = Result()

    cfg = with_log(sub(BASE_CFG, "Queue_Fetch_Size", 512))
    read0 = sub(quiet(BASE_WL, 100), KNOB, 0)
    write0 = sub(quiet(BASE_WL, 0), KNOB, 0)

    base_read = run(b, cfg, read0)
    base_write = run(b, cfg, write0)
    if not r.check(base_read["rows"] and base_write["rows"],
                   "Z: the zero-delay runs produce per-request timings", base_read["err"]):
        print("RESULT: FAIL")
        return 1

    # ---- inert by default ------------------------------------------------
    omitted = run(b, cfg, drop(quiet(BASE_WL, 100), KNOB))
    r.check(omitted["csv"] == base_read["csv"],
            "Z: omitting the delay and stating 0 are the same configuration")

    # ---- exactly one delay per completion --------------------------------
    rd0 = min(x[3] for x in base_read["rows"])
    wr0 = min(x[3] for x in base_write["rows"])
    qd0 = min(x[4] for x in base_read["rows"])
    for D in (500, 2000, 10000):
        gr = run(b, cfg, sub(quiet(BASE_WL, 100), KNOB, D))["rows"]
        gw = run(b, cfg, sub(quiet(BASE_WL, 0), KNOB, D))["rows"]
        dr = [x[3] for x in gr]
        dw = [x[3] for x in gw]
        r.check(dr and min(dr) == max(dr) and min(dr) - rd0 == D,
                f"H: an isolated read is consumed exactly {D} ns later -- one delay per completion",
                f"delta {min(dr) - rd0 if dr else '?'} wanted {D}")
        r.check(dw and min(dw) == max(dw) and min(dw) - wr0 == D,
                f"H: an isolated write is consumed exactly {D} ns later",
                f"delta {min(dw) - wr0 if dw else '?'} wanted {D}")
        # Counted once, not twice: the reported end-to-end delay moves by D, not 2D.
        qd = [x[4] for x in gr]
        r.check(qd and min(qd) - qd0 == D,
                f"N: the reported request delay moves by {D}, not {2 * D} -- the statistic "
                f"no longer adds what simulated time already contains",
                f"delta {min(qd) - qd0 if qd else '?'}")

    # ---- the delay is simulated time, not a label ------------------------
    late = run(b, cfg, sub(quiet(BASE_WL, 100), KNOB, 10000))["rows"]
    r.check(late and min(x[2] for x in late) - min(x[2] for x in base_read["rows"]) == 10000,
            "H: the completion TIMESTAMP itself moves, so the delay is simulated time")

    # ---- concurrency: queueing is distinguishable from the base delay ----
    busy0 = run(b, cfg, sub(BASE_WL, KNOB, 0))                  # 2000 reqs, queue depth 8
    busyD = run(b, cfg, sub(BASE_WL, KNOB, 2000))
    r.check(busyD["rc"] == 0 and len(busyD["rows"]) == len(busy0["rows"]) == 2000,
            "C: every request still completes with multiple outstanding and a positive delay",
            f"{len(busy0['rows'])} vs {len(busyD['rows'])}")
    gaps = [x[3] for x in busyD["rows"]]
    r.check(min(gaps) - min(x[3] for x in busy0["rows"]) >= 2000,
            "C: under concurrency every completion carries at least the base delay; "
            "anything beyond it is queueing, not a second charge")
    r.check(run(b, cfg, sub(BASE_WL, KNOB, 2000))["csv"] == busyD["csv"],
            "C: repeated runs with a positive delay are deterministic")

    # ---- completion queue full, then drained -----------------------------
    tiny = with_log(sub(sub(BASE_CFG, "Queue_Fetch_Size", 2), "IO_Queue_Depth", 4))
    small = run(b, tiny, sub(sub(BASE_WL, KNOB, 3000), "Total_Requests_To_Generate", 400))
    r.check(small["rc"] == 0 and len(small["rows"]) == 400,
            "Q: a 4-entry queue pair fills, drains and still completes every request "
            "with a positive delay -- no credit or command identifier is lost",
            f"rc={small['rc']} rows={len(small['rows'])} {small['err'][:120]}")

    # ---- multiple host flows ---------------------------------------------
    multi = run(b, cfg, flows(sub(BASE_WL, KNOB, 1500), 4, 150))
    pairs = counts(multi["xml"])
    r.check(multi["rc"] == 0 and len(pairs) == 4 and all(g == 150 for g, _ in pairs),
            "F: four host flows each complete their own requests under a positive delay",
            f"{pairs} {multi['err'][:120]}")

    # ---- DPU topologies, several backends --------------------------------
    for kind in ("JBOF", "SplitFTLSimple"):
        for devices in (2, 4):
            dcfg = with_log(sub(sub(sub(BASE_CFG, "StorageType", kind),
                                    "SSD_Device_Count", devices), "Queue_Fetch_Size", 512))
            out = run(b, dcfg, sub(quiet(BASE_WL, 100), KNOB, 2000))
            got = [x[3] for x in out["rows"]]
            r.check(out["rc"] == 0 and len(got) == 40,
                    f"M: {kind} with {devices} backends completes every request under a delay",
                    f"rc={out['rc']} rows={len(got)} {out['err'][:120]}")
            base = run(b, dcfg, sub(quiet(BASE_WL, 100), KNOB, 0))["rows"]
            r.check(got and base and min(got) - min(x[3] for x in base) == 2000,
                    f"M: {kind} x{devices} -- the host delay is charged once, and the parent "
                    f"still waits for every child before it is reported",
                    f"delta {min(got) - min(x[3] for x in base) if got and base else '?'}")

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
