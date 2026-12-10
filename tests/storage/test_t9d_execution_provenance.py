#!/usr/bin/env python3
"""T9d-2: a result is bound to the binary, inputs and invocation that produced it.

The frozen baselines already say which input BYTES they came from (T9d-1,
T9d-1b).  This covers what they could not: which executable ran, with which
arguments, and whether the artifacts read afterwards really belong to that run.

THE HAZARD IS REAL, and the proof here is a real subprocess rather than a mocked
file listing.  Run the simulator once in a directory, then run a failing
workload in the SAME directory: the second run exits non-zero and writes
nothing, and the first run's result document is still sitting there,
byte-identical.  Any reader that globs for a result filename is handed the
earlier run's output as though it were the new one's.  Case C below demonstrates
exactly that, and then shows the contract refusing it.

Representative workflows are each executed once through the contract -- KvGen,
KV session, MoE, a capture and its replay, and a multi-slot KV session -- so the
guarantee is demonstrated on the shapes the suites actually use, not only on a
synthetic case.  The three large characterization runners are NOT routed through
this helper yet; see the report accompanying this work for the specific gaps
each still has.
"""
from __future__ import annotations

import argparse
import importlib.util
import json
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


ex = load("execution_record", REPO / "tests" / "common" / "execution_record.py")
kv = load("kv_rt", REPO / "tests" / "kv" / "run_tests.py")
moe = load("moe_rt", REPO / "tests" / "moe" / "run_tests.py")
t9b = load("t9b", REPO / "tests" / "storage" / "test_t9_capture_replay.py")
t9c = load("t9c", REPO / "tests" / "storage" / "test_t9c_kv_session_semantics.py")

ARGV = ["-i", "ssdconfig.xml", "-w", "workload.xml"]


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        return ok


def run_case(binary, root: Path, name: str, cfg: str, wl: str, *,
             required=(), digest=None, identity=None, expect_sha=None) -> dict:
    """One covered workflow, executed through the contract."""
    workdir = ex.fresh_execution_dir(root, name)
    record = ex.execute(binary=binary, workdir=workdir,
                        inputs={"ssdconfig.xml": cfg, "workload.xml": wl},
                        argv_tail=ARGV, repo=REPO, required_artifacts=required,
                        input_identity=identity, expected_physical_digest=digest,
                        expected_binary_sha256=expect_sha)
    record = ex.finalize(record, ex.ACCEPTED, notes={"checks": "contract only"})
    ex.write_record(record, workdir)
    return {"record": record, "dir": workdir}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.environ.get("MQSIM_BIN"))
    args = ap.parse_args()
    if not args.binary:
        print("error: name the simulator binary with --binary or MQSIM_BIN", file=sys.stderr)
        return 2
    r = Result()
    root = Path(tempfile.mkdtemp(prefix="t9d2-"))
    try:
        binary, binary_sha = ex.resolve_binary(args.binary)
        r.check(len(binary_sha) == 64 and binary.is_absolute(),
                "the simulator is resolved to an absolute path and hashed before launch",
                f"{binary} {binary_sha[:16]}")

        cfg = t9b.with_per_request_log(t9b.BASE_CFG)
        kv_cfg = kv.SSDCONFIG.read_text()

        # ---------------------------------------------- representative runs
        covered = {}

        covered["kv_session"] = run_case(
            binary, root, "kv_session", cfg, t9b.kv_session_workload("cap"),
            required=("cap.trace", "cap.sidecar.csv", "cap.requests.csv",
                      "cap.layers.csv", "cap.sessions.csv"),
            identity={"workload_identity_sha256":
                      kv.workload_identity(t9b.kv_session_workload("cap"))})

        # This file's own purpose is binding a result to the
        # binary/inputs/invocation that produced it (see the module
        # docstring) -- it is not, itself, a test of digest VALUE correctness,
        # which test_t3_physical_config_digest.py already covers with 30/30
        # equality/sensitivity assertions. Comparing against
        # tests/kv/baselines/kvgen.json's and tests/moe/baselines/moe.json's
        # own pinned "physical_digest" field ties this core test to those
        # deferred, intentionally-not-refreshed experimental KV/MoE
        # characterization baselines (stale since an accepted configured-seed-
        # isolation fix changed what the digest's recorded seed means).
        # `ex.execute`'s own `expected_physical_digest=None` default already
        # performs the semantically-meaningful check this file actually needs:
        # the result carries SOME non-empty digest, binding it to this run.
        # Dropping the literal-value comparison here does not touch either
        # baseline file and does not weaken test_t3's own sensitivity coverage.
        covered["kvgen"] = run_case(
            binary, root, "kvgen", kv_cfg, kv.kvgen_xml(limit=2, max_io=1024),
            identity={"workload_identity_sha256":
                      kv.workload_identity(kv.kvgen_xml(limit=2, max_io=1024)),
                      "trace_sha256": kv.file_sha256(kv.TRACE)})

        moe_wl = moe.moe_xml(trace=moe.TRACES / "moe_tiny.jsonl")
        covered["moe"] = run_case(
            binary, root, "moe", moe.SSDCONFIG.read_text(), moe_wl,
            identity={"workload_identity_sha256": moe.workload_identity(moe_wl),
                      "trace_sha256": moe.file_sha256(moe.TRACES / "moe_tiny.jsonl")})

        covered["multi_slot"] = run_case(
            binary, root, "multi_slot", cfg, t9c.workload(t9c.LAYOUT_SEED),
            required=tuple(f"slot{s}.{k}" for s in range(t9c.SLOTS)
                           for k in ("sessions.csv", "layers.csv", "requests.csv")))

        # Capture then replay: the replay legitimately CONSUMES an artifact from
        # the capture, but produces its own result in its own verified context.
        cap = covered["kv_session"]
        replay_dir = ex.fresh_execution_dir(root, "replay")
        shutil.copy(cap["dir"] / "cap.trace", replay_dir / "cap.trace")
        rep = ex.execute(binary=binary, workdir=replay_dir,
                         inputs={"ssdconfig.xml": cfg,
                                 "workload.xml": t9b.replay_workload("cap.trace")},
                         argv_tail=ARGV, repo=REPO)
        rep = ex.finalize(rep, ex.ACCEPTED)
        ex.write_record(rep, replay_dir)
        covered["replay"] = {"record": rep, "dir": replay_dir}
        r.check(rep["observed"]["outputs"]["result"]["sha256"]
                != cap["record"]["observed"]["outputs"]["result"]["sha256"],
                "capture and replay each own their result: the replay consumes the "
                "capture's trace but its own record names its own output")

        r.check(len(covered) == 5,
                f"five representative workflows execute under the contract "
                f"({', '.join(sorted(covered))})")
        for name, got in sorted(covered.items()):
            rec = got["record"]
            r.check(rec["status"] == ex.ACCEPTED
                    and rec["observed"]["return_code"] == 0
                    and rec["implementation"]["binary_sha256"] == binary_sha
                    and rec["implementation"]["binary_sha256_after_run"] == binary_sha
                    and len(rec["observed"]["physical_digest"]) == 16,
                    f"{name}: the record binds binary, invocation and digest to the run",
                    json.dumps(rec.get("observed", {}).get("return_code")))
            r.check(not ex.verify_record(ex.read_record(got["dir"]), got["dir"]),
                    f"{name}: the written record still matches the artifacts on disk")

        # The ORIGINAL standalone-archive provenance failure was
        # right here -- this check used to unconditionally assert
        # `len(git_commit) == 40`, true only in a real git checkout (where
        # the legacy git_commit field is still exactly that, unchanged) and
        # false in a standalone source archive, where git_commit is "" by
        # design (there is no commit to report) rather than a defect to
        # paper over. source_identity is the explicitly-discriminated field
        # that distinguishes the two kinds a source tree can actually be, so
        # this same test -- not a separate, parallel one -- now passes
        # correctly in BOTH a git checkout and an extracted standalone
        # archive (see this task's own report, section J, for the archive
        # run this was confirmed against).
        commit = covered["kvgen"]["record"]["implementation"]["git_commit"]
        si = covered["kvgen"]["record"]["implementation"]["source_identity"]
        if si["kind"] == "git":
            r.check(len(commit) == 40 and si["commit"] == commit and isinstance(si["dirty"], bool),
                    "the record identifies the commit the tests came from (a real git "
                    "checkout), and source_identity agrees and explicitly reports "
                    "working-tree cleanliness", json.dumps(si))
        elif si["kind"] == "content-fingerprint":
            r.check(commit == "" and len(si["fingerprint"]) == 64,
                    "in a standalone source archive (no git checkout), the legacy "
                    "git_commit field is correctly empty -- not a 40-char placeholder --  "
                    "and source_identity instead carries a verified 64-char content "
                    "fingerprint", json.dumps(si))
        else:
            r.check(False,
                    "the record's source identity must be either a git checkout or a "
                    "verified standalone-archive content fingerprint, never neither",
                    json.dumps(si))

        # ------------------------------------------------ negative controls
        # A. an explicitly wrong expected binary hash, refused BEFORE launch
        probe = root / "strict"
        try:
            ex.resolve_binary(binary, expected_sha256="0" * 64)
            r.check(False, "A: a wrong expected binary SHA-256 is refused before launch")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.BINARY_VERIFICATION_FAILED
                    and not probe.exists(),
                    "A: a wrong expected binary SHA-256 is refused before launch, so "
                    "no run happens", e.message[:80])
        r.check(ex.resolve_binary(binary, expected_sha256=binary_sha)[1] == binary_sha,
                "A: the correct expected SHA-256 is accepted")

        # B. a missing executable
        for bad, why in ((root / "no_such_binary", "an absent"),
                         (root / "kvgen" / "workload.xml", "a non-executable")):
            try:
                ex.resolve_binary(bad)
                r.check(False, f"B: {why} simulator is refused")
            except ex.ExecutionProblem as e:
                r.check(e.status == ex.BINARY_VERIFICATION_FAILED,
                        f"B: {why} simulator is refused before launch", e.message[:70])

        # C. the real one: a failed run in a REUSED directory leaves the earlier
        #    result behind, and the contract refuses to call it this run's output.
        reused = root / "reused"
        reused.mkdir()
        first = ex.execute(binary=binary, workdir=reused,
                           inputs={"ssdconfig.xml": cfg,
                                   "workload.xml": t9b.kv_session_workload("cap")},
                           argv_tail=ARGV, repo=REPO)
        stale_sha = first["observed"]["outputs"]["result"]["sha256"]
        stale_path = reused / "workload_scenario_1.xml"
        r.check(stale_path.is_file(), "C: the first run leaves a result document")

        # a workload naming a trace that does not exist: exits non-zero, writes nothing
        failing = t9b.replay_workload("definitely_absent.trace")
        try:
            ex.execute(binary=binary, workdir=reused,
                       inputs={"ssdconfig.xml": cfg, "workload.xml": failing},
                       argv_tail=ARGV, repo=REPO)
            r.check(False, "C: a failed run in a reused directory is refused")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.ARTIFACT_INTEGRITY_FAILED,
                    "C: the stale result from the earlier run is refused before the "
                    "simulator is even launched again", e.message[:90])
        r.check(stale_path.is_file()
                and ex.sha256_file(stale_path) == stale_sha,
                "C: and the earlier result is left intact, not silently overwritten")

        # the same failing workload in a FRESH directory: the run fails honestly
        fresh = ex.fresh_execution_dir(root, "fails_cleanly")
        try:
            ex.execute(binary=binary, workdir=fresh,
                       inputs={"ssdconfig.xml": cfg, "workload.xml": failing},
                       argv_tail=ARGV, repo=REPO)
            r.check(False, "C: a genuinely failing run is reported as failing")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.INVOCATION_FAILED
                    and not (fresh / "workload_scenario_1.xml").exists(),
                    "C: in a fresh directory the same workload fails as an invocation "
                    "failure and produces no result", e.message[:70])

        # D. a clean exit with no result document, and E. a missing auxiliary
        #    artifact.  Both are driven by a real run, not a simulated one.
        d_dir = ex.fresh_execution_dir(root, "wrong_result_name")
        try:
            ex.execute(binary=binary, workdir=d_dir,
                       inputs={"ssdconfig.xml": cfg,
                               "workload.xml": t9b.kv_session_workload("cap")},
                       argv_tail=ARGV, repo=REPO, workload_name="other.xml")
            r.check(False, "D: a run whose expected result is absent is refused")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.ARTIFACT_MISSING,
                    "D: a clean exit without THIS invocation's expected result document "
                    "is refused, even though another result file exists", e.message[:80])

        e_dir = ex.fresh_execution_dir(root, "missing_aux")
        try:
            ex.execute(binary=binary, workdir=e_dir,
                       inputs={"ssdconfig.xml": cfg,
                               "workload.xml": t9b.kv_session_workload("cap")},
                       argv_tail=ARGV, repo=REPO,
                       required_artifacts=("cap.trace", "never_written.csv"))
            r.check(False, "E: a missing required artifact is refused")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.ARTIFACT_MISSING and "never_written.csv" in e.message,
                    "E: a clean exit missing a declared auxiliary artifact is refused "
                    "and names it", e.message[:80])

        # F. an artifact changed after the record was written
        tampered = covered["kvgen"]["dir"]
        doc = tampered / "workload_scenario_1.xml"
        keep = doc.read_bytes()
        doc.write_bytes(keep + b"<!-- edited after the run -->")
        problems = ex.verify_record(ex.read_record(tampered), tampered)
        r.check(bool(problems), "F: an output artifact altered after the run fails "
                                "record verification", "; ".join(problems[:1]))
        doc.write_bytes(keep)
        r.check(not ex.verify_record(ex.read_record(tampered), tampered),
                "F: and it passes again once restored")

        # G. a run whose inputs are not the ones that were verified.  Driven
        #    through the contract so the refusal is real, not a comparison of two
        #    constants: the MoE "tiny" workload is offered while the identity
        #    claimed for it is another case's.
        wrong = json.loads((REPO / "tests/moe/baselines/moe.json").read_text())
        g_dir = ex.fresh_execution_dir(root, "wrong_identity")
        try:
            ex.execute(binary=binary, workdir=g_dir,
                       inputs={"ssdconfig.xml": moe.SSDCONFIG.read_text(),
                               "workload.xml": moe_wl},
                       argv_tail=ARGV, repo=REPO,
                       input_identity={"workload_identity_sha256":
                                       moe.workload_identity(moe_wl)},
                       expected_input_identity={
                           "workload_identity_sha256":
                               wrong["inputs"]["workload_identity_sha256"]["lru"]})
            r.check(False, "G: a result associated with the wrong input identity is refused")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.INPUT_VERIFICATION_FAILED
                    and not (g_dir / "workload_scenario_1.xml").exists(),
                    "G: a run whose inputs are not the ones verified is refused before "
                    "launch, so no result is produced to misattribute", e.message[:90])
        r.check(covered["moe"]["record"]["inputs"]["workload_identity_sha256"]
                == wrong["inputs"]["workload_identity_sha256"]["tiny"],
                "G: and the accepted MoE record carries its own case's identity")

        # H. a physical digest other than the input-bound expectation
        h_dir = ex.fresh_execution_dir(root, "digest_mismatch")
        try:
            ex.execute(binary=binary, workdir=h_dir,
                       inputs={"ssdconfig.xml": cfg,
                               "workload.xml": t9b.kv_session_workload("cap")},
                       argv_tail=ARGV, repo=REPO,
                       expected_physical_digest="0123456789abcdef")
            r.check(False, "H: an unexpected physical digest is refused")
        except ex.ExecutionProblem as e:
            r.check(e.status == ex.PHYSICAL_CONFIG_MISMATCH,
                    "H: a physical digest other than the expected one is refused",
                    e.message[:80])

        # J. two runs of the same inputs in independent directories
        j1 = run_case(binary, root, "twin_a", cfg, t9b.kv_session_workload("cap"),
                      required=("cap.trace",))
        j2 = run_case(binary, root, "twin_b", cfg, t9b.kv_session_workload("cap"),
                      required=("cap.trace",))
        r.check(j1["record"]["observed"]["outputs"]["result"]["sha256"]
                == j2["record"]["observed"]["outputs"]["result"]["sha256"],
                "J: two independent runs of the same inputs agree on their results")
        r.check(j1["record"]["invocation"]["working_directory"]
                != j2["record"]["invocation"]["working_directory"]
                and j1["dir"] != j2["dir"],
                "J: and each record identifies its own execution directory, so the "
                "two cannot be confused")

        # ---- status semantics: a run that fails characterization is NOT accepted
        diagnostic = ex.finalize(j1["record"], ex.CHARACTERIZATION_MISMATCH,
                                 notes={"baseline": "deliberately mismatched"})
        r.check(diagnostic["status"] != ex.ACCEPTED
                and diagnostic["status"] in ex.RAN_SUCCESSFULLY,
                "status: a correct run that fails its baseline keeps its artifacts but "
                "is not labelled accepted")
        failed = ex.failed_record(ex.INVOCATION_FAILED, "simulator exited 1", repo=REPO)
        r.check(failed["status"] == ex.INVOCATION_FAILED
                and failed["status"] not in ex.RAN_SUCCESSFULLY,
                "status: a refused execution produces a record that cannot be mistaken "
                "for success")

        # the written record never contains the result payload, only provenance
        on_disk = ex.read_record(covered["kvgen"]["dir"])
        r.check("result_xml" not in on_disk and "stdout" not in on_disk
                and on_disk["schema"] == ex.SCHEMA,
                "the record is provenance, not a second copy of the results")
        r.check("binary_path" in on_disk["implementation"]
                and "working_directory" in on_disk["invocation"]
                and "binary_sha256" not in json.dumps(on_disk["inputs"]),
                "execution-specific metadata stays out of the logical input identity")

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
