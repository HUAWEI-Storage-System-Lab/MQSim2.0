#!/usr/bin/env python3
"""T9d-1 negative controls for the frozen input-identity contract.

The baselines now record WHICH bytes produced them.  This file proves those
records can fail: each case mutates a disposable copy of an input and checks
that the identity comparison rejects it, naming the input that moved.

WHY NO SIMULATOR RUNS HERE.  Every one of these mismatches is detected at the
pre-execution boundary -- the hashes are compared before a result is believed --
so re-running the simulator would add minutes and prove nothing extra.  The
positive side of the contract is exercised by the real suites, which run the
simulator and then check the same fields.

Nothing committed is mutated: every case copies the input into a temporary
directory first.
"""
from __future__ import annotations

import argparse
import importlib.util
import os
import shutil
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent


def load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def flip_one_byte(src: Path, dst: Path) -> Path:
    """A copy differing in exactly one byte, still a well-formed file.

    The last newline becomes a space: the document still parses, so a rejection
    is about content identity rather than about a file that broke.
    """
    data = bytearray(src.read_bytes())
    for i in range(len(data) - 1, -1, -1):
        if data[i] == 0x0A:
            data[i] = 0x20
            break
    else:
        data[-1] ^= 0x01
    dst.write_bytes(bytes(data))
    return dst


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    r = Result()

    kv = load("kv_rt", REPO / "tests" / "kv" / "run_tests.py")
    moe = load("moe_rt", REPO / "tests" / "moe" / "run_tests.py")
    import json
    kvgen_base = json.loads((REPO / "tests/kv/baselines/kvgen.json").read_text())
    kvses_base = json.loads((REPO / "tests/kv/baselines/kvsession.json").read_text())
    moe_base = json.loads((REPO / "tests/moe/baselines/moe.json").read_text())

    work = Path(tempfile.mkdtemp(prefix="t9d1-neg-"))
    try:
        # ---- H: the real, unmutated inputs all match -----------------------
        r.check(kv.file_sha256(kv.SSDCONFIG)
                == kvgen_base["inputs"]["ssdconfig_sha256"],
                "control: the frozen SSD configuration matches its recorded hash")
        r.check(kv.file_sha256(kv.TRACE) == kvgen_base["trace_sha256"],
                "control: the frozen KvGen trace matches its recorded hash")
        r.check(kv.workload_identity(kv.kvgen_xml(limit=6, max_io=1024))
                == kvgen_base["inputs"]["workload_identity_sha256"],
                "control: the KvGen workload identity matches")
        r.check(kv.workload_identity(kv.kvsession_xml())
                == kvses_base["inputs"]["workload_identity_sha256"],
                "control: the KV-session workload identity matches")
        for case, name in sorted(moe_base["inputs"]["case_trace"].items()):
            r.check(moe.file_sha256(moe.TRACES / name)
                    == moe_base["inputs"]["trace_sha256"][name],
                    f"control: MoE case {case} trace {name} matches its recorded hash")

        # ---- A: one byte of the frozen SSD configuration -------------------
        bad_cfg = flip_one_byte(kv.SSDCONFIG, work / "ssdconfig.xml")
        r.check(kv.file_sha256(bad_cfg) != kvgen_base["inputs"]["ssdconfig_sha256"],
                "A: a one-byte change to the SSD configuration is detected")
        r.check(kv.SSDCONFIG.read_bytes() != bad_cfg.read_bytes()
                and kv.file_sha256(kv.SSDCONFIG)
                == kvgen_base["inputs"]["ssdconfig_sha256"],
                "A: and the committed configuration is left untouched")

        # ---- B: a KV input trace -------------------------------------------
        bad_trace = flip_one_byte(kv.TRACE, work / "conversation_trace.jsonl")
        r.check(kv.file_sha256(bad_trace) != kvgen_base["trace_sha256"],
                "B: a one-byte change to the KvGen trace is detected")

        # ---- C: a MoE JSONL trace ------------------------------------------
        tiny_name = moe_base["inputs"]["case_trace"]["tiny"]
        bad_moe = flip_one_byte(moe.TRACES / tiny_name, work / tiny_name)
        r.check(moe.file_sha256(bad_moe)
                != moe_base["inputs"]["trace_sha256"][tiny_name],
                "C: a one-byte change to a MoE trace is detected")

        # ---- D: a MoE store-order CSV --------------------------------------
        # Not applicable, and deliberately not faked: no case in the MoE suite
        # sets <Store_Order>, so there is no such input to bind an identity to.
        # Inventing a hash for an unused input would assert nothing.  If a case
        # ever uses one, the identity block gains a store_order_sha256 field and
        # this becomes a real control.
        # Decided from the workload the suite actually generates, not from the
        # source text -- this comment itself mentions the element name.
        generated = moe.moe_xml(trace=moe.TRACES / tiny_name)
        r.check("<Store" + "_Order>" not in generated,
                "D: the MoE workloads this suite generates set no store-order input, "
                "so no store-order identity is recorded -- not applicable, not invented")
        r.check("store_order_sha256" not in str(moe_base["inputs"]),
                "D: and the baseline records no store-order hash for an input no case "
                "uses")

        # ---- E: a workload parameter and a workload seed -------------------
        r.check(kv.workload_identity(kv.kvgen_xml(limit=5, max_io=1024))
                != kvgen_base["inputs"]["workload_identity_sha256"],
                "E: changing a workload parameter (Limit 6 -> 5) changes the "
                "workload identity")
        r.check(kv.workload_identity(kv.kvsession_xml(seed=1))
                != kvses_base["inputs"]["workload_identity_sha256"],
                "E: changing the address-layout seed (0 -> 1) changes the "
                "KV-session workload identity")
        r.check(moe.workload_identity(moe.moe_xml(trace=moe.TRACES / tiny_name, gpu_cache=4))
                != moe_base["inputs"]["workload_identity_sha256"]["tiny"],
                "E: changing a MoE workload parameter changes its workload identity")

        # A workload naming a DIFFERENT trace must not keep the same identity,
        # even though only the path element changes: the substitution is by
        # content, so different contents give a different identity.
        other = moe_base["inputs"]["case_trace"]["concurrency"]
        r.check(moe.workload_identity(moe.moe_xml(trace=moe.TRACES / other))
                != moe_base["inputs"]["workload_identity_sha256"]["tiny"],
                "E: naming a different trace changes the workload identity")
        # ... and an edited trace at an UNCHANGED path changes it too, which a
        # path-based identity could never have caught.
        shutil.copy(moe.TRACES / tiny_name, work / "same_name.jsonl")
        before = moe.workload_identity(moe.moe_xml(trace=work / "same_name.jsonl"))
        flip_one_byte(moe.TRACES / tiny_name, work / "same_name.jsonl")
        after = moe.workload_identity(moe.moe_xml(trace=work / "same_name.jsonl"))
        r.check(before != after,
                "E: editing a trace in place, with its path unchanged, changes the "
                "workload identity -- content identity, not path identity")

        # ---- T9d-1b: every MoE case, not just the first ---------------------
        # A trace hash alone does not bind a result.  "tiny" and "lru" read
        # byte-identical traces and differ only in Gpu_Cache_Experts, so the
        # workload identity is what separates them.
        wl = moe_base["inputs"]["workload_identity_sha256"]
        cases = moe.case_workloads()
        r.check(set(wl) == set(cases) and len(wl) == 10,
                f"every MoE workload configuration is bound, not only the first "
                f"({len(wl)} of {len(cases)})",
                f"baseline {sorted(set(wl) ^ set(cases))}")
        r.check(all(moe.workload_identity(x) == wl[k] for k, x in cases.items()),
                "control: every MoE case's workload identity matches the baseline")

        # tiny and splitting.xfer1024_maxio33792 ARE the same document -- 1024 and
        # 33792 are the defaults -- so equal hashes are correct here, and both
        # keys stay recorded rather than being collapsed into one.
        r.check(wl["tiny"] == wl["splitting.xfer1024_maxio33792"]
                and moe.moe_xml(trace=moe.TRACES / tiny_name)
                == moe.moe_xml(trace=moe.TRACES / tiny_name, xfer_kib=1024, max_io=33792),
                "control: tiny and splitting.xfer1024_maxio33792 share an identity "
                "because they generate the same document, and both remain recorded")
        r.check(len(set(wl.values())) == 9,
                "control: the other nine configurations are distinct",
                f"{len(set(wl.values()))} distinct of {len(wl)}")

        # A: a meaningful splitting parameter
        r.check(moe.workload_identity(moe.moe_xml(trace=moe.TRACES / tiny_name,
                                                  xfer_kib=512, max_io=33792))
                not in wl.values(),
                "per-case A: changing Xfer_KiB in splitting changes its workload identity")
        # B: a meaningful lru parameter
        r.check(moe.workload_identity(moe.moe_xml(trace=moe.TRACES / "moe_lru.jsonl",
                                                  gpu_cache=5)) != wl["lru"],
                "per-case B: changing Gpu_Cache_Experts in lru changes its workload identity")
        # C: a meaningful two_layers parameter
        r.check(moe.workload_identity(moe.moe_xml(trace=moe.TRACES / "moe_two_layers.jsonl",
                                                  steps_out="steps.csv",
                                                  fetches_out="fetches.csv",
                                                  max_io=256)) != wl["two_layers"],
                "per-case C: changing Max_IO_Sectors in two_layers changes its workload identity")
        # D: a meaningful concurrency parameter
        r.check(moe.workload_identity(moe.moe_xml(
                    trace=moe.TRACES / "moe_concurrency.jsonl", fetches_out="fetches.csv",
                    ssds=4, inflight=2, max_io=256, placement="LAYER_MAJOR"))
                not in wl.values(),
                "per-case D: changing Max_Inflight_Experts in concurrency changes its identity")
        # G: one case validated against another's expected identity must fail
        r.check(wl["lru"] != wl["two_layers"]
                and moe.workload_identity(cases["lru"]) != wl["two_layers"],
                "per-case G: a case checked against a different case's expected identity fails")

        # ---- F: a physical configuration with a different digest -----------
        if args.binary:
            binary = Path(args.binary).resolve()
            t3 = load("t3", REPO / "tests/storage/test_t3_physical_config_digest.py")
            frozen = kv.SSDCONFIG.read_text()
            moved = frozen.replace("<Seed>321</Seed>", "<Seed>322</Seed>")
            r.check(moved != frozen, "F: the device-seed substitution applies")
            got, _ = t3.digest_of(binary, moved, kv.kvsession_xml())
            r.check(got != "" and got != kvgen_base["inputs"]["physical_digest"],
                    "F: a physical configuration with a different effective digest is "
                    "detected", f"baseline {kvgen_base['inputs']['physical_digest']}, "
                                f"observed {got}")
            same, _ = t3.digest_of(binary, frozen, kv.kvsession_xml())
            r.check(same == kvgen_base["inputs"]["physical_digest"],
                    "F: and the frozen configuration still yields the recorded digest",
                    f"observed {same}")
        else:
            r.check(False, "F: physical-digest control needs --binary",
                    "pass --binary to run the digest cases")

        # ---- G: same bytes, different checkout path ------------------------
        elsewhere = work / "another" / "checkout" / "tests" / "kv"
        elsewhere.mkdir(parents=True)
        shutil.copy(kv.SSDCONFIG, elsewhere / kv.SSDCONFIG.name)
        r.check(kv.file_sha256(elsewhere / kv.SSDCONFIG.name)
                == kvgen_base["inputs"]["ssdconfig_sha256"],
                "G: the same bytes under a different path keep the same identity")
        moved_trace = work / "another" / tiny_name
        shutil.copy(moe.TRACES / tiny_name, moved_trace)
        r.check(moe.workload_identity(moe.moe_xml(trace=moved_trace))
                == moe_base["inputs"]["workload_identity_sha256"]["tiny"],
                "G: and a workload naming that moved trace keeps its identity -- the "
                "baseline is not pinned to a checkout path")

        # ---- a missing input must fail, not be skipped ---------------------
        try:
            kv.workload_identity("<Trace>/nonexistent/absent.jsonl</Trace>")
            r.check(False, "a missing input file is rejected")
        except FileNotFoundError:
            r.check(True, "a missing input file is rejected rather than silently "
                          "hashed as a path")

        for what, _ in r.passed:
            print(f"  PASS  {what}")
        for what, detail in r.failed:
            print(f"  FAIL  {what}")
            if detail:
                print(f"          {detail}")
        print(f"  {len(r.passed)} passed, {len(r.failed)} failed")
        print("RESULT: " + ("FAIL" if r.failed else "PASS"))
        return 1 if r.failed else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
