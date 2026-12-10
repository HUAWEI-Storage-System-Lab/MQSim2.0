#!/usr/bin/env python3
"""A lightweight, fast, AST-based regression check
that a NEW test script does not reintroduce an unmanaged, silently-
buffered simulator invocation -- the exact pattern this test infrastructure
was migrated away from
(`subprocess.run([binary, "-i", ..., "-w", ...], capture_output=True)`,
repeated near-verbatim across ~55 tests/storage/*.py scripts before that
migration).

WHAT THIS CHECKS.  Every `.py` file directly under tests/storage/,
tests/zns/, and tests/build/ (the three directories with scripts that
invoke the simulator binary) is parsed with `ast`, not grepped -- grep
would also flag this file's own docstring, comments describing the old
pattern, and string literals that merely mention the shape rather than
use it. A `subprocess.run(...)`/`subprocess.Popen(...)` call is flagged
only when its first positional argument is a list literal containing
BOTH the string "-i" and the string "-w" -- the specific "invoke MQSim
with a config and a workload file" shape this task's own migration
script (used for the real migration, not kept in the repository) matched
on. This is deliberately narrow: it does not flag `subprocess.run(["make",
...])`, `["git", "rev-parse", ...]`, `["g++", "--version"]`, or any other
short, bounded helper command section 10 explicitly says may stay
synchronous -- banning every subprocess call indiscriminately is exactly
what that section warns against.

JUSTIFIED, DOCUMENTED EXCEPTIONS (checked against this exact file+line,
not a blanket per-file exemption, so a NEW violation in an otherwise
exempt file still gets caught). `tests/storage/test_t9_capture_replay.py`
was deliberately left as this migration's own unmigrated before/after control
and is NOT in this list -- a later pass migrated it too, closing that gap:

  * tests/build/test_simulator_telemetry.py:<its own run() helper> -- a
    direct, intentionally minimal mechanism test of the telemetry feature
    itself (this file's own verification of SimulatorTelemetry.h), against
    two fixtures already known to complete in well under a second; adding
    the live_exec dependency here would test the wrapper instead of the
    mechanism it wraps.

Run as part of `tests/build/run_tests.py`'s own experimental-harness
category, or directly: `python3 tests/build/test_no_bare_subprocess.py`.
"""
from __future__ import annotations

import ast
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
CHECKED_DIRS = ["tests/storage", "tests/zns", "tests/build"]

# (relative file path, 1-indexed line number) pairs that are a reviewed,
# justified exception -- see the module docstring above for why each one
# is here. A NEW occurrence anywhere else, including a different line of
# one of these same files, is still flagged.
ALLOWED = {
    ("tests/build/test_simulator_telemetry.py", 42),
}

failures = 0


def check(ok: bool, what: str, detail: str = "") -> bool:
    global failures
    print(f"  {'PASS' if ok else 'FAIL'}  {what}")
    if not ok:
        failures += 1
        if detail:
            print(f"          {detail}")
    return ok


def find_bare_mqsim_invocations(path: Path) -> list:
    """Returns a list of 1-indexed line numbers where this file calls
    subprocess.run/Popen directly on an argv list that looks like an
    MQSim invocation (-i and -w both present as string literals)."""
    try:
        tree = ast.parse(path.read_text())
    except SyntaxError:
        return []
    hits = []
    for node in ast.walk(tree):
        if not isinstance(node, ast.Call):
            continue
        func = node.func
        is_subprocess_call = (
            isinstance(func, ast.Attribute)
            and func.attr in ("run", "Popen")
            and isinstance(func.value, ast.Name)
            and func.value.id == "subprocess"
        )
        if not is_subprocess_call or not node.args:
            continue
        first = node.args[0]
        if not isinstance(first, ast.List):
            continue
        literals = {e.value for e in first.elts if isinstance(e, ast.Constant)}
        if "-i" in literals and "-w" in literals:
            hits.append(node.lineno)
    return hits


def main() -> int:
    print("MQSIM-UNIT-TRIGGER build no_bare_subprocess")
    scanned = 0
    for rel_dir in CHECKED_DIRS:
        d = REPO / rel_dir
        if not d.is_dir():
            continue
        for py_file in sorted(d.glob("*.py")):
            scanned += 1
            rel = str(py_file.relative_to(REPO))
            hits = find_bare_mqsim_invocations(py_file)
            unexplained = [ln for ln in hits if (rel, ln) not in ALLOWED]
            check(not unexplained,
                  f"{rel}: no unmanaged subprocess.run/Popen MQSim invocation",
                  f"line(s) {unexplained} -- use tests/common/live_exec.py's "
                  f"run_live_compat() instead (see docs/BUILD_AND_TESTING.md "
                  f"'Writing a new test script that invokes the simulator'), "
                  f"or add a reviewed, justified entry to this script's own "
                  f"ALLOWED set with a comment explaining why" if unexplained else "")
    check(scanned > 50, f"a plausible number of files were actually scanned ({scanned})")

    # The allowlist itself must stay accurate: an entry for a file/line that
    # no longer contains a matching call is stale and should be removed,
    # not silently carried forward forever.
    for rel, lineno in sorted(ALLOWED):
        path = REPO / rel
        hits = find_bare_mqsim_invocations(path) if path.is_file() else []
        check(lineno in hits,
              f"{rel}:{lineno} -- the allowlist entry still points at a real match "
              f"(not stale)", f"found at lines: {hits}")

    print("RESULT:", "FAIL" if failures else "PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
