#!/usr/bin/env python3
"""The physical-configuration digest identifies effective configuration, not syntax.

T3.  Every result document now carries a Physical_Configuration_Provenance element
naming the physical configuration the run resolved.  The digest is taken over the
EFFECTIVE parameter set -- the values after parsing, defaults and validation,
re-serialized -- so it is immune to how the configuration was written and
sensitive to what the configuration means.

WHAT THIS PINS, through real runs:

  determinism   the same effective configuration always digests the same, however
                it was spelled, wherever it was run from, and whatever the files
                were called;
  sensitivity   a change to a parameter that changes the physical model moves it;
  exclusion     a change to the workload, or to a filename, does not.

MULTI-DEVICE SCOPE, stated because it limits what the last group can assert:
StorageSubsystemParameterSet holds ONE static SSD_Device_Configuration shared by
every backend, so per-backend configuration differences are not representable in
this build and the digest cannot distinguish them -- there is nothing to
distinguish.  What is representable, and is asserted here, is the device COUNT
and the subsystem TYPE.  Device order carries no configuration difference while
one configuration is shared, so no ordering assertion is made rather than a
vacuous one.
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
DIGEST = re.compile(r'<Physical_Configuration_Provenance\s+Digest="([0-9a-f]{16})"'
                    r'\s+Digest_Algorithm="([^"]*)"\s+Schema_Version="([^"]*)"\s+Scope="([^"]*)"\s*/>')


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def digest_of(binary: Path, cfg: str, wl: str, *, cfg_name="ssdconfig.xml",
              wl_name="workload.xml", root: Path | None = None) -> tuple[str, str]:
    """Run once and return (digest, whole provenance element). Temp dir each time."""
    d = Path(tempfile.mkdtemp(prefix="t3-", dir=str(root) if root else None))
    try:
        (d / cfg_name).write_text(cfg)
        (d / wl_name).write_text(wl)
        p = run_live_compat([str(binary), "-i", cfg_name, "-w", wl_name], cwd=d, timeout=1800, label=f"{_MqsimPath(__file__).stem}:digest_of")
        out = sorted(d.glob("*_scenario_*.xml"))
        if not out:
            return "", f"rc={p.returncode} {(p.stdout + p.stderr)[-160:]}"
        m = DIGEST.search(out[0].read_text())
        return (m.group(1), m.group(0)) if m else ("", "no provenance element")
    finally:
        shutil.rmtree(d, ignore_errors=True)


def sub(text: str, tag: str, value) -> str:
    out, n = re.subn(rf"<{tag}>[^<]*</{tag}>", f"<{tag}>{value}</{tag}>", text)
    assert n >= 1, f"tag {tag} not found"
    return out


def drop(text: str, tag: str) -> str:
    out, n = re.subn(rf"[ \t]*<{tag}>[^<]*</{tag}>\s*\n", "", text)
    assert n == 1, f"tag {tag} not found exactly once ({n})"
    return out


def put_dpu(text: str, tag: str, value) -> str:
    """Set a DPU parameter, inserting it when the shipped configuration omits it."""
    if re.search(rf"<{tag}>[^<]*</{tag}>", text):
        return sub(text, tag, value)
    out, n = re.subn(r"([ \t]*)<DPU_Parameter_Set>\n",
                     rf"\g<0>\g<1>\t<{tag}>{value}</{tag}>\n", text, count=1)
    assert n == 1, "DPU_Parameter_Set block not found"
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    r = Result()

    base, elem = digest_of(binary, BASE_CFG, BASE_WL)
    if not r.check(len(base) == 16, "baseline run emits a 16-hex-digit digest", elem):
        print("RESULT: FAIL")
        return 1
    r.check('Digest_Algorithm="FNV-1a-64"' in elem,
            "the element names its hash algorithm", elem)
    r.check('Schema_Version="mqsim.physical-config/1"' in elem,
            "the element names its canonicalization schema version", elem)
    r.check('Scope="storage-subsystem-parameter-set"' in elem,
            "the element names the scope the digest covers", elem)

    # ---- determinism ----------------------------------------------------
    r.check(digest_of(binary, BASE_CFG, BASE_WL)[0] == base,
            "D: a repeated run of the same configuration digests the same")
    alt_root = Path(tempfile.mkdtemp(prefix="t3-elsewhere-"))
    try:
        r.check(digest_of(binary, BASE_CFG, BASE_WL, root=alt_root)[0] == base,
                "D: running from a different working directory digests the same")
    finally:
        shutil.rmtree(alt_root, ignore_errors=True)
    r.check(digest_of(binary, BASE_CFG.replace("\t", "        "), BASE_WL)[0] == base,
            "D: re-indenting the configuration digests the same")
    r.check(digest_of(binary, BASE_CFG.replace("<Storage_Subsystem_Parameter_Set>",
                                               "<!-- a comment -->\n<Storage_Subsystem_Parameter_Set>"),
                      BASE_WL)[0] == base,
            "D: adding an XML comment digests the same")
    r.check(digest_of(binary, BASE_CFG, BASE_WL,
                      cfg_name="renamed-config.xml", wl_name="renamed-workload.xml")[0] == base,
            "X: renaming the configuration and workload files -- and so the output file -- "
            "digests the same")

    # explicit default vs omitted field: the shipped value IS the default
    r.check(digest_of(binary, drop(BASE_CFG, "Static_Wearleveling_Threshold"), BASE_WL)[0] == base,
            "D: omitting a field whose shipped value is its default digests the same as "
            "stating it -- the digest is of effective values, not of syntax")

    # reorder two independent sibling elements
    reordered = BASE_CFG
    m1 = re.search(r"[ \t]*<Dynamic_Wearleveling_Enabled>[^<]*</Dynamic_Wearleveling_Enabled>\n", reordered)
    m2 = re.search(r"[ \t]*<Static_Wearleveling_Enabled>[^<]*</Static_Wearleveling_Enabled>\n", reordered)
    if m1 and m2:
        a, b = m1.group(0), m2.group(0)
        reordered = reordered.replace(a + b, b + a, 1)
        r.check(reordered != BASE_CFG and digest_of(binary, reordered, BASE_WL)[0] == base,
                "D: swapping two independent configuration elements digests the same")

    # ---- sensitivity ----------------------------------------------------
    for tag, value, why in (
        ("Page_No_Per_Block", 4096, "S: a NAND geometry parameter"),
        # Widened, not narrowed: the shipped workload pins Channel_IDs 0..15, and a
        # smaller channel count makes the CONFIGURATION invalid rather than testing
        # the digest.
        ("Flash_Channel_Count", 32, "S: a physical topology parameter"),
        ("GC_Exec_Threshold", "0.1", "S: a GC policy parameter"),
        ("Static_Wearleveling_Threshold", 50, "S: a wear-levelling policy parameter"),
        ("Data_Cache_Capacity", 268435456, "S: a cache/buffering parameter"),
        ("Seed", 4242, "S: the device's own RNG seed, which drives GC/WL victim selection"),
    ):
        try:
            changed = sub(BASE_CFG, tag, value)
        except AssertionError:
            r.check(False, f"{why} ({tag}) exists in the shipped configuration", "tag absent")
            continue
        got, detail = digest_of(binary, changed, BASE_WL)
        r.check(got != "" and got != base, f"{why} ({tag}) changes the digest",
                f"base {base} vs {got} {detail}")

    # physical model selection
    got, detail = digest_of(binary, sub(BASE_CFG, "StorageType", "JBOF"), BASE_WL)
    r.check(got != "" and got != base, "S: the storage subsystem type changes the digest",
            f"base {base} vs {got} {detail}")

    # ---- exclusions: the workload is not physical ------------------------
    for tag, value, why in (
        ("Seed", 999, "X: a workload random seed"),
        ("Average_Request_Size", 16, "X: a workload request size"),
        ("Read_Percentage", 90, "X: a workload read/write mix"),
        ("Priority_Class", "LOW", "X: a workload priority label"),
    ):
        try:
            changed_wl = sub(BASE_WL, tag, value)
        except AssertionError:
            r.check(False, f"{why} ({tag}) exists in the shipped workload", "tag absent")
            continue
        got, detail = digest_of(binary, BASE_CFG, changed_wl)
        r.check(got == base, f"{why} ({tag}) does NOT change the digest",
                f"base {base} vs {got} {detail}")

    # ---- multi-device ----------------------------------------------------
    jbof2 = sub(sub(BASE_CFG, "StorageType", "JBOF"), "SSD_Device_Count", 2)
    jbof4 = sub(sub(BASE_CFG, "StorageType", "JBOF"), "SSD_Device_Count", 4)
    d2, _ = digest_of(binary, jbof2, BASE_WL)
    d2b, _ = digest_of(binary, jbof2, BASE_WL)
    d4, _ = digest_of(binary, jbof4, BASE_WL)
    r.check(d2 != "" and d2 == d2b, "M: an identical multi-device topology digests the same")
    r.check(d4 != "" and d2 != d4, "M: changing the backend device count changes the digest",
            f"{d2} vs {d4}")
    split2, _ = digest_of(binary, sub(sub(BASE_CFG, "StorageType", "SplitFTLSimple"),
                                      "SSD_Device_Count", 2), BASE_WL)
    r.check(split2 != "" and split2 != d2,
            "M: JBOF and SplitFTLSimple at the same device count are distinguishable",
            f"{d2} vs {split2}")
    # a backend-affecting DPU parameter
    dpu, _ = digest_of(binary, sub(jbof2, "Backend_PCIe_Lane_Count", 8), BASE_WL)
    r.check(dpu != "" and dpu != d2,
            "M: a DPU-side backend fabric parameter changes the digest", f"{d2} vs {dpu}")

    # ---- effective backend queue depth (T3.2) ----------------------------
    # A configured zero is the builder's "not stated" sentinel, not a depth of
    # zero.  All three spellings of "use the default" therefore describe ONE
    # device and must digest alike -- otherwise the digest identifies how the
    # configuration was written rather than what it resolves to, which is the
    # whole point of T3.  A genuinely different depth must still separate.
    qd_omitted = d2                          # BASE_CFG omits the field entirely
    qd_default, _ = digest_of(binary, put_dpu(jbof2, "Backend_Queue_Depth", 64), BASE_WL)
    qd_zero, _ = digest_of(binary, put_dpu(jbof2, "Backend_Queue_Depth", 0), BASE_WL)
    qd_other, _ = digest_of(binary, put_dpu(jbof2, "Backend_Queue_Depth", 128), BASE_WL)
    r.check(qd_default != "" and qd_default == qd_omitted,
            "Q: stating the default backend queue depth digests the same as omitting it",
            f"omitted {qd_omitted} vs explicit-64 {qd_default}")
    r.check(qd_zero != "" and qd_zero == qd_omitted,
            "Q: the zero sentinel digests the same as omitting the field -- the digest "
            "carries the EFFECTIVE depth the builder resolves, not the configured one",
            f"omitted {qd_omitted} vs sentinel-0 {qd_zero}")
    r.check(qd_other != "" and qd_other != qd_omitted,
            "Q: a genuinely different backend queue depth still changes the digest -- "
            "resolving the sentinel normalizes spelling, never distinct configurations",
            f"omitted {qd_omitted} vs 128 {qd_other}")
    # The resolution is a property of the parameter, not of the subsystem type, so
    # the sentinel never survives into the digest even where the field goes unused.
    single_zero, _ = digest_of(binary, put_dpu(BASE_CFG, "Backend_Queue_Depth", 0), BASE_WL)
    r.check(single_zero != "" and single_zero == base,
            "Q: the sentinel resolves identically under SingleSSD, where the backend "
            "queue depth is never consulted",
            f"baseline {base} vs sentinel-0 {single_zero}")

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
