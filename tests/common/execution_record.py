#!/usr/bin/env python3
"""One simulator invocation, bound to the binary and inputs that produced it.

T9d-1 and T9d-1b bind a frozen baseline to the INPUT bytes behind it.  What was
still missing is the other half: which executable actually ran, with which
arguments, and whether the artifacts read afterwards really came from THAT run.

WHAT THIS IS NOT.  It is not an experiment framework, a manifest schema or an
orchestration layer.  It is one function that runs the simulator correctly and
one small JSON record describing what happened, for harnesses that want them.

THE HAZARD, measured rather than assumed.  A failing run leaves the previous
run's result document in place: with a reused directory the simulator exits 1,
writes nothing, and a reader that globs for "*_scenario_*.xml" is handed the
EARLIER run's output, byte-identical, with no indication it is stale.  So this
module refuses to infer ownership from a filename:

  * the directory must be new, and must contain no result artifact before the
    run -- checked, not assumed;
  * the result is addressed by its EXACT expected path, which the simulator
    derives deterministically as "<workload stem>_scenario_<n>.xml"
    (main.cpp:396), never by a glob that takes whatever sorts first;
  * a non-zero exit fails before anything is parsed;
  * every artifact a caller declares necessary must exist.

THE BINARY IS HASHED BEFORE IT IS LAUNCHED, and the SAME resolved path is the
one executed -- not a second lookup that might resolve elsewhere.  It is hashed
again afterwards, so a binary swapped mid-run is reported instead of silently
attributed.  Hashing after the fact, which two harnesses did, records whatever
is on disk at the end rather than what produced the results.

THE BINARY HASH IS EXECUTION PROVENANCE, NOT A FROZEN EXPECTATION.  Ordinary
characterization accepts any binary and records which one ran; a future correct
MQSim must stay eligible.  Strict reproduction passes `expected_binary_sha256`
and is refused BEFORE launch when it does not match.

The five identities stay separate and are never merged into one opaque hash:
implementation (commit, path, binary hash), inputs (configuration, workload
identity, trace contents, seeds), invocation (argv, directories, expected
artifacts), observation (exit code, digest, produced artifacts), verification
(the status below).  Paths and directories are execution metadata and must never
leak into the path-independent workload identity.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from live_exec import run_live  # noqa: E402

SCHEMA = "mqsim.execution-record/1"

# Outcomes, in the order they can first be decided.  Anything other than
# ACCEPTED means the execution is not usable as a verified result.
INPUT_VERIFICATION_FAILED = "input-verification-failed"
BINARY_VERIFICATION_FAILED = "binary-verification-failed"
INVOCATION_FAILED = "invocation-failed"
ARTIFACT_MISSING = "artifact-missing"
ARTIFACT_INTEGRITY_FAILED = "artifact-integrity-failed"
PHYSICAL_CONFIG_MISMATCH = "physical-config-mismatch"
CHARACTERIZATION_MISMATCH = "characterization-mismatch"
SEMANTIC_REGRESSION_FAILED = "semantic-regression-failed"
ACCEPTED = "accepted"

#: Statuses that mean "the simulator itself ran and produced its artifacts".
#: A characterization mismatch leaves useful diagnostics but is NOT acceptance.
RAN_SUCCESSFULLY = (CHARACTERIZATION_MISMATCH, SEMANTIC_REGRESSION_FAILED, ACCEPTED)

DIGEST_ELEMENT = re.compile(r'<Physical_Configuration_Provenance\s+Digest="([0-9a-f]{16})"')

RECORD_NAME = "execution_record.json"


class ExecutionProblem(Exception):
    """Raised before or during a run when the execution cannot be trusted.

    Carries the status so a caller can report WHICH stage refused, rather than
    only that something went wrong.
    """

    def __init__(self, status: str, message: str):
        super().__init__(message)
        self.status = status
        self.message = message


# ------------------------------------------------------------------ helpers

def sha256_file(path) -> str:
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


def git_commit(repo: Path) -> str:
    """The commit the tests were taken from, or "" when git cannot answer.

    The return code IS checked: a failed git call used to yield an empty string
    that looked like a legitimate answer.

    `repo` is required to hold `.git` itself (a directory for an ordinary
    checkout, a file for a worktree) BEFORE git is even asked. This was found
    the hard way: `git -C repo rev-parse HEAD` does not
    merely answer or refuse -- git's own discovery walks UPWARD from `repo`
    past a bare source tree with none of its own, happily returning an
    ENCLOSING, unrelated repository's HEAD instead. A standalone source
    archive extracted inside some other git checkout (a CI workspace, a
    user's own dotfiles repo, ...) must never be misattributed to that
    enclosing repository merely because asking from inside it happens to
    get an answer -- see source_identity's own "kind" discriminator, which
    this same check also gates.
    """
    if not (Path(repo) / ".git").exists():
        return ""
    try:
        p = subprocess.run(["git", "-C", str(repo), "rev-parse", "HEAD"],
                           capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return ""
    return p.stdout.strip() if p.returncode == 0 else ""


def _git_is_dirty(repo: Path) -> bool:
    """True unless `git status --porcelain` is confirmed empty.

    Untracked files count (a new source file nobody `git add`ed yet is a
    real difference from the committed tree); gitignored build output,
    logs and the like do not appear here at all under git's own default
    `--porcelain` behaviour, so they never make an otherwise-clean tree
    look dirty (generated artifacts must not unnecessarily invalidate
    source identity). A git call that fails to answer is
    treated as dirty, not clean -- this field must never claim a clean
    tree it could not actually verify.
    """
    try:
        p = subprocess.run(["git", "-C", str(repo), "status", "--porcelain"],
                           capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return True
    return p.returncode != 0 or bool(p.stdout.strip())


#: Written by tests/build/package_source_archive.py at the root of a
#: standalone source distribution; read (and VERIFIED, never merely trusted)
#: by source_content_fingerprint below.
SOURCE_MANIFEST_NAME = "SOURCE_MANIFEST.json"

_source_fingerprint_cache: dict = {}


def invalidate_source_fingerprint_cache(repo: Path) -> None:
    """Drop a cached fingerprint for `repo`, if one exists.

    source_content_fingerprint is cached per resolved repo path for the
    calling process's own lifetime (avoiding unnecessarily rehashing a
    large source tree for every simulator invocation). A caller that
    modifies `repo` during a single run and needs a fresh answer
    afterward must call this first -- the cache has no other
    invalidation trigger.
    """
    _source_fingerprint_cache.pop(str(Path(repo).resolve()), None)


def source_content_fingerprint(repo: Path):
    """A verified, path-independent content identity for a tree with no
    git identity of its own, or None when none can be established.

    Reads `repo`'s own SOURCE_MANIFEST.json -- written once, at archive
    creation time, from `git ls-files` at the commit being packaged (the
    project's own existing, authoritative definition of "source"; no
    separate inclusion/exclusion list is invented here) -- and VERIFIES
    every listed file's actual on-disk content against the hash the
    manifest claims. A release manifest is a CLAIM, not proof, until
    checked: a missing or hash-mismatched file means this tree is not what
    the manifest says it is.

    Returns one of three distinct outcomes, kept separate because they
    mean different things -- a provenance record must distinguish
    VERIFIED from merely UNAVAILABLE, and neither of those is the same as
    ACTIVELY CONTRADICTED):

      - None: no manifest is present at all (a bare tree assembled some
        other way, with neither git metadata nor a packaged manifest) --
        there is nothing to verify a claim against.
      - {"verified": False, "problem": "..."}: a manifest IS present but
        does not match this tree's own actual content -- a missing or
        modified file. Never silently treated the same as "no manifest",
        which would hide exactly the kind of tampering or incomplete
        extraction this check exists to catch.
      - {"verified": True, "fingerprint": ..., "recorded_origin_commit":
        ...}: every manifest-listed file matched. The fingerprint hashes
        the sorted (relative path, verified hash) pairs themselves, so it
        depends only on tree CONTENT, never on the absolute extraction
        path.

    Extra, unlisted files are not independently fatal: ordinary build
    output that accumulates once an extracted tree is actually built and
    used (the compiled binary, build/, .build/, logs, this very process's
    own execution_record.json, ...) does not change which source produced
    anything, and only the manifest's own listed files are ever checked.
    """
    key = str(Path(repo).resolve())
    if key in _source_fingerprint_cache:
        return _source_fingerprint_cache[key]

    manifest_path = Path(repo) / SOURCE_MANIFEST_NAME
    if not manifest_path.is_file():
        return None
    try:
        manifest = json.loads(manifest_path.read_text())
        files = manifest["files"]
        origin_commit = manifest.get("origin_commit", "")
    except (OSError, ValueError, KeyError) as e:
        result = {"verified": False, "problem": f"{SOURCE_MANIFEST_NAME} is unreadable or malformed: {e}"}
        _source_fingerprint_cache[key] = result
        return result
    if not isinstance(files, dict) or not files:
        result = {"verified": False, "problem": f"{SOURCE_MANIFEST_NAME} names no files"}
        _source_fingerprint_cache[key] = result
        return result

    h = hashlib.sha256()
    for rel in sorted(files):
        full = Path(repo) / rel
        if not full.is_file():
            result = {"verified": False, "problem": f"{rel} is listed in the manifest but is absent"}
            _source_fingerprint_cache[key] = result
            return result
        actual = sha256_file(full)
        if actual != files[rel]:
            result = {"verified": False,
                      "problem": f"{rel} hashes {actual[:16]}, the manifest says {files[rel][:16]}"}
            _source_fingerprint_cache[key] = result
            return result
        h.update(rel.encode() + b"\0" + actual.encode() + b"\n")

    result = {"verified": True, "fingerprint": h.hexdigest(), "recorded_origin_commit": origin_commit}
    _source_fingerprint_cache[key] = result
    return result


def source_identity(repo: Path) -> dict:
    """The verified identity of the exact source tree at `repo`.

    Explicitly discriminated by "kind", so a git checkout and a standalone
    archive are never conflated, and so a consumer can tell VERIFIED
    identity from merely-unavailable identity:

      - "git": `repo` itself holds `.git` (see git_commit's own comment for
        why that check, not merely whether git can answer from this cwd,
        decides this). Carries the commit and whether the working tree is
        clean (see _git_is_dirty) -- a modified checkout is never reported
        as identical to its own clean commit.
      - "content-fingerprint": no git identity of its own (whether because
        none exists, or because `repo` sits inside a larger, unrelated
        repository -- the same check excludes both), established instead
        from a verified SOURCE_MANIFEST.json (see source_content_fingerprint).
        Carries the commit the archive was originally packaged from too,
        under its own clearly separate name (recorded_origin_commit) --
        RECORDED, not verified by anything beyond the manifest's own content
        hashes, and never reported as though it were this call's own
        verified "commit".
      - "content-fingerprint-mismatch": a SOURCE_MANIFEST.json is present
        but this tree's own actual content contradicts it (a missing or
        modified file) -- loudly distinct from "unknown": this is a tree
        ACTIVELY shown not to be what it claims, not merely one nothing
        could be established about. Carries "problem" with what disagreed.
      - "unknown": no git identity and no manifest-backed claim could be
        made at all. Never silently treated as any of the above.
    """
    repo = Path(repo)
    if (repo / ".git").exists():
        commit = git_commit(repo)
        if commit:
            return {"kind": "git", "commit": commit, "dirty": _git_is_dirty(repo)}
    fp = source_content_fingerprint(repo)
    if fp is None:
        return {"kind": "unknown"}
    if not fp["verified"]:
        return {"kind": "content-fingerprint-mismatch", "problem": fp["problem"]}
    return {"kind": "content-fingerprint", "fingerprint": fp["fingerprint"],
            "recorded_origin_commit": fp["recorded_origin_commit"]}


def physical_digest(result_xml: str) -> str:
    """The EFFECTIVE digest, read from a run's own output document.

    Never recomputed from the input SSD XML: the digest resolves
    Backend_Queue_Depth's zero sentinel through the subsystem builder's rule, so
    hashing the raw document would answer differently for the same device.
    """
    m = DIGEST_ELEMENT.search(result_xml or "")
    return m.group(1) if m else ""


def resolve_binary(path, expected_sha256: str | None = None) -> tuple[Path, str]:
    """Resolve, check and hash the simulator BEFORE anything is launched.

    Returns the absolute path actually to be executed and its SHA-256, so the
    hash and the launch cannot refer to different files.  `expected_sha256`
    turns this into a strict reproduction check that refuses to run at all on a
    mismatch -- the point being to fail before producing results that would be
    attributed to the wrong build.
    """
    if path is None:
        raise ExecutionProblem(BINARY_VERIFICATION_FAILED,
                               "no simulator binary was named (--binary or MQSIM_BIN)")
    binary = Path(path).resolve()
    if not binary.is_file():
        raise ExecutionProblem(BINARY_VERIFICATION_FAILED,
                               f"no simulator binary at {binary}")
    if not os.access(binary, os.X_OK):
        raise ExecutionProblem(BINARY_VERIFICATION_FAILED,
                               f"the simulator at {binary} is not executable")
    actual = sha256_file(binary)
    if expected_sha256 is not None and actual != expected_sha256:
        raise ExecutionProblem(
            BINARY_VERIFICATION_FAILED,
            f"binary SHA-256 mismatch: expected {expected_sha256}, found {actual}")
    return binary, actual


def fresh_execution_dir(parent: Path, name: str) -> Path:
    """A directory that provably holds no result from an earlier invocation.

    Reusing a workspace is allowed -- some workflows need one -- but each
    invocation gets its own subdirectory, and the subdirectory is required to be
    free of result documents.  That is what stops a previous run's output being
    read as this one's.
    """
    parent.mkdir(parents=True, exist_ok=True)
    workdir = parent / name
    if workdir.exists():
        stale = sorted(p.name for p in workdir.glob("*_scenario_*.xml"))
        if stale:
            raise ExecutionProblem(
                ARTIFACT_INTEGRITY_FAILED,
                f"{workdir} already holds result documents from an earlier run: "
                f"{stale}; refusing to run where ownership would be ambiguous")
    workdir.mkdir(parents=True, exist_ok=True)
    return workdir


def expected_result_name(workload_name: str, scenario: int = 1) -> str:
    """The document the simulator will write, derived the way the simulator does.

    collect_results names it "<workload stem>_scenario_<n>.xml" (main.cpp:396),
    so the exact path is knowable in advance and no glob is needed.
    """
    return f"{Path(workload_name).stem}_scenario_{scenario}.xml"


# ------------------------------------------------------------------ the run

def execute(*, binary, workdir: Path, inputs: dict, argv_tail: list,
            repo: Path, config_name: str = "ssdconfig.xml",
            workload_name: str = "workload.xml",
            required_artifacts: tuple = (), input_identity: dict | None = None,
            expected_input_identity: dict | None = None,
            expected_physical_digest: str | None = None,
            expected_binary_sha256: str | None = None, env: dict | None = None,
            require_success: bool = True,
            scenario: int = 1, timeout: int = 1800,
            label: str | None = None, heartbeat: bool = True,
            heartbeat_interval: float = 3.0,
            progress_stream=None, telemetry: bool = True,
            completion_target: int | None = None) -> dict:
    """Run the simulator once and return a record of exactly what happened.

    The order is deliberate and is the whole point: inputs and binary are
    verified first, the directory is proven free of earlier results, only then
    is anything launched, and only after the exit code, the exact result
    document and every declared artifact are in hand is a status assigned.

    Raises ExecutionProblem at the first stage that refuses.  Callers that want
    a record of the refusal catch it and call `failed_record`.
    """
    # Inputs first: a result must never be produced under one set of inputs and
    # then attributed to another.  The caller states what it verified, and the
    # fields it supplies are checked against it before anything runs.
    if expected_input_identity:
        wrong = {k: (v, (input_identity or {}).get(k))
                 for k, v in expected_input_identity.items()
                 if (input_identity or {}).get(k) != v}
        if wrong:
            raise ExecutionProblem(
                INPUT_VERIFICATION_FAILED,
                "the inputs for this run do not match what was verified: "
                + "; ".join(f"{k}: expected {e!r}, got {g!r}" for k, (e, g) in sorted(wrong.items())))

    binary, binary_sha = resolve_binary(binary, expected_binary_sha256)

    for name, text in inputs.items():
        (workdir / name).write_text(text)

    result_name = expected_result_name(workload_name, scenario)
    result_path = workdir / result_name
    if result_path.exists():
        raise ExecutionProblem(
            ARTIFACT_INTEGRITY_FAILED,
            f"{result_path} exists before the run; it cannot be this invocation's output")

    argv = [str(binary)] + list(argv_tail)
    # stdin is closed because PRINT_ERROR waits on cin.get() before exiting; a
    # run without it would hang rather than fail.
    #
    # run_live() replaces a bare subprocess.run(capture_output=True)
    # here -- the one line every storage/KV/MoE script's own simulator
    # invocation ultimately went through, and so the single highest-leverage
    # place to fix buffered output and missing progress
    # reporting for all of them at once. It prints an immediate [start]
    # line, a periodic [heartbeat] (default every 10s, silence-able via
    # heartbeat=False), writes real stdout/stderr log files inside `workdir`
    # (so they sit next to that invocation's own ssdconfig.xml/workload.xml/
    # result document, not in some separate location), and never raises on
    # a timeout -- which matters here specifically: this function is NOT
    # wrapped in a try/except for subprocess.TimeoutExpired by any of its
    # existing callers (confirmed by reading every current call site), so a
    # timeout here converts back into that exact exception below, preserving
    # the pre-existing contract exactly rather than silently changing it.
    # telemetry_file defaults ON here too, same
    # reasoning as run_live_compat's own default (every call site here
    # invokes MQSim itself) -- before this, KV/MoE invocations through
    # this function got NO simulator-level progress at all, only the
    # plain liveness heartbeat. `completion_target`, when the caller
    # knows the workload's own declared total, turns that into a real
    # completion percentage.
    telemetry_file = (workdir / ".mqsim_telemetry.log") if telemetry else None
    result = run_live(argv, cwd=workdir, stdin=subprocess.DEVNULL, env=env,
                       timeout=timeout, label=label or workdir.name,
                       phase="simulate", heartbeat=heartbeat,
                       heartbeat_interval=heartbeat_interval,
                       log_dir=workdir, progress_stream=progress_stream,
                       telemetry_file=telemetry_file,
                       completion_target=completion_target)
    if result.timed_out:
        raise subprocess.TimeoutExpired(argv, timeout, output=result.stdout_tail,
                                         stderr=result.stderr_tail)
    returncode = result.returncode
    stdout = result.stdout_tail
    stderr = result.stderr_tail

    binary_sha_after = sha256_file(binary) if binary.is_file() else ""
    if binary_sha_after != binary_sha:
        raise ExecutionProblem(
            BINARY_VERIFICATION_FAILED,
            f"the simulator changed during the run: {binary_sha} before, "
            f"{binary_sha_after or 'missing'} after; the results cannot be attributed")

    if returncode != 0:
        if not require_success:
            # An INTENTIONAL negative case: the caller is asserting that this
            # configuration fails.  The outcome is returned rather than raised so
            # the caller can check HOW it failed, and the status still says the
            # invocation failed -- a negative test must never look like success.
            return {
                "schema": SCHEMA,
                "implementation": {"git_commit": git_commit(repo),
                                   "source_identity": source_identity(repo),
                                   "binary_path": str(binary),
                                   "binary_sha256": binary_sha,
                                   "binary_sha256_after_run": binary_sha_after},
                "inputs": dict(input_identity or {}),
                "invocation": {"argv": argv, "working_directory": str(workdir),
                               "expected_result": result_name,
                               "required_artifacts": list(required_artifacts)},
                "observed": {"return_code": returncode,
                             "physical_digest": "", "outputs": {}},
                "status": INVOCATION_FAILED,
                "result_xml": None,
                "stdout": stdout,
                "stderr": stderr,
            }
        raise ExecutionProblem(
            INVOCATION_FAILED,
            f"the simulator exited {returncode}: "
            f"{(stdout + stderr).strip()[-200:]}")

    if not result_path.is_file():
        raise ExecutionProblem(
            ARTIFACT_MISSING,
            f"the run exited 0 but wrote no {result_name}")

    missing = [n for n in required_artifacts if not (workdir / n).is_file()]
    if missing:
        raise ExecutionProblem(ARTIFACT_MISSING,
                               f"required artifacts absent after a clean exit: {missing}")

    result_xml = result_path.read_text()
    digest = physical_digest(result_xml)
    if not digest:
        raise ExecutionProblem(ARTIFACT_INTEGRITY_FAILED,
                               f"{result_name} carries no physical-configuration digest")
    if expected_physical_digest is not None and digest != expected_physical_digest:
        raise ExecutionProblem(
            PHYSICAL_CONFIG_MISMATCH,
            f"physical digest {digest} is not the expected {expected_physical_digest}")

    outputs = {"result": {"path": result_name, "sha256": sha256_file(result_path)}}
    for n in required_artifacts:
        outputs[n] = {"path": n, "sha256": sha256_file(workdir / n)}

    record = {
        "schema": SCHEMA,
        "implementation": {
            "git_commit": git_commit(repo),
            "source_identity": source_identity(repo),
            "binary_path": str(binary),
            "binary_sha256": binary_sha,
            "binary_sha256_after_run": binary_sha_after,
        },
        "inputs": dict(input_identity or {}),
        "invocation": {
            "argv": argv,
            "working_directory": str(workdir),
            "expected_result": result_name,
            "required_artifacts": list(required_artifacts),
        },
        "observed": {
            "return_code": returncode,
            "physical_digest": digest,
            "outputs": outputs,
        },
        # Deliberately not ACCEPTED yet.  The simulator ran and produced its
        # artifacts; whether the RESULT is acceptable is the caller's checks.
        "status": CHARACTERIZATION_MISMATCH,
        "result_xml": result_xml,
        "stdout": stdout,
        "stderr": stderr,
    }
    record["inputs"].setdefault("ssdconfig_sha256", sha256_text(inputs.get(config_name, "")))
    record["inputs"].setdefault("workload_sha256_execution_specific",
                                sha256_text(inputs.get(workload_name, "")))
    return record


def failed_record(status: str, message: str, *, workdir: Path | None = None,
                  argv: list | None = None, repo: Path | None = None) -> dict:
    """A record of an execution that never reached acceptance.

    Written so a refusal leaves evidence rather than nothing, and carrying a
    status that can never be mistaken for success.
    """
    return {
        "schema": SCHEMA,
        "implementation": {"git_commit": git_commit(repo) if repo else "",
                           "source_identity": source_identity(repo) if repo else {"kind": "unknown"}},
        "inputs": {},
        "invocation": {"argv": list(argv or []),
                       "working_directory": str(workdir) if workdir else ""},
        "observed": {},
        "status": status,
        "problem": message,
    }


def finalize(record: dict, status: str, *, notes: dict | None = None) -> dict:
    """Set the verification outcome once the caller's own checks have run."""
    record = dict(record)
    record["status"] = status
    if notes:
        record["verification"] = notes
    return record


def write_record(record: dict, workdir: Path, name: str = RECORD_NAME) -> Path:
    """Write the record atomically, so an interrupted write cannot look complete.

    The large payloads a caller used for its own checks are dropped: a record is
    provenance, not a second copy of the results.
    """
    slim = {k: v for k, v in record.items()
            if k not in ("result_xml", "stdout", "stderr")}
    path = workdir / name
    handle, tmp = tempfile.mkstemp(dir=str(workdir), prefix=".record-", suffix=".tmp")
    try:
        with os.fdopen(handle, "w") as f:
            json.dump(slim, f, indent=2, sort_keys=True)
            f.write("\n")
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        Path(tmp).unlink(missing_ok=True)
        raise
    return path


def read_record(workdir: Path, name: str = RECORD_NAME) -> dict:
    return json.loads((workdir / name).read_text())


def verify_record(record: dict, workdir: Path) -> list:
    """Re-check a record against the artifacts still on disk.

    Catches a record that describes artifacts which have since changed, and a
    record claiming acceptance without the evidence to support it.
    """
    problems = []
    outputs = record.get("observed", {}).get("outputs", {})
    if record.get("status") == ACCEPTED and not outputs:
        problems.append("the record claims acceptance but names no output artifact")
    for role, entry in sorted(outputs.items()):
        path = workdir / entry["path"]
        if not path.is_file():
            problems.append(f"{role}: {entry['path']} is named by the record but absent")
            continue
        actual = sha256_file(path)
        if actual != entry["sha256"]:
            problems.append(f"{role}: {entry['path']} hashes {actual[:16]}, "
                            f"the record says {entry['sha256'][:16]}")
    return problems
