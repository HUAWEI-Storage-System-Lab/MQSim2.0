#!/usr/bin/env python3
"""Reordering independent XML siblings must not change anything the run produces.

Every scalar configuration parser in the simulator is a name-dispatch loop over a
block's children -- `for (param = node->first_node(); param; param =
param->next_sibling())` with `strcmp` -- so sibling order is not supposed to
matter.  This pins that: nothing asserts it otherwise, and a parser rewritten to
read positionally, or a new field read from a saved cursor, would pass every
other test in the suite.

HOW A VARIANT IS BUILT.  Both documents are parsed and re-serialized by the SAME
writer, and only one of them has its siblings reversed in between.  Serializing
both ways means indentation and attribute spelling cannot differ between them,
so any difference that shows up is sibling order and nothing else.

WHAT IS NOT REORDERED.  Collections whose order IS their meaning:
MQSim_IO_Scenarios/IO_Scenario, the per-scenario flow elements, and
Zone_Mgmt_Script/Op.  Those are held fixed, and the last check asserts they are
still order-SENSITIVE, so the exclusion is pinned rather than assumed.

THE T1-T6 PARAMETERS ARE INJECTED ON PURPOSE.  Backend_Queue_Depth,
Host_PCIe_Propagation_Delay, Backend_PCIe_Propagation_Delay,
Backend_CQE_Processing_Delay and Host_Completion_Check_Delay are written into the
configuration before reordering, so they are among the siblings that move.  A
configuration that omitted them would reorder nothing that T1-T6 depends on.
"""
from __future__ import annotations

import argparse
import copy
import os
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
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

# Order is meaning for these; they are never reordered.
ORDERED = {
    "MQSim_IO_Scenarios", "IO_Scenario", "Zone_Mgmt_Script", "Op",
    "IO_Flow_Parameter_Set_Synthetic", "IO_Flow_Parameter_Set_Trace_Based",
    "IO_Flow_Parameter_Set_KvGen", "IO_Flow_Parameter_Set_Moe",
    "IO_Flow_Parameter_Set_KV_Session", "IO_Flow_Parameter_Set_ZNS",
}
REQUESTS = 40


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def strip_comments(text: str) -> str:
    """tests/kv/ssdconfig-frozen-reference.xml contains `--` INSIDE an XML comment.

    RapidXML accepts it; ElementTree, correctly, does not.  The frozen file is not
    touched -- comments carry no configuration, and both the baseline and the
    reordered variant are built from the same stripped text, so the comparison is
    unaffected.  Isolated here so the workaround is visible rather than implicit.
    """
    return re.sub(r"<!--.*?-->", "", text, flags=re.S)


def reverse_siblings(elem) -> None:
    for child in list(elem):
        reverse_siblings(child)
    if elem.tag not in ORDERED:
        kids = list(elem)
        if len(kids) > 1:
            for k in kids:
                elem.remove(k)
            for k in reversed(kids):
                elem.append(k)


def normalized(text: str) -> str:
    """Re-serialize unchanged: the control arm of every comparison."""
    return ET.tostring(ET.fromstring(strip_comments(text)), encoding="unicode")


def reordered(text: str) -> str:
    root = ET.fromstring(strip_comments(text))
    reverse_siblings(root)
    return ET.tostring(root, encoding="unicode")


def sub(text: str, tag: str, value) -> str:
    out, n = re.subn(rf"<{tag}>[^<]*</{tag}>", f"<{tag}>{value}</{tag}>", text)
    assert n >= 1, f"tag {tag} not found"
    return out


def with_log(cfg: str) -> str:
    out = cfg.replace("<Enable_ResponseTime_Logging>",
                      "<Enable_PerRequest_Logging>true</Enable_PerRequest_Logging>\n"
                      "\t\t\t<Enable_ResponseTime_Logging>", 1)
    assert out != cfg, "per-request logging anchor not found"
    return out


def with_t_parameters(cfg: str) -> str:
    """Put the T1-T6 fields in the document so they are among the moved siblings."""
    cfg = cfg.replace("<Host_Interface_Request_Processing_Delay>",
                      "<Host_PCIe_Propagation_Delay>250</Host_PCIe_Propagation_Delay>\n"
                      "\t\t\t<Host_Interface_Request_Processing_Delay>", 1)
    cfg, n = re.subn(r"([ \t]*)<DPU_Parameter_Set>\n",
                     r"\g<0>\g<1>\t<Backend_PCIe_Propagation_Delay>500"
                     r"</Backend_PCIe_Propagation_Delay>\n"
                     r"\g<1>\t<Backend_CQE_Processing_Delay>1500"
                     r"</Backend_CQE_Processing_Delay>\n"
                     r"\g<1>\t<Backend_Queue_Depth>32</Backend_Queue_Depth>\n",
                     cfg, count=1)
    assert n == 1, "DPU_Parameter_Set anchor not found"
    return cfg


def run(binary: Path, cfg: str, wl: str) -> dict:
    d = Path(tempfile.mkdtemp(prefix="t8-"))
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
                "out": p.stdout + p.stderr}
    finally:
        shutil.rmtree(d, ignore_errors=True)


def compare(r: Result, binary: Path, label: str, cfg: str, wl: str,
            move_cfg: bool, move_wl: bool) -> None:
    cfg_a, wl_a = normalized(cfg), normalized(wl)
    cfg_b = reordered(cfg) if move_cfg else cfg_a
    wl_b = reordered(wl) if move_wl else wl_a
    if not r.check(cfg_a != cfg_b or wl_a != wl_b,
                   f"{label}: the variant really is reordered"):
        return
    a, b = run(binary, cfg_a, wl_a), run(binary, cfg_b, wl_b)
    if not r.check(a["rc"] == 0 and b["rc"] == 0, f"{label}: both runs complete",
                   f"rc {a['rc']}/{b['rc']} {(a['out'] + b['out'])[-200:]}"):
        return
    r.check(a["digest"] == b["digest"] != "",
            f"{label}: the physical digest is unchanged",
            f"{a['digest']} vs {b['digest']}")
    r.check(a["xml"] == b["xml"],
            f"{label}: every numerical result field is unchanged")
    r.check(a["csv"] == b["csv"],
            f"{label}: per-request timing and completion order are unchanged "
            f"({len(a['csv'])} CSV artifacts)")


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
    single = with_log(with_t_parameters(BASE_CFG))

    for kind in ("SingleSSD", "JBOF", "SplitFTLSimple"):
        cfg = single if kind == "SingleSSD" else sub(
            sub(single, "StorageType", kind), "SSD_Device_Count", 2)
        compare(r, b, f"{kind} configuration reordered", cfg, wl, True, False)
        compare(r, b, f"{kind} workload reordered", cfg, wl, False, True)

    # ---- StorageType after the blocks it selects between ------------------
    # Reversing Storage_Subsystem_Parameter_Set puts StorageType AFTER
    # Device_Parameter_Set and DPU_Parameter_Set.  The topology must still be the
    # configured one, which the digests above already imply; assert it directly.
    jbof = sub(sub(single, "StorageType", "JBOF"), "SSD_Device_Count", 2)
    plain = run(b, normalized(jbof), normalized(wl))
    moved = run(b, reordered(jbof), normalized(wl))
    r.check(plain["rc"] == 0 and moved["rc"] == 0
            and plain["digest"] == moved["digest"],
            "StorageType placed after the device and DPU blocks still selects JBOF",
            f"{plain['digest']} vs {moved['digest']}")
    single_dig = run(b, normalized(single), normalized(wl))["digest"]
    r.check(single_dig != plain["digest"],
            "the comparison is meaningful: JBOF and SingleSSD digest differently",
            f"{single_dig} vs {plain['digest']}")

    # ---- a representative KV-session workload -----------------------------
    sys.path.insert(0, str(REPO / "tests" / "kv"))
    import importlib.util
    spec = importlib.util.spec_from_file_location("kvrt", REPO / "tests" / "kv" / "run_tests.py")
    kvrt = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(kvrt)
    kv_cfg = kvrt.SSDCONFIG.read_text()
    kv_wl = kvrt.kvsession_xml()
    compare(r, b, "KV session configuration reordered", kv_cfg, kv_wl, True, False)
    compare(r, b, "KV session workload reordered", kv_cfg, kv_wl, False, True)

    # Record_Path_Prefix decides both the record and the capture output, so its
    # effective value must not depend on where it sits among its siblings.
    kv_moved = run(b, normalized(kv_cfg), reordered(kv_wl))
    r.check(sorted(kv_moved["csv"]) == sorted(run(b, normalized(kv_cfg),
                                                  normalized(kv_wl))["csv"]),
            "Record_Path_Prefix resolves to the same artifacts wherever it sits "
            "among the workload's independent fields",
            f"{sorted(kv_moved['csv'])}")

    # ---- a representative MoE configuration -------------------------------
    spec = importlib.util.spec_from_file_location("moert", REPO / "tests" / "moe" / "run_tests.py")
    moert = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(moert)
    moe_wl = moert.moe_xml(trace=moert.TRACES / "moe_tiny.jsonl")
    compare(r, b, "MoE configuration reordered", kv_cfg, moe_wl, True, False)
    compare(r, b, "MoE workload reordered", kv_cfg, moe_wl, False, True)

    # ---- ordered collections are still ORDER-SENSITIVE --------------------
    # Two flows with different seeds. Swapping them changes which flow is which,
    # so the result must differ -- otherwise the exclusion above is vacuous.
    block = re.search(r"(\t\t<IO_Flow_Parameter_Set_Synthetic>.*?"
                      r"</IO_Flow_Parameter_Set_Synthetic>\n)", wl, re.S).group(1)
    f1 = sub(sub(block, "Seed", 1), "Total_Requests_To_Generate", REQUESTS)
    f2 = sub(sub(block, "Seed", 99), "Total_Requests_To_Generate", REQUESTS)
    ab = run(b, normalized(single), wl.replace(block, f1 + f2))
    ba = run(b, normalized(single), wl.replace(block, f2 + f1))
    r.check(ab["rc"] == 0 and ba["rc"] == 0, "two-flow runs complete",
            f"rc {ab['rc']}/{ba['rc']} {(ab['out'] + ba['out'])[-200:]}")
    r.check(ab["csv"] != ba["csv"] or ab["xml"] != ba["xml"],
            "flow elements remain ORDER-SENSITIVE -- the exclusion list is not vacuous")
    r.check(ab["digest"] == ba["digest"],
            "but swapping flows leaves the PHYSICAL digest alone: flow order is "
            "workload, not physical configuration")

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
