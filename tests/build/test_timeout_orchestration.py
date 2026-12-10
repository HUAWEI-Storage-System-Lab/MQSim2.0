#!/usr/bin/env python3
"""Verify tests/build/run_tests.py's process-group timeout handling.

WHY THIS EXISTS.  A real orphaning was
observed and fixed: an outer timeout in run_subprocess() used to
kill only its immediate child, leaving that child's own MQSim grandchild
running, orphaned, indefinitely. This file proves the fix with disposable,
near-instant shell fixtures -- never a real simulator experiment, per
explicit instruction not to use long-running simulator runs merely to test
timeout behaviour.

WHAT EACH CASE PINS
  1. normal exit 0            -> reported as success, no leftover process.
  2. normal exit 7            -> reported as that failure, no leftover process.
  3. parent spawns a detached grandchild, then outlives the configured
     timeout -> the WHOLE process group is killed; the grandchild is
     confirmed gone (by PID, not by assumption) within a bounded grace
     period; the result is recorded as a timeout; nothing outside this
     fixture's own process group is touched (confirmed via a canary PID
     unrelated to the fixture, still alive after the kill).
"""
from __future__ import annotations

import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_tests import run_subprocess  # noqa: E402

FIXTURES = Path(__file__).resolve().parent / "_timeout_fixtures"


class Result:
    def __init__(self):
        self.passed, self.failed = [], []

    def check(self, ok, what, detail=""):
        (self.passed if ok else self.failed).append((what, detail))
        print(("  PASS  " if ok else "  FAIL  ") + what + (f"\n          {detail}" if detail and not ok else ""))
        return ok


def pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
        return True
    except (ProcessLookupError, PermissionError):
        return False


def main() -> int:
    r = Result()
    FIXTURES.mkdir(exist_ok=True)

    # ---- 1. ordinary successful exit -----------------------------------
    rc, out, dt = run_subprocess(["true"])
    r.check(rc == 0, "an ordinary exit-0 process is reported as rc=0", f"rc={rc}")

    # ---- 2. ordinary non-zero exit --------------------------------------
    rc, out, dt = run_subprocess(["sh", "-c", "exit 7"])
    r.check(rc == 7, "an ordinary exit-7 process is reported as rc=7, not swallowed", f"rc={rc}")

    # ---- 3. timeout kills the WHOLE process group, grandchild included ---
    canary = subprocess.Popen(["sleep", "30"])
    try:
        marker = FIXTURES / "grandchild.pid"
        marker.unlink(missing_ok=True)
        # The parent spawns a background grandchild (writes its own PID to a
        # file the moment it starts, so we can check it by PID afterward,
        # not merely assume it existed), then sleeps far longer than the
        # timeout below -- exactly the two-level chain
        # test_p5_preconditioning_correctness.py -> MQSim reproduced.
        script = (
            f"(sleep 20 & echo $! > {marker}); sleep 20"
        )
        t0 = time.monotonic()
        rc, out, dt = run_subprocess(["sh", "-c", script], timeout=2)
        r.check(rc == "TIMEOUT", "a process that outlives its timeout is reported as TIMEOUT", f"rc={rc}")
        r.check(dt < 10, "the timeout is enforced promptly, not only after the full sleep duration",
                f"elapsed={dt:.1f}s")
        deadline = time.monotonic() + 5
        grandchild_pid = None
        while time.monotonic() < deadline:
            if marker.exists():
                grandchild_pid = int(marker.read_text().strip())
                break
            time.sleep(0.1)
        if r.check(grandchild_pid is not None, "the grandchild process was actually launched (not inferred)"):
            deadline = time.monotonic() + 5
            gone = False
            while time.monotonic() < deadline:
                if not pid_alive(grandchild_pid):
                    gone = True
                    break
                time.sleep(0.1)
            r.check(gone, "the grandchild is confirmed terminated by PID within 5s of the timeout "
                          "-- the orphaning bug this file exists to catch",
                    f"pid {grandchild_pid} still alive" if not gone else "")
    finally:
        r.check(pid_alive(canary.pid), "an unrelated canary process survives the timeout-kill unaffected",
                f"canary pid {canary.pid} was reaped unexpectedly")
        canary.terminate()
        canary.wait(timeout=5)
        (FIXTURES / "grandchild.pid").unlink(missing_ok=True)

    print(f"\n  passed {len(r.passed)}   failed {len(r.failed)}")
    print("RESULT:", "PASS" if not r.failed else "FAIL")
    return 1 if r.failed else 0


if __name__ == "__main__":
    sys.exit(main())
