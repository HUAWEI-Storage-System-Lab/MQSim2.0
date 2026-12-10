#!/usr/bin/env python3
"""T9d-2b: the KV fast gate enforces execution validity, not just file presence.

The gate used to capture the simulator's return code and never look at it.  A
run that exited non-zero but left a plausible workload_scenario_1.xml behind --
the previous run's, in a reused directory -- was parsed and compared against the
frozen baseline as though it were this run's output.

These controls drive the GATE's own execution boundary, `fast_gate.run`, not the
shared helper in isolation.  A test that only showed the helper behaving would
prove nothing about whether the gate calls it, so each case below goes through
`fast_gate.run` or counts invocations made by a real gate pass.

Case A uses a disposable stand-in executable that writes a convincing result
document and then exits non-zero.  That is the exact shape the old gate accepted
and the one no amount of file-presence checking can catch.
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


gate = load("fast_gate", HERE / "fast_gate.py")
ex = load("execution_record", REPO / "tests" / "common" / "execution_record.py")
kv = load("kv_rt", HERE / "run_tests.py")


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


def stand_in(path: Path, *, body: str) -> Path:
    """A disposable executable standing in for the simulator.

    Needed because the real MQSim cannot be made to exit non-zero while still
    writing a complete, plausible result document -- which is precisely the case
    the gate used to accept.
    """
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
    root = Path(tempfile.mkdtemp(prefix="t9d2b-"))
    try:
        cfg = kv.SSDCONFIG
        wl = kv.kvsession_xml()

        # ---- the gate has no direct-launch path left ------------------------
        source = (HERE / "fast_gate.py").read_text()
        r.check("subprocess" not in source,
                "the gate holds no direct subprocess path: every launch goes through "
                "the shared execution contract")
        r.check("ex.execute(" in source and "ex.fresh_execution_dir(" in source,
                "and it calls the shared helper rather than reimplementing it")

        # ---- A. non-zero exit that still writes a plausible result ----------
        liar = stand_in(root / "liar.sh", body=(
            f"cat > workload_scenario_1.xml <<'EOF'\n{RESULT_DOC}EOF\n"
            "exit 3\n"))
        a = gate.run(liar, wl, root, "case_a", cfg)
        wrote = (root / "case_a" / "workload_scenario_1.xml").is_file()
        r.check(wrote, "A: the stand-in really did write a result document",
                "the control is only meaningful if the file exists")
        r.check(a["status"] == ex.INVOCATION_FAILED and a["xml"] is None,
                "A: a non-zero exit is rejected even though a plausible result "
                "document was written", f"{a['status']}: {a['problem'][:60]}")
        failures = []
        r.check(not gate.execution_ok(a, "case_a", failures) and failures,
                "A: and the gate's own guard refuses to proceed to any comparison")

        # ---- B. clean exit, no expected result ------------------------------
        empty = stand_in(root / "empty.sh", body=(
            "cat > some_other_output.xml <<'EOF'\nnot the result\nEOF\n"
            "exit 0\n"))
        b = gate.run(empty, wl, root, "case_b", cfg)
        r.check((root / "case_b" / "some_other_output.xml").is_file(),
                "B: another result-like file exists in the directory")
        r.check(b["status"] == ex.ARTIFACT_MISSING and b["xml"] is None,
                "B: a clean exit without THIS invocation's expected result is rejected, "
                "and the other file is not substituted", f"{b['status']}")

        # ---- C. a stale result in a reusable parent -------------------------
        honest = stand_in(root / "honest.sh", body=(
            f"cat > workload_scenario_1.xml <<'EOF'\n{RESULT_DOC}EOF\n"
            "exit 0\n"))
        first = gate.run(honest, wl, root, "case_c", cfg)
        r.check(first["status"] in ex.RAN_SUCCESSFULLY,
                "C: a first invocation succeeds and leaves its result")
        stale = root / "case_c" / "workload_scenario_1.xml"
        stale_bytes = stale.read_bytes()
        # a second invocation into the SAME directory, which previously would
        # have read the document above as its own output
        second = gate.run(liar, wl, root, "case_c", cfg)
        r.check(second["status"] == ex.ARTIFACT_INTEGRITY_FAILED
                and second["xml"] is None,
                "C: a second invocation into a directory already holding a result is "
                "refused, so the earlier document is never read as the new output",
                f"{second['status']}")
        r.check(stale.read_bytes() == stale_bytes,
                "C: and the earlier result is left untouched")

        # ---- D. wrong expected binary identity ------------------------------
        try:
            ex.resolve_binary(binary, expected_sha256="f" * 64)
            r.check(False, "D: a wrong expected binary identity is rejected")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.BINARY_VERIFICATION_FAILED,
                    "D: a wrong expected binary identity is rejected before execution",
                    e.message[:70])

        # ---- E. valid execution, wrong input identity -----------------------
        # The gate's own input check, fed an identity that is not this run's.
        good = gate.run(binary, wl, root, "case_e", cfg,
                        required=("kvsession.requests.csv",))
        r.check(good["status"] in ex.RAN_SUCCESSFULLY,
                "E: the real simulator run is execution-verified",
                f"{good['status']}: {good['problem'][:60]}")
        failures = []
        made = gate.verify_inputs(kv, "case_e",
                                  {"workload_identity_sha256": "0" * 64}, {
                                      "workload_identity_sha256":
                                          kv.workload_identity(wl)}, failures)
        r.check(made == 1 and failures
                and "workload identity" in failures[0],
                "E: an input identity that is not this run's is reported by the gate's "
                "own input check", "; ".join(failures[:1])[:90])

        # ---- F. a physical digest other than the expectation ----------------
        failures = []
        gate.verify_inputs(kv, "case_f",
                           {"physical_digest": "ffffffffffffffff"},
                           {"physical_digest":
                                kv.physical_digest(good["xml"])}, failures)
        r.check(failures and "PhysicalConfigDigest" in failures[0],
                "F: a physical digest other than the expected one is reported",
                "; ".join(failures[:1])[:90])
        r.check(kv.physical_digest(good["xml"]) == good["record"]["observed"]["physical_digest"],
                "F: and the digest compared is the one read from THIS run's result")

        # ---- record correctness while the artifacts exist -------------------
        rec_path = good["dir"] / ex.RECORD_NAME
        r.check(rec_path.is_file(), "the invocation writes an execution record")
        on_disk = ex.read_record(good["dir"])
        r.check(not ex.verify_record(on_disk, good["dir"]),
                "the record verifies against the artifacts it names")
        r.check(on_disk["implementation"]["binary_sha256"]
                == on_disk["implementation"]["binary_sha256_after_run"]
                == ex.sha256_file(binary),
                "the record binds the binary hashed before and after the run")
        r.check(on_disk["invocation"]["argv"][0] == str(binary)
                and on_disk["invocation"]["expected_result"] == "workload_scenario_1.xml",
                "the record names the executable launched and the exact result expected")
        r.check("kvsession.requests.csv" in on_disk["observed"]["outputs"],
                "required auxiliary artifacts are recorded as outputs of this run")

        # ---- G/§7. every invocation of a REAL gate pass is protected ------
        # Counted at the gate's own boundary during an actual run, rather than
        # inferred from reading one call site.  Every launch must come back with
        # an execution record, which only the protected path produces.
        launched, protected = [], []
        real_run = gate.run

        def counting(binary_, xml_, parent_, name_, cfg_, **kw):
            launched.append(name_)
            out = real_run(binary_, xml_, parent_, name_, cfg_, **kw)
            if out["record"] is not None:
                protected.append(name_)
            return out

        gate.run = counting
        argv = sys.argv[:]
        sys.argv = ["fast_gate.py", "--binary", str(binary)]
        try:
            rc = gate.main()
        finally:
            gate.run = real_run
            sys.argv = argv

        r.check(rc == 0, "G: the gate still passes on the valid frozen fixtures",
                f"exit {rc}")
        r.check(len(launched) == 3 and sorted(launched) == ["kvgen", "kvsession", "moe_tiny"],
                f"§7: the gate makes exactly three simulator invocations "
                f"({sorted(launched)})")
        r.check(protected == launched,
                "§7: and every one of them completed through the protected path, "
                f"producing an execution record ({len(protected)} of {len(launched)})")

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
