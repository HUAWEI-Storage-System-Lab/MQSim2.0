#!/usr/bin/env python3
"""NVMe write-DMA, latency-split and completion-coalescing test harness for MQSim.

Each case under cases/ declares overrides applied to the shared fixtures in
common/, plus the assertions that must hold on the resulting run.

A case may also declare `variants`: an ordered list of named override sets, each
run separately and judged by the same case-level assertions.  Such a case may
additionally declare `relations`, which compare one reported field across named
variants.  A case without `variants` behaves exactly as before: one run, one set
of assertions.  Either way a case file counts as one logical case in --list and
in the summary.

Every run happens in a temporary directory outside the source tree, so this
harness never writes generated output into the repository.  Discovery (--list)
works without a simulator binary.

The simulator binary is never guessed.  It must be named explicitly, either with
--binary or in MQSIM_BIN, and its absolute path and SHA-256 are printed before
any case runs.  A repository-root ./MQSim is deliberately not a candidate: it is
gitignored and survives rebuilds, so selecting it by default once made a whole
suite report on a binary months older than the tree under test, with nothing in
the output to say so.  Requiring the caller to name the binary, and recording
which one ran, is what makes a result attributable to a particular build.
"""
from __future__ import annotations

import argparse
import hashlib
import copy
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from decimal import Decimal, InvalidOperation
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "common"))
from live_exec import run_live  # noqa: E402

TESTS_DIR = Path(__file__).resolve().parent
COMMON_DIR = TESTS_DIR / "common"
CASES_DIR = TESTS_DIR / "cases"
BASE_CONFIG = COMMON_DIR / "base_ssdconfig.xml"
BASE_WORKLOAD = COMMON_DIR / "base_workload.xml"
REPO_ROOT = TESTS_DIR.parents[1].resolve()

DEFAULT_TIMEOUT_SECONDS = 120
FLOW_PATH = ".//Host.IO_Flow"

# Values the simulator emits when a statistic was never updated.  Treating one
# of these as a real measurement would mask a run in which nothing completed.
SENTINEL_VALUES = {"1271310319", "18446744073709551615", "4294967295"}

# The only relations a case may ask for.  Deliberately a closed set: there is no
# expression language here and nothing is ever eval'd.
RELATION_OPS = ("strictly_increasing", "all_equal")

class BinaryError(Exception):
    """The caller did not name a usable simulator binary."""


ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
COUNTS_RE = re.compile(
    r"total requests generated:\s*(\d+)\s+total requests serviced:\s*(\d+)",
    re.IGNORECASE,
)


# ---------------------------------------------------------------------------
# Case model
# ---------------------------------------------------------------------------

@dataclass
class Case:
    case_id: str
    path: Path
    description: str
    overrides: dict
    asserts: dict
    variants: list | None = None
    relations: list = field(default_factory=list)


def load_cases() -> list[Case]:
    cases: list[Case] = []
    for path in sorted(CASES_DIR.glob("*.json")):
        with path.open(encoding="utf-8") as handle:
            spec = json.load(handle)
        case = Case(
            case_id=spec.get("id", path.stem),
            path=path,
            description=spec.get("description", ""),
            overrides=spec.get("overrides", {}),
            asserts=spec.get("asserts", {}),
            variants=spec.get("variants"),
            relations=spec.get("relations", []),
        )
        cases.append(case)
    return cases


def schema_errors(case: Case) -> list[str]:
    """Structural problems with a case file.  Checked before any simulator is
    launched, so a malformed case is reported without burning a run."""
    problems: list[str] = []

    if case.variants is None:
        if case.relations:
            problems.append("relations: only a case with variants may declare relations")
        return problems

    if not isinstance(case.variants, list):
        problems.append("variants: must be a list")
        return problems
    if len(case.variants) < 2:
        problems.append(f"variants: expected at least 2, found {len(case.variants)}")
        return problems

    names: list[str] = []
    for index, variant in enumerate(case.variants):
        if not isinstance(variant, dict):
            problems.append(f"variants[{index}]: must be an object")
            continue
        name = variant.get("name")
        if not isinstance(name, str) or not name.strip():
            problems.append(f"variants[{index}]: name must be a non-empty string")
            continue
        if name in names:
            problems.append(f"variants[{index}]: duplicate variant name {name!r}")
            continue
        if not isinstance(variant.get("overrides", {}), dict):
            problems.append(f"variant {name!r}: overrides must be an object")
        names.append(name)

    if not isinstance(case.relations, list):
        problems.append("relations: must be a list")
        return problems

    for index, relation in enumerate(case.relations):
        if not isinstance(relation, dict):
            problems.append(f"relations[{index}]: must be an object")
            continue
        op = relation.get("op")
        if op not in RELATION_OPS:
            problems.append(
                f"relations[{index}]: unknown operator {op!r}; "
                f"expected one of {', '.join(RELATION_OPS)}"
            )
        field_name = relation.get("field")
        if not isinstance(field_name, str) or not field_name.strip():
            problems.append(f"relations[{index}]: field must be a non-empty string")
        referenced = relation.get("variants")
        if not isinstance(referenced, list):
            problems.append(f"relations[{index}]: variants must be a list")
            continue
        if len(referenced) < 2:
            problems.append(
                f"relations[{index}]: expected at least 2 variants, found {len(referenced)}"
            )
        seen: list[str] = []
        for name in referenced:
            if name not in names:
                problems.append(f"relations[{index}]: unknown variant {name!r}")
            elif name in seen:
                problems.append(f"relations[{index}]: duplicate variant {name!r}")
            else:
                seen.append(name)

    return problems


def merged_overrides(case: Case, variant_overrides: dict) -> tuple[dict, dict]:
    """Case-level overrides first, then the variant's.  Neither the case nor the
    variant object is mutated."""
    config = copy.deepcopy(case.overrides.get("config", {}))
    workload = copy.deepcopy(case.overrides.get("workload", {}))
    config.update(copy.deepcopy(variant_overrides.get("config", {})))
    workload.update(copy.deepcopy(variant_overrides.get("workload", {})))
    return config, workload


# ---------------------------------------------------------------------------
# Binary discovery
# ---------------------------------------------------------------------------

def sha256_of(path: Path) -> str:
    """Hex SHA-256 of a file, read in chunks so a large binary is not slurped."""
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def resolve_binary(explicit: str | None) -> Path:
    """Return the absolute path of the simulator binary the caller named.

    The path must be given: --binary wins, otherwise MQSIM_BIN.  Nothing is
    searched for and no default location is tried, so a run can never quietly
    report on a binary the caller did not choose.  The subprocess runs with cwd
    set to a temporary directory, which is why the path is resolved here rather
    than passed through as written."""
    source = "--binary" if explicit else "MQSIM_BIN"
    raw = explicit if explicit else os.environ.get("MQSIM_BIN")
    if not raw or not raw.strip():
        raise BinaryError(
            "No simulator binary was named.  Pass --binary <path> or set MQSIM_BIN.\n"
            "This harness deliberately does not look for one: a repository-root ./MQSim "
            "is gitignored and outlives rebuilds, so selecting it by default can report "
            "on a stale build without saying so."
        )
    path = Path(raw).expanduser()
    try:
        path = path.resolve(strict=True)
    except OSError as err:
        raise BinaryError(f"{source} does not resolve to an existing path: {raw} ({err})")
    if path.is_dir():
        raise BinaryError(f"{source} names a directory, not an executable: {path}")
    if not path.is_file():
        raise BinaryError(f"{source} does not name a regular file: {path}")
    if not os.access(path, os.X_OK):
        raise BinaryError(f"{source} names a file that is not executable: {path}")
    return path


def make_run_directory(case_id: str) -> Path:
    """Create a temporary run directory and refuse to proceed if it would sit
    inside the repository."""
    root = Path(tempfile.mkdtemp(prefix=f"mqsim-nvme-{case_id}-")).resolve()
    if root == REPO_ROOT or REPO_ROOT in root.parents:
        shutil.rmtree(root, ignore_errors=True)
        raise RuntimeError(
            f"refusing to run: temporary directory {root} is inside the repository {REPO_ROOT}"
        )
    return root


# ---------------------------------------------------------------------------
# XML helpers
# ---------------------------------------------------------------------------

def set_unique(root: ET.Element, tag: str, value: object) -> None:
    """Set the text of exactly one matching element, or fail loudly."""
    nodes = root.findall(f".//{tag}")
    if len(nodes) == 0:
        raise ValueError(f"override <{tag}> matched no element")
    if len(nodes) > 1:
        raise ValueError(f"override <{tag}> matched {len(nodes)} elements; expected exactly 1")
    nodes[0].text = str(value)


def apply_overrides(source: Path, dest: Path, overrides: dict) -> None:
    tree = ET.parse(source)
    root = tree.getroot()
    for tag, value in overrides.items():
        set_unique(root, tag, value)
    tree.write(dest, encoding="us-ascii", xml_declaration=True)


def sole_flow(output_root: ET.Element) -> ET.Element:
    """Return the single Host.IO_Flow node, or fail if the count is not one."""
    flows = output_root.findall(FLOW_PATH)
    if len(flows) != 1:
        raise ValueError(f"expected exactly 1 Host.IO_Flow node, found {len(flows)}")
    return flows[0]


def parse_numeric(text: str | None) -> tuple[bool, object]:
    if text is None:
        return False, "element missing"
    stripped = text.strip()
    if stripped == "N/A":
        return False, "N/A"
    if stripped in SENTINEL_VALUES:
        return False, f"sentinel value {stripped}"
    try:
        value = float(stripped)
    except ValueError:
        return False, f"not numeric: {stripped!r}"
    if math.isnan(value):
        return False, "NaN"
    if math.isinf(value):
        return False, "infinite"
    return True, value


def parse_exact(text: str | None) -> tuple[bool, object]:
    """Relation operands are compared exactly, so they are read as decimals
    rather than binary floats.  Returns (True, Decimal) or (False, reason)."""
    if text is None:
        return False, "element missing"
    stripped = text.strip()
    if stripped == "":
        return False, "empty value"
    if stripped == "N/A":
        return False, "N/A"
    if stripped in SENTINEL_VALUES:
        return False, f"sentinel value {stripped}"
    try:
        value = Decimal(stripped)
    except (InvalidOperation, ValueError):
        return False, f"not numeric: {stripped!r}"
    if value.is_nan():
        return False, "NaN"
    if value.is_infinite():
        return False, "infinite"
    return True, value


def request_counts(log_text: str) -> tuple[str, str]:
    cleaned = ANSI_RE.sub("", log_text)
    match = COUNTS_RE.search(cleaned)
    return match.groups() if match else ("", "")


# ---------------------------------------------------------------------------
# Assertions
# ---------------------------------------------------------------------------

def evaluate(case: Case, exit_code: int, stdout: str, stderr: str,
             output_path: Path) -> tuple[list[str], ET.Element | None]:
    """Apply the case-level assertions.  Also returns the Host.IO_Flow node when
    one was parsed, so relations can read fields from it without reparsing."""
    failures: list[str] = []
    spec = case.asserts

    if "exit_code" in spec and exit_code != spec["exit_code"]:
        failures.append(f"exit_code: expected {spec['exit_code']}, got {exit_code}")

    for needle in spec.get("stderr_does_not_contain", []):
        if needle in stderr:
            failures.append(f"stderr_does_not_contain: found {needle!r}")

    for needle in spec.get("stderr_contains", []):
        if needle not in stderr:
            failures.append(f"stderr_contains: missing {needle!r}")

    expected_counts = spec.get("stdout_generated_serviced")
    if expected_counts is not None:
        generated, serviced = request_counts(stdout)
        want = str(expected_counts)
        if generated != want or serviced != want:
            failures.append(
                f"stdout_generated_serviced: expected generated=={want} and serviced=={want}, "
                f"got generated={generated!r} serviced={serviced!r}"
            )

    if not spec.get("output_xml_required", True):
        return failures, None

    if not output_path.is_file():
        failures.append(f"output_xml_required: {output_path.name} was not produced")
        return failures, None
    try:
        output_root = ET.parse(output_path).getroot()
    except ET.ParseError as err:
        failures.append(f"output_xml_required: could not parse output XML ({err})")
        return failures, None

    try:
        flow = sole_flow(output_root)
    except ValueError as err:
        failures.append(f"flow_count: {err}")
        return failures, None

    for tag, want in spec.get("element_equals", {}).items():
        got = flow.findtext(tag)
        if got is None:
            failures.append(f"element_equals {tag}: element missing")
        elif got.strip() != str(want):
            failures.append(f"element_equals {tag}: expected {str(want)!r}, got {got.strip()!r}")

    for tag, forbidden in spec.get("element_not_equals", {}).items():
        got = flow.findtext(tag)
        if got is None:
            failures.append(f"element_not_equals {tag}: element missing")
        elif got.strip() == str(forbidden):
            failures.append(
                f"element_not_equals {tag}: value must not be {str(forbidden)!r}"
            )

    total = spec.get("element_sum_equals")
    if total is not None:
        tags, want = total["tags"], total["value"]
        accumulated = 0
        broken = False
        for tag in tags:
            got = flow.findtext(tag)
            try:
                accumulated += int((got or "").strip())
            except ValueError:
                failures.append(f"element_sum_equals {tag}: not an integer ({got!r})")
                broken = True
        if not broken and accumulated != want:
            failures.append(
                f"element_sum_equals {'+'.join(tags)}: expected {want}, got {accumulated}"
            )

    for tag in spec.get("element_numeric_positive", []):
        ok, detail = parse_numeric(flow.findtext(tag))
        if not ok:
            failures.append(f"element_numeric_positive {tag}: {detail}")
        elif detail <= 0.0:
            failures.append(f"element_numeric_positive {tag}: expected > 0, got {detail}")

    for tag in spec.get("element_is_na", []):
        got = flow.findtext(tag)
        if got is None:
            failures.append(f"element_is_na {tag}: element missing")
        elif got.strip() != "N/A":
            failures.append(f"element_is_na {tag}: expected 'N/A', got {got.strip()!r}")

    return failures, flow


def evaluate_relations(case: Case, usable: dict[str, ET.Element]) -> list[str]:
    """Compare one field across named variants.  Only variants that produced a
    parsed flow and passed their own assertions appear in `usable`."""
    failures: list[str] = []
    for relation in case.relations:
        op = relation["op"]
        field_name = relation["field"]
        names = relation["variants"]

        missing = [name for name in names if name not in usable]
        if missing:
            failures.append(
                f"relation {op} {field_name}: not evaluated because "
                f"{', '.join(missing)} did not produce a usable result"
            )
            continue

        readings: list[tuple[str, Decimal]] = []
        broken = False
        for name in names:
            ok, detail = parse_exact(usable[name].findtext(field_name))
            if not ok:
                failures.append(
                    f"relation {op} {field_name}: variant {name} value is unusable ({detail})"
                )
                broken = True
            else:
                readings.append((name, detail))
        if broken:
            continue

        for (left_name, left), (right_name, right) in zip(readings, readings[1:]):
            if op == "strictly_increasing" and not left < right:
                failures.append(
                    f"relation strictly_increasing {field_name}: expected "
                    f"{left_name} < {right_name}, got {left_name}={left} and {right_name}={right}"
                )
            elif op == "all_equal" and left != right:
                failures.append(
                    f"relation all_equal {field_name}: expected "
                    f"{left_name} == {right_name}, got {left_name}={left} and {right_name}={right}"
                )
    return failures


# ---------------------------------------------------------------------------
# Execution
# ---------------------------------------------------------------------------

def execute_run(case: Case, binary: Path, timeout: int, verbose: bool, label: str,
                config_overrides: dict, workload_overrides: dict) -> dict:
    """One simulator run plus the case-level assertions.  Returns a dict with
    `status` ("OK" or "ERROR"), `failures`, `flow` and `elapsed`."""
    try:
        temp_root = make_run_directory(case.case_id)
    except RuntimeError as err:
        return {"status": "ERROR", "failures": [str(err)], "flow": None, "elapsed": 0.0}

    try:
        config = temp_root / "ssdconfig.xml"
        workload = temp_root / "workload.xml"
        try:
            apply_overrides(BASE_CONFIG, config, config_overrides)
            apply_overrides(BASE_WORKLOAD, workload, workload_overrides)
        except ValueError as err:
            return {"status": "ERROR", "failures": [f"override: {err}"],
                    "flow": None, "elapsed": 0.0}

        started = time.time()
        try:
            # run_live() replaces the bare subprocess.run() that
            # used to buffer this case's entire output until it exited --
            # same timeout/process-group semantics, now with an immediate
            # [start] line and a periodic heartbeat (silence-able via
            # heartbeat=False for --verbose's own output, below). stdout/
            # stderr are read back from the log files run_live always
            # writes, not from its bounded in-memory tail: evaluate()'s own
            # `stderr_contains`/`stderr_does_not_contain` assertions may
            # need to see content anywhere in the output, not just its end.
            result = run_live(
                [str(binary), "-i", str(config), "-w", str(workload)],
                cwd=temp_root, stdin=subprocess.DEVNULL, timeout=timeout,
                label=label, phase="simulate", heartbeat=not verbose,
                log_dir=temp_root)
        except OSError as err:
            return {"status": "ERROR",
                    "failures": [f"could not execute binary {binary}: {err!r}"],
                    "flow": None, "elapsed": time.time() - started}
        elapsed = time.time() - started
        if result.timed_out:
            return {"status": "ERROR", "failures": [f"timeout after {timeout}s"],
                    "flow": None, "elapsed": elapsed}

        stdout = result.stdout_path.read_text(errors="replace") if result.stdout_path else ""
        stderr = result.stderr_path.read_text(errors="replace") if result.stderr_path else ""

        if verbose:
            sys.stdout.write(f"\n--- stdout {label} ---\n{stdout}\n")
            sys.stdout.write(f"--- stderr {label} ---\n{stderr}\n")

        failures, flow = evaluate(case, result.returncode, stdout, stderr,
                                  temp_root / "workload_scenario_1.xml")
        if failures:
            tail_out = "\n".join(stdout.splitlines()[-15:])
            tail_err = "\n".join(stderr.splitlines()[-15:])
            failures.append(f"--- stdout tail ---\n{tail_out}")
            if tail_err.strip():
                failures.append(f"--- stderr tail ---\n{tail_err}")
        return {"status": "OK", "failures": failures, "flow": flow, "elapsed": elapsed}
    finally:
        shutil.rmtree(temp_root, ignore_errors=True)


def run_case(case: Case, binary: Path, timeout: int,
             verbose: bool) -> tuple[str, list[str], float]:
    problems = schema_errors(case)
    if problems:
        return "ERROR", [f"case schema: {problem}" for problem in problems], 0.0

    if case.variants is None:
        outcome = execute_run(case, binary, timeout, verbose, case.case_id,
                              case.overrides.get("config", {}),
                              case.overrides.get("workload", {}))
        if outcome["status"] == "ERROR":
            return "ERROR", outcome["failures"], outcome["elapsed"]
        failures = outcome["failures"]
        return ("PASS" if not failures else "FAIL"), failures, outcome["elapsed"]

    failures: list[str] = []
    usable: dict[str, ET.Element] = {}
    elapsed_total = 0.0
    errored = False

    # Every variant runs even when an earlier one failed, so one report shows the
    # whole picture rather than stopping at the first problem.
    for variant in case.variants:
        name = variant["name"]
        config_overrides, workload_overrides = merged_overrides(
            case, variant.get("overrides", {}))
        outcome = execute_run(case, binary, timeout, verbose,
                              f"{case.case_id}/{name}",
                              config_overrides, workload_overrides)
        elapsed_total += outcome["elapsed"]
        if outcome["status"] == "ERROR":
            errored = True
            failures.extend(f"variant {name}: {line}" for line in outcome["failures"])
            continue
        if outcome["failures"]:
            failures.extend(f"variant {name}: {line}" for line in outcome["failures"])
            continue
        if outcome["flow"] is not None:
            usable[name] = outcome["flow"]

    if errored:
        return "ERROR", failures, elapsed_total

    failures.extend(evaluate_relations(case, usable))
    return ("PASS" if not failures else "FAIL"), failures, elapsed_total


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="MQSim NVMe DMA and latency test harness")
    parser.add_argument("--case", action="append", default=None,
                        help="run only this case id (may be repeated)")
    parser.add_argument("--list", action="store_true", help="list cases and exit")
    parser.add_argument("--timeout", type=int, default=DEFAULT_TIMEOUT_SECONDS,
                        help="per-case timeout in seconds (must be > 0)")
    parser.add_argument("--verbose", action="store_true",
                        help="print captured simulator stdout and stderr")
    parser.add_argument("--binary", default=None,
                        help="path to the MQSim executable to test; overrides MQSIM_BIN. "
                             "One of the two is required for any run, but not for --list")
    args = parser.parse_args(argv)

    if args.timeout <= 0:
        print(f"--timeout must be greater than zero (got {args.timeout})", file=sys.stderr)
        return 2

    cases = load_cases()
    if args.case:
        wanted = set(args.case)
        unknown = wanted - {c.case_id for c in cases}
        if unknown:
            print(f"unknown case id(s): {', '.join(sorted(unknown))}", file=sys.stderr)
            return 2
        cases = [c for c in cases if c.case_id in wanted]

    if args.list:
        for case in cases:
            print(f"{case.case_id}\t{case.description}")
        return 0

    if not cases:
        print("no cases selected", file=sys.stderr)
        return 2

    # Resolved, validated and hashed before the first case runs, so a suite can
    # never get partway through under a binary nobody identified.
    try:
        binary = resolve_binary(args.binary)
        binary_sha256 = sha256_of(binary)
    except BinaryError as err:
        print(str(err), file=sys.stderr)
        return 2
    except OSError as err:
        print(f"could not read the simulator binary: {err}", file=sys.stderr)
        return 2
    print(f"MQSim binary : {binary}")
    print(f"SHA-256      : {binary_sha256}")

    results: list[tuple[str, str]] = []
    total = len(cases)
    tally: dict[str, int] = {}
    for i, case in enumerate(cases, start=1):
        outcome, failures, elapsed = run_case(case, binary, args.timeout, args.verbose)
        tally[outcome] = tally.get(outcome, 0) + 1
        counts = " ".join(f"{k.lower()}={v}" for k, v in tally.items())
        # flush=True -- this print has no effect on
        # a live viewer until the process buffer is flushed or the process
        # exits otherwise, which is exactly the gap that made every one of
        # these per-case results arrive in one burst at the very end when
        # this script's own stdout is a pipe (always true when wrapped by
        # the outer orchestrator, and also true of a plain file redirect).
        print(f"[{i}/{total}] [run] {case.case_id} ... {outcome}  ({elapsed:.1f}s) -- "
              f"{counts}, {total - i} remaining", flush=True)
        for line in failures:
            for sub in str(line).splitlines():
                print(f"        {sub}", flush=True)
        results.append((case.case_id, outcome))

    passed = sum(1 for _, o in results if o == "PASS")
    failed = sum(1 for _, o in results if o == "FAIL")
    errored = sum(1 for _, o in results if o == "ERROR")
    total = len(results)

    print()
    print("=" * 78)
    print("Summary")
    print("=" * 78)
    print(f"  PASS  : {passed} / {total}")
    print(f"  FAIL  : {failed} / {total}")
    print(f"  ERROR : {errored} / {total}")
    return 0 if failed == 0 and errored == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
