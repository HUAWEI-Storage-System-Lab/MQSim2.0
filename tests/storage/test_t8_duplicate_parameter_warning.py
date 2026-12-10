#!/usr/bin/env python3
"""A parameter named twice still takes its last value -- but no longer in silence.

The scalar parsers are name-dispatch loops, so a repeated element simply assigns
over the previous one: the LAST occurrence wins.  That is deliberate and is not
changed here.  What was missing is that it happened without a word, so a
configuration carrying two different values for one parameter was
indistinguishable from one carrying only the winner.

So the precedence is pinned AND the warning is pinned.  Each genuine duplicate
must produce exactly one warning naming the parameter and its block, on stderr,
and the run must continue and finish normally -- a warning, not an error.

WHAT MUST STAY SILENT, and why each case exists:

  * a name used legitimately in two different blocks -- Queue_Fetch_Size belongs
    to both the device and the DPU, and neither is a duplicate of the other;
  * repeated members of an ordered collection -- two flows in one scenario;
  * a derived parser walking the same node as its base, and the legacy layout
    where StreamParameterSet reads the flow element directly, both of which visit
    one node more than once and must still report a duplicate only once;
  * every valid configuration with unique fields.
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
REQUESTS = 40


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


def insert_into(text: str, block: str, body: str, at_end: bool = False) -> str:
    """Put `body` at the start (or end) of `block`'s children."""
    if at_end:
        out, n = re.subn(rf"([ \t]*)</{block}>", lambda m: body.replace("@I@", m.group(1) + "\t")
                         + m.group(0), text, count=1)
    else:
        out, n = re.subn(rf"([ \t]*)<{block}>\n",
                         lambda m: m.group(0) + body.replace("@I@", m.group(1) + "\t"),
                         text, count=1)
    assert n == 1, f"block {block} not found"
    return out


def elems(tag: str, *values) -> str:
    return "".join(f"@I@<{tag}>{v}</{tag}>\n" for v in values)


def run(binary: Path, cfg: str, wl: str) -> dict:
    d = Path(tempfile.mkdtemp(prefix="t8d-"))
    try:
        (d / "ssdconfig.xml").write_text(cfg)
        (d / "workload.xml").write_text(wl)
        p = run_live_compat([str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"], cwd=d, timeout=3600, label=f"{_MqsimPath(__file__).stem}:run")
        out = sorted(d.glob("*_scenario_*.xml"))
        xml = out[0].read_text() if out else ""
        m = DIGEST.search(xml)
        return {"rc": p.returncode, "xml": xml.splitlines(),
                "csv": {q.name: q.read_text() for q in sorted(d.glob("*.csv"))},
                "digest": m.group(1) if m else "",
                # stderr is captured separately: warnings must not reach the
                # result document or the deterministic CSV artifacts.
                "stderr": p.stderr, "stdout": p.stdout}
    finally:
        shutil.rmtree(d, ignore_errors=True)


def warnings_for(res: dict, param: str, block: str) -> list:
    return [l for l in res["stderr"].splitlines()
            if "WARNING" in l and f"'{param}'" in l and f"'{block}'" in l]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    b = Path(args.binary).resolve()
    r = Result()

    wl = sub(BASE_WL, "Total_Requests_To_Generate", REQUESTS)
    jbof = sub(sub(BASE_CFG, "StorageType", "JBOF"), "SSD_Device_Count", 2)

    # ---- a clean configuration says nothing -------------------------------
    clean = run(b, jbof, wl)
    if not r.check(clean["rc"] == 0, "the clean configuration runs",
                   clean["stderr"][-200:]):
        print("RESULT: FAIL")
        return 1
    r.check("WARNING" not in clean["stderr"] and "WARNING" not in clean["stdout"],
            "a valid configuration with unique fields produces no warning",
            clean["stderr"][-200:])

    # ---- duplicates, per block --------------------------------------------
    # (block, parameter, losing value, winning value, where the config lives)
    cases = [
        ("DPU_Parameter_Set", "Backend_Queue_Depth", 8, 32, "cfg"),
        ("DPU_Parameter_Set", "Backend_CQE_Processing_Delay", 500, 2500, "cfg"),
        ("Device_Parameter_Set", "Host_Interface_Request_Processing_Delay", 100, 2800, "cfg"),
        ("Host_Parameter_Set", "PCIe_Lane_Count", 2, 4, "cfg"),
        ("Stream_Details", "Host_Completion_Check_Delay", 1000, 3000, "wl"),
    ]
    for block, param, lose, win, where in cases:
        dup_cfg, dup_wl = jbof, wl
        only_cfg, only_wl = jbof, wl
        body_dup, body_win = elems(param, lose, win), elems(param, win)
        if where == "cfg":
            dup_cfg = insert_into(jbof, block, body_dup)
            only_cfg = insert_into(jbof, block, body_win)
        else:
            dup_wl = insert_into(wl, block, body_dup)
            only_wl = insert_into(wl, block, body_win)
        dup = run(b, dup_cfg, dup_wl)
        only = run(b, only_cfg, only_wl)
        tag = f"{block}/{param}"
        if not r.check(dup["rc"] == 0 and only["rc"] == 0,
                       f"{tag}: a duplicate is a warning, not an error -- the run finishes",
                       f"rc {dup['rc']}/{only['rc']} {dup['stderr'][-200:]}"):
            continue
        w = warnings_for(dup, param, block)
        r.check(len(w) == 1,
                f"{tag}: exactly one warning, naming the parameter and the block",
                f"{len(w)} warning(s): {w}")
        r.check(w and "last occurrence takes precedence" in w[0],
                f"{tag}: the warning states that the last occurrence wins", f"{w}")
        r.check(str(lose) not in (w[0] if w else ""),
                f"{tag}: the warning does not spill parameter values")
        r.check(dup["digest"] == only["digest"] != "",
                f"{tag}: the effective physical configuration is the winning value alone",
                f"{dup['digest']} vs {only['digest']}")
        r.check(dup["xml"] == only["xml"] and dup["csv"] == only["csv"],
                f"{tag}: the simulation output equals the winning-value-only run")
        r.check(not any("WARNING" in l for l in dup["xml"]),
                f"{tag}: no warning text leaks into the result document")

    # ---- identical values still warn --------------------------------------
    same = run(b, insert_into(jbof, "DPU_Parameter_Set",
                              elems("Backend_Queue_Depth", 32, 32)), wl)
    r.check(same["rc"] == 0 and len(warnings_for(same, "Backend_Queue_Depth",
                                                 "DPU_Parameter_Set")) == 1,
            "a parameter repeated with the SAME value still warns exactly once",
            same["stderr"][-200:])

    # ---- three occurrences: one warning, last value wins -------------------
    three = run(b, insert_into(jbof, "DPU_Parameter_Set",
                               elems("Backend_Queue_Depth", 4, 8, 32)), wl)
    one_win = run(b, insert_into(jbof, "DPU_Parameter_Set",
                                 elems("Backend_Queue_Depth", 32)), wl)
    r.check(three["rc"] == 0 and len(warnings_for(three, "Backend_Queue_Depth",
                                                  "DPU_Parameter_Set")) == 1,
            "three occurrences produce one warning, not two",
            three["stderr"][-200:])
    r.check(three["digest"] == one_win["digest"] != "",
            "three occurrences still take the LAST value",
            f"{three['digest']} vs {one_win['digest']}")

    # ---- first and last position in the block -----------------------------
    at_end = run(b, insert_into(jbof, "DPU_Parameter_Set",
                                elems("Backend_Queue_Depth", 8, 32), at_end=True), wl)
    r.check(at_end["rc"] == 0 and len(warnings_for(at_end, "Backend_Queue_Depth",
                                                   "DPU_Parameter_Set")) == 1,
            "a duplicate at the END of the block warns exactly once, as at the start",
            at_end["stderr"][-200:])

    # ---- the same name in two legitimate blocks is not a duplicate --------
    # Queue_Fetch_Size is parsed by BOTH the device and the DPU parameter sets.
    # The base fixture only states it on the device, so the DPU's own copy is
    # added here: the point is one name in two blocks, which is not a duplicate
    # of anything, and the condition has to be constructed rather than assumed.
    both = insert_into(jbof, "DPU_Parameter_Set", elems("Queue_Fetch_Size", 2048))
    r.check(len(re.findall(r"<Queue_Fetch_Size>", both)) == 2,
            "the probe really does use Queue_Fetch_Size in two different blocks",
            f"{len(re.findall(r'<Queue_Fetch_Size>', both))} occurrences")
    shared = run(b, both, wl)
    r.check(shared["rc"] == 0, "the two-block configuration runs", shared["stderr"][-200:])
    r.check(not [l for l in shared["stderr"].splitlines()
                 if "WARNING" in l and "Queue_Fetch_Size" in l],
            "a parameter used in two different blocks is not reported as a duplicate",
            shared["stderr"][-200:])

    # ---- repeated ordered-collection members are not duplicates ----------
    block_txt = re.search(r"(\t\t<IO_Flow_Parameter_Set_Synthetic>.*?"
                          r"</IO_Flow_Parameter_Set_Synthetic>\n)", wl, re.S).group(1)
    f1 = sub(block_txt, "Seed", 1)
    f2 = sub(block_txt, "Seed", 99)
    two_flows = run(b, jbof, wl.replace(block_txt, f1 + f2))
    r.check(two_flows["rc"] == 0, "the two-flow scenario runs", two_flows["stderr"][-200:])
    r.check("WARNING" not in two_flows["stderr"],
            "two flow elements in one scenario are a collection, not a duplicate",
            two_flows["stderr"][-300:])

    # ---- derived/base and legacy layouts visit one node more than once ----
    # Legacy: stream fields directly under the flow element, so IOFlowParameterSet
    # and StreamParameterSet both walk that node.  One duplicate, one warning.
    legacy = re.sub(r"[ \t]*<Stream_Details>\n", "", wl)
    legacy = re.sub(r"[ \t]*</Stream_Details>\n", "", legacy)
    legacy_dup = re.sub(r"([ \t]*)<Priority_Class>",
                        r"\g<1><Host_Completion_Check_Delay>1000"
                        r"</Host_Completion_Check_Delay>\n\g<0>", legacy, count=1)
    leg = run(b, jbof, legacy_dup)
    if r.check(leg["rc"] == 0, "the legacy flat workload runs", leg["stderr"][-250:]):
        w = [l for l in leg["stderr"].splitlines()
             if "WARNING" in l and "Host_Completion_Check_Delay" in l]
        r.check(len(w) == 1,
                "a node walked by both the flow parser and the stream parser reports "
                "its duplicate once, not once per pass",
                f"{len(w)} warning(s): {w}")

    # ---- only RECOGNIZED scalars warn -------------------------------------
    # The warning says the last occurrence takes precedence.  For an element no
    # parser reads, that would be a lie: no occurrence takes effect at all.  The
    # same goes for a misspelling, which would be reported as understood, and for
    # a repeated structural block, which is not a scalar parameter.
    def no_warning_case(name, cfg, wl_text, needle):
        res = run(b, cfg, wl_text)
        bad = [l for l in res["stderr"].splitlines()
               if "WARNING" in l and "Duplicate XML parameter" in l and needle in l]
        r.check(not bad, name, f"rc={res['rc']} {bad}")
        return res

    no_warning_case("a repeated UNKNOWN element gets no duplicate-scalar warning",
                    insert_into(jbof, "DPU_Parameter_Set",
                                elems("Totally_Unknown_Thing", 1, 2)), wl,
                    "Totally_Unknown_Thing")
    no_warning_case("a repeated MISSPELLED parameter gets no duplicate-scalar warning -- "
                    "it was never recognized, so nothing of it takes precedence",
                    insert_into(jbof, "DPU_Parameter_Set",
                                elems("Backend_Queue_Dept", 8, 32)), wl,
                    "Backend_Queue_Dept")
    no_warning_case("a repeated STRUCTURAL block is not reported as a duplicated scalar",
                    insert_into(jbof, "Storage_Subsystem_Parameter_Set",
                                "@I@<DPU_Parameter_Set><RDMA_Latency>1000</RDMA_Latency>"
                                "</DPU_Parameter_Set>\n"), wl,
                    "DPU_Parameter_Set")

    # ---- legitimate repeated collections ---------------------------------
    scenario = re.search(r"(\t<IO_Scenario>.*?</IO_Scenario>\n)", wl, re.S)
    if r.check(scenario is not None, "the fixture exposes an IO_Scenario block"):
        blk = scenario.group(1)
        two_scenarios = wl.replace(blk, blk + blk)
        res = no_warning_case("two IO_Scenario elements are a collection, not a duplicate",
                              jbof, two_scenarios, "IO_Scenario")
        r.check("Duplicate XML parameter" not in res["stderr"],
                "two IO_Scenario elements raise no duplicate warning of any kind",
                res["stderr"][-200:])

    zns_dir = REPO / "tests" / "zns" / "C03_finish_partial_zone"
    if r.check(zns_dir.is_dir(), "the ZNS zone-management fixture is present"):
        zns_wl = (zns_dir / "workload.xml").read_text()
        r.check(zns_wl.count("<Op>") >= 2,
                f"that fixture really repeats <Op> ({zns_wl.count('<Op>')} of them)")
        res = run(b, (zns_dir / "ssdconfig.xml").read_text(), zns_wl)
        r.check("Duplicate XML parameter" not in res["stderr"],
                "repeated zone-management operations raise no duplicate warning",
                res["stderr"][-250:])

    # ---- a field only a DERIVED parser reads still counts as recognized ----
    # Average_Request_Size is read by IOFlowParameterSetSynthetic, not by the base
    # -- but the base node is where the check runs, so it has to know about it.
    derived = insert_into(wl, "IO_Flow_Parameter_Set_Synthetic",
                          elems("Average_Request_Size", 8, 16))
    dres = run(b, jbof, derived)
    dw = warnings_for(dres, "Average_Request_Size", "IO_Flow_Parameter_Set")
    r.check(dres["rc"] == 0 and len(dw) == 1,
            "a scalar only the DERIVED flow parser reads is still recognized when the "
            "base parser runs the check",
            f"rc={dres['rc']} {len(dw)} warning(s) {dres['stderr'][-200:]}")

    # ---- two documents, one process ---------------------------------------
    # The simulator parses ssdconfig.xml and then workload.xml into two separate
    # rapidxml documents, the first freed before the second is built -- so the
    # second can land on the same addresses.  A duplicate in EACH must be reported
    # independently; an address-keyed registry that outlived one parse would eat
    # the second.  One process, by construction: two processes could not show this.
    both_docs = run(b,
                    insert_into(jbof, "DPU_Parameter_Set",
                                elems("Backend_Queue_Depth", 8, 32)),
                    insert_into(wl, "Stream_Details",
                                elems("Host_Completion_Check_Delay", 1000, 3000)))
    first = warnings_for(both_docs, "Backend_Queue_Depth", "DPU_Parameter_Set")
    second = warnings_for(both_docs, "Host_Completion_Check_Delay", "Stream_Details")
    r.check(both_docs["rc"] == 0, "the two-document run completes",
            both_docs["stderr"][-200:])
    r.check(len(first) == 1,
            "document 1 (the configuration) reports its duplicate", f"{first}")
    r.check(len(second) == 1,
            "document 2 (the workload) reports its own duplicate independently -- no "
            "state from the first parse suppresses it", f"{second}")
    r.check(len([l for l in both_docs["stderr"].splitlines()
                 if "Duplicate XML parameter" in l]) == 2,
            "exactly two warnings in total: one per document, neither repeated")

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
