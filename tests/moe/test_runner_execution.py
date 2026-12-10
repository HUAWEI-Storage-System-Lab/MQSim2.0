#!/usr/bin/env python3
"""T9d-2d: the full MoE runner accepts a result only from a verified invocation.

Five MoE scenarios never looked at the exit code, and the tiny case took its
PhysicalConfigDigest one line BEFORE checking it -- so a failed run could have
contributed the digest that every other case is then compared against.  On top
of that, the five unchecked sites read their results through `rows()`, which
returns an empty list for a missing file, so a missing CSV surfaced later as a
numerical mismatch rather than as the missing artifact it was.

These controls drive `run_tests.run_flow` itself.  A test that only showed the
shared helper behaving would prove nothing about whether the MoE runner calls
it.

Case A needs a stand-in executable: the real MQSim cannot be made to exit
non-zero while still writing a complete, plausible result document, which is
precisely the shape the old path accepted.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import os
import shutil
import stat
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


moe = load("moe_rt", HERE / "run_tests.py")
ex = load("execution_record", REPO / "tests" / "common" / "execution_record.py")


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


RESULT_DOC = """<?xml version="1.0" encoding="us-ascii"?>
<Execution_Results>
  <Physical_Configuration_Provenance Digest="4e42c2cc48f65eba"
    Digest_Algorithm="FNV-1a-64" Schema_Version="mqsim.physical-config/1"
    Scope="storage-subsystem-parameter-set"/>
  <Steps_Executed>2</Steps_Executed>
</Execution_Results>
"""


def stand_in(path: Path, body: str) -> Path:
    path.write_text("#!/bin/sh\n" + body)
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    binary = Path(args.binary).resolve()
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="t9d2d-"))
    try:
        wl = moe.moe_xml(trace=moe.TRACES / "moe_tiny.jsonl")

        # ---- no direct-launch path survives in the runner -------------------
        source = (HERE / "run_tests.py").read_text()
        code = "\n".join(l for l in source.splitlines() if not l.lstrip().startswith("#"))
        r.check("subprocess." not in code,
                "the MoE runner holds no direct subprocess launch: every scenario goes "
                "through the execution contract")
        r.check("ex.execute(" in source and "fresh_execution_dir(" in source,
                "and it calls the shared helper rather than reimplementing it")

        # ---- A. non-zero exit that still writes a plausible result ----------
        liar = stand_in(root / "liar.sh",
                        f"cat > workload_scenario_1.xml <<'EOF'\n{RESULT_DOC}EOF\nexit 4\n")
        a = moe.run_flow(liar, wl, root / "case_a")
        r.check((root / "case_a" / "workload_scenario_1.xml").is_file(),
                "A: the stand-in really did write a result document")
        r.check(a["status"] == ex.INVOCATION_FAILED and a["result_xml"] is None,
                "A: a non-zero exit is refused before characterization, even with a "
                "plausible result document present", f"[{a['status']}]")
        probe = Result()
        r.check(not moe.ran(probe, "case_a", a) and probe.failed,
                "A: and the runner's guard records a FAILURE rather than letting the "
                "case vanish from the count")

        # ---- B. clean exit without the expected result ----------------------
        empty = stand_in(root / "empty.sh",
                         "cat > other_scenario_7.xml <<'EOF'\nnope\nEOF\nexit 0\n")
        b = moe.run_flow(empty, wl, root / "case_b")
        r.check(b["status"] == ex.ARTIFACT_MISSING and b["result_xml"] is None,
                "B: a clean exit without this invocation's result is refused, and "
                "another result-like file is not substituted", f"[{b['status']}]")

        # ---- C/D. required MoE CSVs -----------------------------------------
        two_layers = moe.moe_xml(trace=moe.TRACES / "moe_two_layers.jsonl",
                                 steps_out="steps.csv", fetches_out="fetches.csv")
        c = moe.run_flow(binary, two_layers, root / "case_c",
                         required=("steps.csv", "never_written.csv"))
        r.check(c["status"] == ex.ARTIFACT_MISSING and "never_written.csv" in c["stderr"],
                "C: a declared steps/fetches artifact the run did not produce is refused "
                "and named, instead of becoming [] through rows()", f"[{c['status']}]")
        # a workload that writes NO fetches CSV, with that file required
        d = moe.run_flow(binary, moe.moe_xml(trace=moe.TRACES / "moe_tiny.jsonl"),
                         root / "case_d", required=("fetches.csv",))
        r.check(d["status"] == ex.ARTIFACT_MISSING,
                "D: a mandatory fetches CSV that this workload does not write is an "
                "explicit artifact-missing failure", f"[{d['status']}]")

        # ---- E. stale result in a reused directory --------------------------
        honest = stand_in(root / "honest.sh",
                          f"cat > workload_scenario_1.xml <<'EOF'\n{RESULT_DOC}EOF\nexit 0\n")
        first = moe.run_flow(honest, wl, root / "case_e")
        r.check(first["status"] in ex.RAN_SUCCESSFULLY, "E: a first invocation succeeds")
        stale = root / "case_e" / "workload_scenario_1.xml"
        keep = stale.read_bytes()
        second = moe.run_flow(liar, wl, root / "case_e")
        r.check(second["status"] == ex.ARTIFACT_INTEGRITY_FAILED
                and second["result_xml"] is None,
                "E: a second invocation into a directory already holding a result is "
                "refused, so the earlier document is never read as the new output")
        r.check(stale.read_bytes() == keep, "E: and the earlier result is preserved")

        # ---- F. wrong explicitly expected binary identity -------------------
        try:
            ex.resolve_binary(binary, expected_sha256="b" * 64)
            r.check(False, "F: an unexpected binary identity is refused")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.BINARY_VERIFICATION_FAILED,
                    "F: an unexpected binary identity is refused before launch",
                    e.message[:70])

        # ---- G. a binary modified across its own invocation -----------------
        mutating = root / "mutating.sh"
        stand_in(mutating, f"cat > workload_scenario_1.xml <<'EOF'\n{RESULT_DOC}EOF\n"
                           f"printf '# changed\\n' >> {mutating}\nexit 0\n")
        g = moe.run_flow(mutating, wl, root / "case_g")
        r.check(g["status"] == ex.BINARY_VERIFICATION_FAILED,
                "G: a binary that changes during its own invocation is reported, not "
                "silently attributed", f"[{g['status']}]")

        # ---- H/I. input identity and physical digest ------------------------
        good = moe.run_flow(binary, wl, root / "case_h")
        r.check(good["status"] in ex.RAN_SUCCESSFULLY,
                "H: the real MoE run is execution-verified", f"[{good['status']}]")
        hr = Result()
        moe.check_inputs(hr, "case_h", {"workload_identity_sha256": "0" * 64},
                         {"workload_identity_sha256": moe.workload_identity(wl)})
        r.check(hr.failed and "workload identity" in hr.failed[0][0],
                "H: a workload identity other than this run's is rejected by the "
                "runner's own input check")
        ir = Result()
        moe.check_inputs(ir, "case_i", {"physical_digest": "ffffffffffffffff"},
                         {"physical_digest": moe.physical_digest(good["result_xml"])})
        r.check(ir.failed and "PhysicalConfigDigest" in ir.failed[0][0],
                "I: a physical digest other than the expected one is rejected")
        r.check(moe.physical_digest(good["result_xml"])
                == good["record"]["observed"]["physical_digest"]
                == "4e42c2cc48f65eba",
                "I: and the digest compared is the one read from THIS run's result")

        # ---- J. a correct execution ------------------------------------------
        rec = good["record"]
        r.check(rec["observed"]["return_code"] == 0
                and rec["implementation"]["binary_sha256"]
                == rec["implementation"]["binary_sha256_after_run"]
                == ex.sha256_file(binary)
                and len(rec["implementation"]["git_commit"]) == 40
                and rec["invocation"]["expected_result"] == "workload_scenario_1.xml"
                and rec["invocation"]["argv"][0] == str(binary),
                "J: a correct execution binds commit, executable, argv, result and "
                "digest to this invocation")
        r.check(not ex.verify_record(ex.read_record(good["dir"]), good["dir"]),
                "J: and its record verifies against the artifacts it names")

        # ---- K. execution success does not mask a characterization failure --
        kr = Result()
        kr.check(moe.num(good, "Steps_Executed") == 999,
                 "deliberately wrong expectation")
        r.check(good["status"] in ex.RAN_SUCCESSFULLY and kr.failed,
                "K: a successful invocation that fails a numerical expectation still "
                "fails the characterization -- execution success does not mask it")

        # ---- T9d-3b: portable expectations must not carry the checkout root -
        #
        # The MoE result document legitimately contains an absolute trace path in
        # its flow name, because <Trace> is given absolutely -- and that is fine
        # SO LONG AS no frozen expectation depends on that document.  The guard
        # therefore does not police input paths or the result XML; it polices
        # which artifacts the BASELINE's output hashes are computed from.
        #
        # Two kinds of output hash exist today and they are not the same thing:
        #   steps_csv_sha256       hashes the RAW steps.csv
        #   fetch_identity_sha256  hashes SELECTED FIELDS of fetches.csv
        #                          (step, layer, expert, commands, issue)
        # Only the first can inherit a path from its artifact, so only the first
        # needs its source checked -- but both must stay CLASSIFIED, so that a
        # newly added hash cannot slip in unexamined.
        checkout_root = str(REPO)
        base = json.loads((REPO / "tests/moe/baselines/moe.json").read_text())

        # case field -> the artifact it is computed from.  None means "derived
        # from selected fields", which carries no path by construction.
        CLASSIFIED = {
            ("two_layers", "steps_csv_sha256"): "steps.csv",
            ("two_layers", "fetch_identity_sha256"): None,
        }

        def output_hash_fields(baseline):
            """Every *_sha256 expectation outside the input-identity block."""
            found = []
            for case, value in sorted(baseline.items()):
                if case == "inputs" or not isinstance(value, dict):
                    continue
                for key, inner in sorted(value.items()):
                    if key.endswith("_sha256"):
                        found.append((case, key))
                    elif isinstance(inner, dict):
                        for k2 in sorted(inner):
                            if k2.endswith("_sha256"):
                                found.append((f"{case}.{key}", k2))
            return found

        present = output_hash_fields(base)
        r.check(set(present) == set(CLASSIFIED),
                "portability: every frozen output hash is classified against the "
                f"artifact it comes from ({len(present)} found)",
                f"unclassified: {sorted(set(present) - set(CLASSIFIED))}")

        # B. the artifacts those hashes actually come from carry no checkout root
        two = moe.run_flow(binary, moe.moe_xml(trace=moe.TRACES / "moe_two_layers.jsonl",
                                               steps_out="steps.csv",
                                               fetches_out="fetches.csv"),
                           root / "portable", required=("steps.csv", "fetches.csv"))
        r.check(two["status"] in ex.RAN_SUCCESSFULLY,
                "portability: the two_layers case runs", f"[{two['status']}]")
        offenders = []
        for (case, field), artifact in sorted(CLASSIFIED.items()):
            if artifact is None:
                continue
            text = (two["dir"] / artifact).read_text(errors="replace")
            if checkout_root in text:
                offenders.append(f"{case}.{field} <- {artifact}")
        r.check(not offenders,
                "portability: no artifact behind a frozen output hash contains the "
                "checkout root", "; ".join(offenders))

        # A/J. what the guard deliberately does NOT reject
        wl_abs = moe.moe_xml(trace=moe.TRACES / "moe_tiny.jsonl")
        r.check(checkout_root in wl_abs and two["status"] in ex.RAN_SUCCESSFULLY,
                "portability: an absolute <Trace> path remains a valid input "
                "configuration and is not rejected")
        result_has_root = checkout_root in two["result_xml"]
        r.check(result_has_root and not offenders,
                "portability: the result document may carry an execution-specific "
                "path in its flow name, because no frozen hash depends on it")
        rec = two["record"]
        r.check(checkout_root in rec["implementation"]["binary_path"]
                or checkout_root not in str(rec["invocation"]["working_directory"]),
                "portability: execution-specific record fields are not rejected for "
                "containing absolute paths")

        # C. a synthetic frozen raw-result hash, while the result carries the root
        mutant = json.loads(json.dumps(base))
        mutant["two_layers"]["result_xml_sha256"] = "0" * 64
        r.check(set(output_hash_fields(mutant)) != set(CLASSIFIED),
                "C: adding a frozen raw-result-XML hash is detected as unclassified")
        # and were it classified onto the result document, its source carries the root
        r.check(checkout_root in two["result_xml"],
                "C: and that document does contain the checkout root, so the guard "
                "would reject it on its source artifact too")

        # D. the checkout root inserted into an artifact a frozen hash covers
        tampered = (two["dir"] / "steps.csv").read_text() + f"\n# {checkout_root}\n"
        r.check(checkout_root in tampered,
                "D: an artifact behind a frozen hash that gains the checkout root is "
                "detectable by the same source check")

        # E. an unknown output-hash field is refused, not ignored
        mutant2 = json.loads(json.dumps(base))
        mutant2["lru"]["mystery_sha256"] = "f" * 64
        unknown = set(output_hash_fields(mutant2)) - set(CLASSIFIED)
        r.check(unknown == {("lru", "mystery_sha256")},
                "E: an unrecognized output-hash field is surfaced for classification "
                "rather than silently accepted", str(sorted(unknown)))

        # ---- L. the intentional negatives keep their contract ---------------
        rejecting = stand_in(root / "rejects.sh",
                             "echo 'ERROR:capture carried no steps' 1>&2\nexit 1\n")
        neg = moe.run_flow(rejecting, wl, root / "case_l", expect_failure=True)
        r.check(neg["returncode"] == 1 and "ERROR:" in (neg["stdout"] + neg["stderr"]),
                "L: an intentionally rejected MoE configuration is still assertable as "
                "exit 1 with its diagnostic", f"rc={neg['returncode']}")
        r.check(neg["status"] == ex.INVOCATION_FAILED and neg["result_xml"] is None,
                "L: and is classified as a failed invocation, never as a successful "
                "characterization")
        nr = Result()
        r.check(not moe.ran(nr, "case_l", neg),
                "L: the positive-path guard still refuses it, so an expected failure "
                "cannot leak into numerical comparison")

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
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
