#!/usr/bin/env python3
"""T9d-2c: the full KV runner accepts a result only from a verified invocation.

Thirteen scenarios run through `run_tests.run_flow`, and eight of them never
looked at the exit code.  The failure mode was subtler than accepting a wrong
number: every one of those sites guarded its assertions on `result_xml` being
truthy, so a failed run did not turn the suite RED -- it quietly skipped its
checks and the suite got SMALLER.  A regression that stopped the simulator from
running at all would have looked like a pass with fewer checks.

These controls drive `run_tests.run_flow` itself, not the shared helper in
isolation: a test that only showed the helper behaving would prove nothing about
whether the runner calls it.

Case A needs a stand-in executable, because the real MQSim cannot be made to
exit non-zero while still writing a complete, plausible result document -- which
is exactly the case the old path accepted.
"""
from __future__ import annotations

import argparse
import importlib.util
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


kv = load("kv_rt", HERE / "run_tests.py")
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
  <Request_Count>96</Request_Count>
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
    root = Path(tempfile.mkdtemp(prefix="t9d2c-"))
    try:
        wl = kv.kvsession_xml()

        # ---- the runner has no direct-launch path left ----------------------
        source = (HERE / "run_tests.py").read_text()
        r.check("subprocess.run" not in source,
                "the KV runner holds no direct subprocess launch: every scenario "
                "goes through the execution contract")
        r.check("ex.execute(" in source and "fresh_execution_dir(" in source,
                "and it calls the shared helper rather than reimplementing it")

        # ---- A. non-zero exit that still writes a plausible result ----------
        liar = stand_in(root / "liar.sh",
                        f"cat > workload_scenario_1.xml <<'EOF'\n{RESULT_DOC}EOF\nexit 3\n")
        a = kv.run_flow(liar, wl, root / "case_a")
        r.check((root / "case_a" / "workload_scenario_1.xml").is_file(),
                "A: the stand-in really did write a result document")
        r.check(a["status"] == ex.INVOCATION_FAILED and a["result_xml"] is None,
                "A: a non-zero exit is refused even though a plausible result document "
                "was written", f"[{a['status']}]")
        probe = Result()
        r.check(not kv.ran(probe, "case_a", a) and probe.failed,
                "A: and the runner's guard records a FAILURE rather than silently "
                "skipping the case's assertions")

        # ---- B. clean exit, no expected result ------------------------------
        empty = stand_in(root / "empty.sh",
                         "cat > other_scenario_9.xml <<'EOF'\nnope\nEOF\nexit 0\n")
        b = kv.run_flow(empty, wl, root / "case_b")
        r.check(b["status"] == ex.ARTIFACT_MISSING and b["result_xml"] is None,
                "B: a clean exit without this invocation's result is refused, and "
                "another result-like file is not substituted", f"[{b['status']}]")

        # ---- C. a missing required auxiliary CSV ----------------------------
        c = kv.run_flow(binary, wl, root / "case_c",
                        required=("kvsession.requests.csv", "never_written.csv"))
        r.check(c["status"] == ex.ARTIFACT_MISSING and "never_written.csv" in c["stderr"],
                "C: a declared KV auxiliary artifact that the run did not produce is "
                "refused and named, instead of becoming an empty list", f"[{c['status']}]")

        # ---- D. a stale result in a reused directory ------------------------
        honest = stand_in(root / "honest.sh",
                          f"cat > workload_scenario_1.xml <<'EOF'\n{RESULT_DOC}EOF\nexit 0\n")
        first = kv.run_flow(honest, wl, root / "case_d")
        r.check(first["status"] in ex.RAN_SUCCESSFULLY, "D: a first invocation succeeds")
        stale = root / "case_d" / "workload_scenario_1.xml"
        keep = stale.read_bytes()
        second = kv.run_flow(liar, wl, root / "case_d")
        r.check(second["status"] == ex.ARTIFACT_INTEGRITY_FAILED
                and second["result_xml"] is None,
                "D: a second invocation into a directory already holding a result is "
                "refused, so the earlier document is never read as the new output")
        r.check(stale.read_bytes() == keep, "D: and the earlier result is untouched")

        # ---- E. strict expected binary identity -----------------------------
        try:
            ex.resolve_binary(binary, expected_sha256="a" * 64)
            r.check(False, "E: an unexpected executable identity is refused")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.BINARY_VERIFICATION_FAILED,
                    "E: an unexpected executable identity is refused before execution",
                    e.message[:70])

        # ---- F. a binary modified across its own invocation -----------------
        mutating = root / "mutating.sh"
        stand_in(mutating, f"cat > workload_scenario_1.xml <<'EOF'\n{RESULT_DOC}EOF\n"
                           f"printf '# changed\\n' >> {mutating}\nexit 0\n")
        f = kv.run_flow(mutating, wl, root / "case_f")
        r.check(f["status"] == ex.BINARY_VERIFICATION_FAILED,
                "F: a binary that changes across its own invocation is reported, not "
                "silently attributed", f"[{f['status']}] {f['stderr'][:60]}")

        # ---- G. an input identity that is not this run's --------------------
        good = kv.run_flow(binary, wl, root / "case_g",
                           required=("kvsession.requests.csv",))
        r.check(good["status"] in ex.RAN_SUCCESSFULLY,
                "G: the real run is execution-verified", f"[{good['status']}]")
        gr = Result()
        kv.check_inputs(gr, "case_g", {"workload_identity_sha256": "0" * 64},
                        {"workload_identity_sha256": kv.workload_identity(wl)})
        r.check(gr.failed and "workload identity" in gr.failed[0][0],
                "G: an input identity other than this run's is reported by the "
                "runner's own input check")

        # ---- H. an unexpected physical digest -------------------------------
        hr = Result()
        kv.check_inputs(hr, "case_h", {"physical_digest": "ffffffffffffffff"},
                        {"physical_digest": kv.physical_digest(good["result_xml"])})
        r.check(hr.failed and "PhysicalConfigDigest" in hr.failed[0][0],
                "H: a physical digest other than the expected one is reported")
        r.check(kv.physical_digest(good["result_xml"])
                == good["record"]["observed"]["physical_digest"],
                "H: and the digest compared is the one read from THIS run's result")

        # ---- I. an artifact altered after its record was written ------------
        doc = good["dir"] / "workload_scenario_1.xml"
        original = doc.read_bytes()
        doc.write_bytes(original + b"<!-- edited -->")
        r.check(bool(ex.verify_record(ex.read_record(good["dir"]), good["dir"])),
                "I: an artifact altered after the record was written fails "
                "verification")
        doc.write_bytes(original)
        r.check(not ex.verify_record(ex.read_record(good["dir"]), good["dir"]),
                "I: and verifies again once restored")

        # ---- J. a valid characterization invocation -------------------------
        rec = good["record"]
        r.check(rec["observed"]["return_code"] == 0
                and rec["implementation"]["binary_sha256"]
                == rec["implementation"]["binary_sha256_after_run"]
                == ex.sha256_file(binary)
                and len(rec["implementation"]["git_commit"]) == 40
                and "kvsession.requests.csv" in rec["observed"]["outputs"],
                "J: a valid invocation binds commit, executable, argv, result and the "
                "required artifacts to this execution")
        r.check(rec["invocation"]["expected_result"] == "workload_scenario_1.xml"
                and rec["invocation"]["argv"][0] == str(binary),
                "J: and names the exact result expected and the executable launched")

        # ---- the intentional negative test still works ----------------------
        # A rejected configuration must stay assertable, and must NOT be dressed
        # up as a successful characterization.
        rejecting = stand_in(root / "rejects.sh",
                             "echo 'ERROR:bad Block_Tokens' 1>&2\nexit 1\n")
        neg = kv.run_flow(rejecting, wl, root / "case_neg", expect_failure=True)
        r.check(neg["returncode"] == 1 and "ERROR:" in (neg["stdout"] + neg["stderr"]),
                "negative: an intentionally rejected configuration is still assertable "
                "as exit 1 with its diagnostic", f"rc={neg['returncode']}")
        r.check(neg["status"] == ex.INVOCATION_FAILED and neg["result_xml"] is None,
                "negative: and it is classified as a failed invocation, never as a "
                "characterization result")
        nr = Result()
        r.check(not kv.ran(nr, "case_neg", neg),
                "negative: the positive-path guard still refuses it, so an expected "
                "failure cannot leak into numerical comparison")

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
