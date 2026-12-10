#!/usr/bin/env python3
"""ZNS test harness for MQSim.

Discovers tests under tests/zns/<CategoryID>_<name>/, runs the MQSim binary,
and evaluates assertions defined in each test's expected.json file.

See tests/zns/README.md for the assertion schema and CLI options.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "common"))
from live_exec import run_live  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[2]
TESTS_DIR = Path(__file__).resolve().parent
RUNS_DIR = TESTS_DIR / "_runs"

DEFAULT_TIMEOUT_SECONDS = 120


# ---------------------------------------------------------------------------
# Binary discovery
# ---------------------------------------------------------------------------

def discover_mqsim_binary() -> Path:
    env = os.environ.get("MQSIM_BIN")
    if env:
        path = Path(env)
        if path.is_file():
            return path
        raise FileNotFoundError(f"MQSIM_BIN points to non-existent file: {env}")

    candidates = [REPO_ROOT / "MQSim.exe", REPO_ROOT / "MQSim"]
    for candidate in candidates:
        if candidate.is_file():
            return candidate

    raise FileNotFoundError(
        "Could not find MQSim binary. Set MQSIM_BIN env var or place MQSim/MQSim.exe at repo root."
    )


# ---------------------------------------------------------------------------
# Test discovery
# ---------------------------------------------------------------------------

TEST_DIR_RE = re.compile(r"^[A-Z]\d{2}_[a-z0-9_]+$")


@dataclass
class TestCase:
    test_id: str
    folder: Path
    ssd_config: Path
    workload: Path
    expected: dict
    description_path: Path

    @property
    def phase(self) -> int:
        return int(self.expected.get("phase", 1))


def discover_tests() -> list[TestCase]:
    tests: list[TestCase] = []
    for entry in sorted(TESTS_DIR.iterdir()):
        if not entry.is_dir():
            continue
        if not TEST_DIR_RE.match(entry.name):
            continue
        ssd_config = entry / "ssdconfig.xml"
        workload = entry / "workload.xml"
        expected_path = entry / "expected.json"
        description = entry / "description.md"
        missing = [p.name for p in (ssd_config, workload, expected_path) if not p.is_file()]
        if missing:
            print(
                f"[warn] skipping test {entry.name}: missing files {missing}",
                file=sys.stderr,
            )
            continue
        try:
            with expected_path.open("r", encoding="utf-8") as handle:
                expected = json.load(handle)
        except json.JSONDecodeError as err:
            print(f"[warn] skipping test {entry.name}: invalid expected.json ({err})", file=sys.stderr)
            continue
        tests.append(
            TestCase(
                test_id=entry.name,
                folder=entry,
                ssd_config=ssd_config,
                workload=workload,
                expected=expected,
                description_path=description,
            )
        )
    return tests


# ---------------------------------------------------------------------------
# XML traversal helpers
# ---------------------------------------------------------------------------

PATH_STEP_RE = re.compile(r"^([^\[]+)(?:\[(\d+)\])?$")


def resolve_xml_path(root: ET.Element, path: str) -> ET.Element | None:
    """Resolve a slash-separated path against an XML tree.

    Accepts optional [N] suffix on a step to select the Nth sibling with that tag.
    The root element's own tag is treated as the first step.
    """
    steps = [step for step in path.split("/") if step]
    if not steps:
        return None
    match = PATH_STEP_RE.match(steps[0])
    if not match:
        return None
    head_tag, head_idx = match.group(1), int(match.group(2) or "1") - 1
    if root.tag != head_tag:
        return None
    current = root
    for raw_step in steps[1:]:
        step_match = PATH_STEP_RE.match(raw_step)
        if not step_match:
            return None
        tag, idx = step_match.group(1), int(step_match.group(2) or "1") - 1
        children = [child for child in current if child.tag == tag]
        if idx < 0 or idx >= len(children):
            return None
        current = children[idx]
    return current


def get_xml_attr(root: ET.Element, path: str, attr: str) -> str | None:
    elem = resolve_xml_path(root, path)
    if elem is None:
        return None
    return elem.attrib.get(attr)


def get_xml_text(root: ET.Element, path: str) -> str | None:
    elem = resolve_xml_path(root, path)
    if elem is None:
        return None
    return (elem.text or "").strip()


# ---------------------------------------------------------------------------
# Assertion evaluation
# ---------------------------------------------------------------------------

@dataclass
class AssertionFailure:
    kind: str
    detail: str


@dataclass
class TestResult:
    test_id: str
    phase: int
    outcome: str  # "PASS" | "FAIL" | "ERROR" | "SKIP"
    failures: list[AssertionFailure] = field(default_factory=list)
    elapsed_seconds: float = 0.0
    error_message: str | None = None


def parse_number(raw: str | None) -> float | None:
    if raw is None:
        return None
    raw = raw.strip()
    try:
        return float(raw)
    except ValueError:
        return None


def evaluate_assertions(expected: dict, stdout: str, stderr: str, exit_code: int, output_xml: ET.Element | None) -> list[AssertionFailure]:
    failures: list[AssertionFailure] = []

    if "should_simulator_succeed" in expected:
        wants_success = bool(expected["should_simulator_succeed"])
        succeeded = exit_code == 0
        if wants_success != succeeded:
            failures.append(AssertionFailure(
                kind="exit_status",
                detail=f"should_simulator_succeed={wants_success}, observed exit_code={exit_code}",
            ))

    if "exit_code" in expected:
        wanted = int(expected["exit_code"])
        if exit_code != wanted:
            failures.append(AssertionFailure(
                kind="exit_code",
                detail=f"expected exit_code={wanted}, got {exit_code}",
            ))

    for needle in expected.get("stdout_contains", []):
        if needle not in stdout:
            failures.append(AssertionFailure(
                kind="stdout_contains",
                detail=f"stdout missing required substring: {needle!r}",
            ))
    for needle in expected.get("stdout_does_not_contain", []):
        if needle in stdout:
            failures.append(AssertionFailure(
                kind="stdout_does_not_contain",
                detail=f"stdout contains forbidden substring: {needle!r}",
            ))
    for needle in expected.get("stderr_contains", []):
        if needle not in stderr:
            failures.append(AssertionFailure(
                kind="stderr_contains",
                detail=f"stderr missing required substring: {needle!r}",
            ))
    for needle in expected.get("stderr_does_not_contain", []):
        if needle in stderr:
            failures.append(AssertionFailure(
                kind="stderr_does_not_contain",
                detail=f"stderr contains forbidden substring: {needle!r}",
            ))

    if output_xml is None:
        # Any further assertion that requires the output XML cannot be evaluated.
        if expected.get("output_xml_path_exists") or expected.get("output_xml_attr_equals") \
                or expected.get("output_xml_attr_at_least") or expected.get("output_xml_attr_at_most") \
                or expected.get("output_xml_text_equals"):
            failures.append(AssertionFailure(
                kind="missing_output_xml",
                detail="MQSim did not produce an output XML report; XML assertions cannot be evaluated.",
            ))
        return failures

    for path in expected.get("output_xml_path_exists", []):
        if resolve_xml_path(output_xml, path) is None:
            failures.append(AssertionFailure(
                kind="path_exists",
                detail=f"missing path in output XML: {path}",
            ))

    for path, attr, expected_value in expected.get("output_xml_attr_equals", []):
        actual = get_xml_attr(output_xml, path, attr)
        if actual is None or actual != str(expected_value):
            failures.append(AssertionFailure(
                kind="attr_equals",
                detail=f"{path}/@{attr}: expected {expected_value!r}, got {actual!r}",
            ))

    for path, attr, lower_bound in expected.get("output_xml_attr_at_least", []):
        actual = parse_number(get_xml_attr(output_xml, path, attr))
        if actual is None or actual < float(lower_bound):
            failures.append(AssertionFailure(
                kind="attr_at_least",
                detail=f"{path}/@{attr}: expected >= {lower_bound}, got {actual}",
            ))

    for path, attr, upper_bound in expected.get("output_xml_attr_at_most", []):
        actual = parse_number(get_xml_attr(output_xml, path, attr))
        if actual is None or actual > float(upper_bound):
            failures.append(AssertionFailure(
                kind="attr_at_most",
                detail=f"{path}/@{attr}: expected <= {upper_bound}, got {actual}",
            ))

    for path, expected_text in expected.get("output_xml_text_equals", []):
        actual = get_xml_text(output_xml, path)
        if actual != str(expected_text):
            failures.append(AssertionFailure(
                kind="text_equals",
                detail=f"{path}: expected text {expected_text!r}, got {actual!r}",
            ))

    return failures


# ---------------------------------------------------------------------------
# Test execution
# ---------------------------------------------------------------------------

def run_single_test(test: TestCase, mqsim_bin: Path, timeout: int, verbose: bool) -> TestResult:
    run_dir = RUNS_DIR / test.test_id
    if run_dir.exists():
        shutil.rmtree(run_dir)
    run_dir.mkdir(parents=True, exist_ok=True)

    scratch_config = run_dir / "ssdconfig.xml"
    scratch_workload = run_dir / "workload.xml"
    shutil.copyfile(test.ssd_config, scratch_config)
    shutil.copyfile(test.workload, scratch_workload)

    cmd = [
        str(mqsim_bin),
        "-i", str(scratch_config),
        "-w", str(scratch_workload),
    ]

    start = time.time()
    # A separate, disposable temp directory for run_live's own logs -- NOT
    # run_dir itself, which is tests/zns/_runs/<test_id>, a persistent,
    # committed directory (its workload_scenario_1.xml is deliberately kept
    # for inspection). Writing new log files in there would add untracked
    # churn to a tracked directory every time this suite runs.
    log_dir = Path(tempfile.mkdtemp(prefix=f"mqsim-zns-log-{test.test_id}-"))
    try:
        # run_live() replaces the bare subprocess.run() that used
        # to buffer this test's entire output until it exited -- same
        # timeout/process-group semantics, now with an immediate [start]
        # line and a periodic heartbeat. Full stdout/stderr are read back
        # from the log files it always writes (not its bounded in-memory
        # tail): evaluate_assertions()'s own stdout/stderr substring checks
        # may need content anywhere in the output, not just near the end.
        result = run_live(cmd, cwd=run_dir, stdin=subprocess.DEVNULL,
                           timeout=timeout, label=test.test_id,
                           phase="simulate", heartbeat=not verbose,
                           log_dir=log_dir)
    except FileNotFoundError as err:
        shutil.rmtree(log_dir, ignore_errors=True)
        return TestResult(
            test_id=test.test_id,
            phase=test.phase,
            outcome="ERROR",
            elapsed_seconds=0.0,
            error_message=f"binary not executable: {err}",
        )

    elapsed = time.time() - start
    if result.timed_out:
        shutil.rmtree(log_dir, ignore_errors=True)
        return TestResult(
            test_id=test.test_id,
            phase=test.phase,
            outcome="ERROR",
            elapsed_seconds=elapsed,
            error_message=f"timeout after {timeout}s",
        )
    stdout = result.stdout_path.read_text(errors="replace") if result.stdout_path else ""
    stderr = result.stderr_path.read_text(errors="replace") if result.stderr_path else ""
    exit_code = result.returncode
    shutil.rmtree(log_dir, ignore_errors=True)

    if verbose:
        sys.stdout.write(f"\n--- stdout for {test.test_id} ---\n{stdout}\n")
        sys.stdout.write(f"--- stderr for {test.test_id} ---\n{stderr}\n")

    # MQSim writes results to <workload_basename>_scenario_1.xml in the workload's directory.
    output_path = run_dir / "workload_scenario_1.xml"
    output_xml: ET.Element | None = None
    if output_path.is_file():
        try:
            output_xml = ET.parse(output_path).getroot()
        except ET.ParseError as parse_err:
            return TestResult(
                test_id=test.test_id,
                phase=test.phase,
                outcome="ERROR",
                elapsed_seconds=elapsed,
                error_message=f"output XML parse error: {parse_err}",
            )

    failures = evaluate_assertions(test.expected, stdout, stderr, exit_code, output_xml)

    outcome = "PASS" if not failures else "FAIL"
    return TestResult(
        test_id=test.test_id,
        phase=test.phase,
        outcome=outcome,
        failures=failures,
        elapsed_seconds=elapsed,
    )


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="ZNS MQSim test harness")
    parser.add_argument("--test", action="append", default=None, help="Run only this test (may repeat).")
    parser.add_argument("--max-phase", type=int, default=None, help="Only run tests tagged with phase <= N.")
    parser.add_argument("--timeout", type=int, default=DEFAULT_TIMEOUT_SECONDS, help="Per-test timeout in seconds.")
    parser.add_argument("--verbose", action="store_true", help="Stream simulator stdout/stderr.")
    parser.add_argument("--list", action="store_true", help="List discovered tests and exit.")
    args = parser.parse_args(argv)

    tests = discover_tests()
    if args.test is not None:
        wanted = set(args.test)
        tests = [t for t in tests if t.test_id in wanted]
    if args.max_phase is not None:
        tests = [t for t in tests if t.phase <= args.max_phase]

    if args.list:
        for t in tests:
            print(f"{t.test_id}\tphase={t.phase}")
        return 0

    if not tests:
        print("No tests selected.", file=sys.stderr)
        return 2

    try:
        binary = discover_mqsim_binary()
    except FileNotFoundError as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 3
    print(f"Using MQSim binary: {binary}")

    RUNS_DIR.mkdir(parents=True, exist_ok=True)

    results: list[TestResult] = []
    total = len(tests)
    tally: dict[str, int] = {}

    def _report(outcome: str, suffix: str) -> None:
        # Every write below is immediately followed by
        # its own flush -- previously only the "[run] <test> ... " PREFIX
        # was flushed, leaving the actual PASS/FAIL/elapsed outcome (the
        # one piece of information a live viewer actually wants) sitting
        # in the buffer until the NEXT test's own prefix flush, one full
        # test behind what had actually happened.
        tally[outcome] = tally.get(outcome, 0) + 1
        counts = " ".join(f"{k.lower()}={v}" for k, v in tally.items())
        remaining = total - sum(tally.values())
        sys.stdout.write(f"{suffix} -- {counts}, {remaining} remaining\n")
        sys.stdout.flush()

    for i, test in enumerate(tests, start=1):
        # Honor a top-level "skip" / "skip_reason" marker in expected.json so
        # tests that are intentionally deferred (e.g. need a not-yet-supported
        # config like zone_capacity < zone_size) don't pollute the FAIL bucket.
        skip_reason = test.expected.get("skip_reason") or (test.expected.get("skip") and "skipped by expected.json")
        if skip_reason:
            sys.stdout.write(f"[{i}/{total}] [run] {test.test_id} (phase {test.phase}) ... ")
            _report("SKIP", f"SKIP  ({skip_reason})")
            results.append(TestResult(
                test_id=test.test_id,
                phase=test.phase,
                outcome="SKIP",
                error_message=skip_reason,
            ))
            continue
        sys.stdout.write(f"[{i}/{total}] [run] {test.test_id} (phase {test.phase}) ... ")
        sys.stdout.flush()
        result = run_single_test(test, binary, args.timeout, args.verbose)
        results.append(result)
        if result.outcome == "PASS":
            _report("PASS", f"PASS  ({result.elapsed_seconds:.1f}s)")
        elif result.outcome == "FAIL":
            _report("FAIL", f"FAIL  ({result.elapsed_seconds:.1f}s)")
            for f in result.failures:
                sys.stdout.write(f"        - [{f.kind}] {f.detail}\n")
                sys.stdout.flush()
        else:
            _report(result.outcome, f"{result.outcome} ({result.elapsed_seconds:.1f}s): {result.error_message}")

    print()
    print("=" * 78)
    print("Summary")
    print("=" * 78)
    by_outcome: dict[str, list[TestResult]] = {}
    for r in results:
        by_outcome.setdefault(r.outcome, []).append(r)
    for outcome in ("PASS", "FAIL", "ERROR", "SKIP"):
        bucket = by_outcome.get(outcome, [])
        print(f"  {outcome:5s} : {len(bucket)} / {len(results)}")
        if outcome in ("FAIL", "ERROR") and bucket:
            for r in bucket:
                print(f"          - {r.test_id} (phase {r.phase})")

    # SKIPs are intentional (deferred fixtures) and don't count as failures.
    return 0 if all(r.outcome in ("PASS", "SKIP") for r in results) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
