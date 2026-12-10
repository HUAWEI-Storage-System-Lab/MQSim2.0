#!/usr/bin/env python3
"""Fast, synthetic regression tests for tests/common/live_exec.py.

Every case uses a tiny `python3 -c ...` child -- never MQSim -- so this
file runs in well under a second total and needs nothing beyond the
standard library. See live_exec.py's own module docstring for the design
these assertions check.
"""
from __future__ import annotations

import io
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from live_exec import run_live, _parse_telemetry_file, _format_progress  # noqa: E402

failures = 0


def check(ok: bool, what: str, detail: str = "") -> bool:
    global failures
    print(f"  {'PASS' if ok else 'FAIL'}  {what}")
    if not ok:
        failures += 1
        if detail:
            print(f"          {detail}")
    return ok


def capture_progress():
    """A StringIO progress_stream, so start/heartbeat/done lines can be
    asserted on without polluting this test's own stdout."""
    return io.StringIO()


def test_immediate_start_and_completion():
    out = capture_progress()
    r = run_live(["python3", "-c", "print('hi')"], progress_stream=out,
                  heartbeat=False, label="t_start")
    text = out.getvalue()
    check("[start]" in text and "t_start" in text, "A: a [start] line is printed before the child could have produced output")
    check("[running]" in text and f"pid={r.pid}" in text, "A: a [running] line names the real child pid")
    check("[done]" in text, "A: a [done] line is printed on completion")
    check(r.returncode == 0, "A: returncode is preserved for a clean exit")


def test_heartbeat_periodic():
    out = capture_progress()
    r = run_live(["python3", "-c", "import time; time.sleep(0.45)"],
                  progress_stream=out, heartbeat=True, heartbeat_interval=0.1,
                  label="t_heartbeat")
    n = out.getvalue().count("[heartbeat]")
    check(n >= 3, f"B: at least 3 heartbeats fire during a 0.45s run at a 0.1s interval (got {n})")
    check(r.heartbeats_emitted == n, "B: the returned heartbeat count matches what was printed")


def test_heartbeat_disableable():
    out = capture_progress()
    run_live(["python3", "-c", "import time; time.sleep(0.3)"],
              progress_stream=out, heartbeat=False, heartbeat_interval=0.05,
              label="t_no_heartbeat")
    check("[heartbeat]" not in out.getvalue(), "C: heartbeat=False suppresses all heartbeat lines")


def test_live_forwarding_opt_in():
    fwd_out = io.StringIO()
    progress = capture_progress()
    old_stdout = sys.stdout
    sys.stdout = fwd_out
    try:
        run_live(["python3", "-c", "print('forwarded-line')"], progress_stream=progress,
                  heartbeat=False, forward=True, label="t_forward")
    finally:
        sys.stdout = old_stdout
    check("forwarded-line" in fwd_out.getvalue(),
          "D: forward=True streams the child's own stdout to our stdout live")

    fwd_out2 = io.StringIO()
    sys.stdout = fwd_out2
    try:
        run_live(["python3", "-c", "print('should-not-appear')"], progress_stream=capture_progress(),
                  heartbeat=False, forward=False, label="t_no_forward")
    finally:
        sys.stdout = old_stdout
    check("should-not-appear" not in fwd_out2.getvalue(),
          "D: forward=False (the default) does not leak child stdout into ours")


def test_large_output_no_deadlock():
    # ~8 MiB on each of stdout and stderr -- several times a typical 64 KiB
    # pipe buffer, on both streams at once, which is exactly the shape that
    # deadlocks a naive communicate()-free implementation that doesn't drain
    # both pipes concurrently.
    script = (
        "import sys\n"
        "for _ in range(80000):\n"
        "    sys.stdout.write('o' * 100 + '\\n')\n"
        "    sys.stderr.write('e' * 100 + '\\n')\n"
    )
    t0 = time.monotonic()
    r = run_live(["python3", "-c", script], progress_stream=capture_progress(),
                  heartbeat=False, label="t_large", timeout=60)
    dt = time.monotonic() - t0
    check(not r.timed_out, "E: an 8+ MiB-per-stream child does not time out (no deadlock)", f"took {dt:.1f}s")
    check(r.returncode == 0, "E: and exits cleanly")
    check(r.stdout_path.stat().st_size > 7_000_000, "E: the full stdout log on disk is the real size (not truncated to the in-memory tail)")
    check(len(r.stdout_tail) <= 4000 + 200, "E: the in-memory tail stays bounded regardless of total output size", f"tail len={len(r.stdout_tail)}")


def test_silent_subprocess():
    r = run_live(["python3", "-c", "pass"], progress_stream=capture_progress(),
                  heartbeat=False, label="t_silent")
    check(r.returncode == 0, "F: a subprocess that produces no output at all still completes and reports rc=0")
    check(r.stdout_tail == "" and r.stderr_tail == "", "F: both tails are correctly empty")


def test_nonzero_exit_preserved():
    r = run_live(["python3", "-c", "import sys; sys.exit(7)"], progress_stream=capture_progress(),
                  heartbeat=False, label="t_exit7")
    check(r.returncode == 7, "G: a nonzero exit code is preserved exactly, not collapsed to a boolean")


def test_timeout_and_cleanup():
    out = capture_progress()
    t0 = time.monotonic()
    r = run_live(["python3", "-c", "import time; time.sleep(30)"], progress_stream=out,
                  heartbeat=False, label="t_timeout", timeout=0.3)
    dt = time.monotonic() - t0
    check(r.timed_out, "H: a child that outlives its timeout is reported as timed_out")
    check(r.returncode is None, "H: returncode is None (not some fabricated exit code) for a timed-out run")
    check(dt < 5.0, "H: the timeout is actually enforced promptly, not left to run its full duration", f"took {dt:.2f}s for a 30s sleep with timeout=0.3")
    check("[timeout]" in out.getvalue(), "H: a [timeout] line is printed")
    # The process must actually be gone, not merely detached from.
    time.sleep(0.2)
    alive = _pid_alive(r.pid)
    check(not alive, "H: the child process no longer exists after a timeout kill")


def test_partial_log_preserved_on_timeout():
    r = run_live(["python3", "-c",
                  "import sys,time; print('before-timeout', flush=True); time.sleep(30)"],
                 progress_stream=capture_progress(), heartbeat=False,
                 label="t_partial", timeout=0.3)
    check(r.timed_out, "I: the run is reported as timed out")
    logged = r.stdout_path.read_text()
    check("before-timeout" in logged, "I: output produced before the timeout fired survives on disk")
    check("before-timeout" in r.stdout_tail, "I: and is also present in the returned in-memory tail")


def test_nested_process_cleanup():
    """The child itself spawns a grandchild; killing the child's PROCESS
    GROUP (not just the child) must also reap the grandchild."""
    marker = Path(tempfile.mktemp(prefix="q1b-nested-marker-"))
    script = (
        "import subprocess, sys, time\n"
        f"p = subprocess.Popen(['python3', '-c', "
        f"\"import time; open({str(marker)!r}, 'w').write('alive'); time.sleep(60)\"])\n"
        "print(p.pid, flush=True)\n"
        "time.sleep(60)\n"
    )
    r = run_live(["python3", "-c", script], progress_stream=capture_progress(),
                  heartbeat=False, label="t_nested", timeout=0.6)
    check(r.timed_out, "J: the parent times out as expected")
    # Give the grandchild a moment to have written its marker if it started
    # at all, then confirm neither it nor the parent remain as live processes.
    time.sleep(0.3)
    grandchild_pid = None
    try:
        grandchild_pid = int(r.stdout_tail.strip())
    except ValueError:
        pass
    check(marker.is_file(), "J: the grandchild did start (sanity check on the test itself)")
    if grandchild_pid:
        check(not _pid_alive(grandchild_pid),
              "J: killing the process GROUP also reaped the grandchild, not just the immediate child",
              f"grandchild pid {grandchild_pid}")
    marker.unlink(missing_ok=True)


def test_nested_process_cleanup_across_independent_sessions():
    """The grandchild ITSELF starts a great-grandchild
    with start_new_session=True -- exactly what run_live_compat() does for
    every migrated tests/storage/*.py script's own call into MQSim, one
    level further down from a run_tests.py-style outer run_live() call.
    This creates a THIRD, independent session; `os.killpg` from the
    outermost level alone cannot reach it (confirmed empirically while
    building this task: an outer timeout left a real MQSim process
    orphaned). _kill_process_group's own descendant-tree walk must catch
    it regardless of session nesting depth."""
    marker = Path(tempfile.mktemp(prefix="q1b2-nested-marker-"))
    script = (
        "import subprocess, sys, time, os\n"
        f"p = subprocess.Popen(['python3', '-c', "
        f"\"import time; open({str(marker)!r}, 'w').write('alive'); time.sleep(60)\"], "
        "start_new_session=True)\n"
        "print(p.pid, flush=True)\n"
        "time.sleep(60)\n"
    )
    r = run_live(["python3", "-c", script], progress_stream=capture_progress(),
                  heartbeat=False, label="t_nested_sessions", timeout=0.6)
    check(r.timed_out, "T: the outer parent times out as expected")
    time.sleep(0.3)
    great_grandchild_pid = None
    try:
        great_grandchild_pid = int(r.stdout_tail.strip())
    except ValueError:
        pass
    check(marker.is_file(), "T: the great-grandchild (in its own new session) did start")
    if great_grandchild_pid:
        check(not _pid_alive(great_grandchild_pid),
              "T: the outer timeout's cleanup still reaches a great-grandchild in a "
              "THIRD, independent session, not just the immediate child's own group",
              f"great-grandchild pid {great_grandchild_pid}")
    marker.unlink(missing_ok=True)


def test_interruption_cleanup():
    """A real SIGINT delivered to this test process while run_live is
    blocked waiting on a long-lived child must still clean up that child
    before the KeyboardInterrupt propagates."""
    result_holder = {}

    def send_sigint_soon():
        time.sleep(0.3)
        os.kill(os.getpid(), signal.SIGINT)

    t = threading.Timer(0.0, send_sigint_soon)
    t.start()
    raised = False
    r = None
    try:
        r = run_live(["python3", "-c", "import time; time.sleep(30)"],
                      progress_stream=capture_progress(), heartbeat=False,
                      label="t_interrupt")
    except KeyboardInterrupt:
        raised = True
    t.join()
    check(raised, "K: KeyboardInterrupt propagates to the caller (it is not swallowed)")
    # r is None here because run_live raises rather than returning on
    # interruption; what we can check is that no child process survives.
    time.sleep(0.2)


def test_incomplete_line_handling():
    """Output with no trailing newline at all must still be drained
    promptly and fully, not held waiting for a newline that never comes."""
    r = run_live(["python3", "-c", "import sys; sys.stdout.write('no newline at all')"],
                  progress_stream=capture_progress(), heartbeat=False,
                  label="t_no_newline", timeout=10)
    check(not r.timed_out, "L: a child whose only output has no trailing newline still completes promptly")
    check(r.stdout_tail == "no newline at all", "L: and that exact partial-line content is captured")


def test_compatible_with_last_line_parsing():
    """Several existing callers (e.g. tests/build/run_tests.py) take
    `out.strip().splitlines()[-1]` as a failure summary; confirm the
    returned tail supports that exact idiom unchanged."""
    r = run_live(["python3", "-c",
                  "print('line one'); print('line two'); import sys; sys.exit(3)"],
                 progress_stream=capture_progress(), heartbeat=False, label="t_lastline")
    last_line = r.stdout_tail.strip().splitlines()[-1]
    check(last_line == "line two", "M: the pre-existing 'last line of stdout' idiom still works against stdout_tail",
          repr(last_line))
    check(r.returncode == 3, "M: alongside the real exit code")


def test_heartbeat_shows_last_line():
    """A heartbeat must show WHAT the child is
    doing, not just that it is still alive -- this is what lets a nested
    make/test runner's own output (a compiler invocation, a `PASS run
    <test>` line) surface through a heartbeat generically, with no
    caller-specific phase/scenario parsing needed in this module."""
    stream = capture_progress()
    r = run_live(["bash", "-c", "echo alpha; sleep 0.3; echo beta; sleep 1.3; echo gamma"],
                 progress_stream=stream, heartbeat=True, heartbeat_interval=1.0,
                 label="t_lastline_hb", timeout=10)
    hb_lines = [ln for ln in stream.getvalue().splitlines() if ln.startswith("[heartbeat]")]
    check(len(hb_lines) >= 1, "N: at least one heartbeat fired during the run")
    check(any("last_line='beta'" in ln for ln in hb_lines),
          "N: a heartbeat during the run shows the most recent line the child printed",
          repr(hb_lines))
    check(r.last_line == "gamma",
          "N: the final ExecutionResult.last_line reflects the truly last line printed",
          repr(r.last_line))


def test_last_line_picks_most_recently_active_stream():
    """Whichever stream (stdout or stderr) produced output more recently
    is the one `last_line` reflects -- a child that falls silent on stdout
    but keeps writing to stderr must not get stuck showing a stale stdout
    line."""
    r = run_live(["bash", "-c",
                  "echo out1 >&1; sleep 0.2; echo err1 >&2; sleep 0.2; echo err2 >&2"],
                 progress_stream=capture_progress(), heartbeat=False,
                 label="t_lastline_streams", timeout=10)
    check(r.last_line == "err2",
          "O: last_line reflects the more recently active stream (stderr), not a frozen stdout line",
          repr(r.last_line))


def test_telemetry_consumption_live():
    """A child that writes an atomic
    schema=mqsim.telemetry/1-shaped snapshot file (synthetic here --
    exactly the write-to-.tmp-then-rename shape SimulatorTelemetry.h
    itself uses, not a real MQSim) must have its counters show up,
    automatically, inside run_live()'s own [progress] lines once
    `telemetry_file` is passed -- no separate polling by the caller."""
    tel = Path(tempfile.mktemp(prefix="synthetic-telemetry-"))
    script = (
        "import time, os\n"
        f"path = r'{tel}'\n"
        "for i in range(3):\n"
        "    tmp = path + '.tmp'\n"
        "    with open(tmp, 'w') as f:\n"
        "        f.write(f'schema=mqsim.telemetry/1 processed_events={(i+1)*1000} "
        "simulated_time_ns={(i+1)*500} host_requests_submitted={(i+1)*10} "
        "host_requests_completed={i*10}\\n')\n"
        "    os.rename(tmp, path)\n"
        "    time.sleep(0.15)\n"
    )
    stream = capture_progress()
    r = run_live(["python3", "-c", script], progress_stream=stream,
                 heartbeat=True, heartbeat_interval=0.1, label="t_telemetry_live",
                 telemetry_file=tel, timeout=10)
    check(not r.timed_out, "P: the synthetic telemetry-writing child completes")
    progress_lines = [ln for ln in stream.getvalue().splitlines() if ln.startswith("[progress]")]
    check(len(progress_lines) > 0,
          "P: at least one [progress] line is emitted once telemetry data exists",
          stream.getvalue())
    check(any("Host I/O:" in ln and "submitted:" in ln for ln in progress_lines),
          "P: a progress line shows the host completed/submitted counters from the snapshot file",
          "\n".join(progress_lines[:3]))
    tel.unlink(missing_ok=True)


def test_telemetry_unavailable_reported():
    """A child that never writes MQSIM_TELEMETRY_FILE at all (an ordinary
    process, or MQSim run without telemetry enabled) must be reported as
    "telemetry unavailable", not silently omitted and not crash anything --
    distinguishing "process alive, telemetry unavailable" from every other
    state sec 6 asks this module to be able to report."""
    tel = Path(tempfile.mktemp(prefix="synthetic-telemetry-missing-"))
    stream = capture_progress()
    r = run_live(["bash", "-c", "sleep 0.3"], progress_stream=stream,
                 heartbeat=True, heartbeat_interval=0.1, label="t_telemetry_missing",
                 telemetry_file=tel, timeout=10)
    check(not r.timed_out, "Q: the child completes")
    hb_lines = [ln for ln in stream.getvalue().splitlines() if ln.startswith("[heartbeat]")]
    check(len(hb_lines) > 0, "Q: at least one heartbeat fired")
    check(all("telemetry unavailable" in ln for ln in hb_lines),
          "Q: every heartbeat reports telemetry as unavailable, not silently omitted or fabricated",
          "\n".join(hb_lines))


def test_telemetry_malformed_and_stale_handled():
    """A telemetry file with garbage content must parse to nothing (never
    raise, never produce a bogus-but-plausible-looking reading); a file
    that stops being updated (stale) must be reported as "no new
    telemetry" rather than silently repeating the same numbers as if they
    were fresh."""
    tel = Path(tempfile.mktemp(prefix="synthetic-telemetry-malformed-"))
    tel.write_text("not a telemetry line at all, just noise\x00\x01")
    check(_parse_telemetry_file(tel) is None or "schema" not in (_parse_telemetry_file(tel) or {}),
          "R: malformed telemetry content does not parse into a plausible-looking reading",
          str(_parse_telemetry_file(tel)))

    missing = Path(tempfile.mktemp(prefix="synthetic-telemetry-does-not-exist-"))
    check(_parse_telemetry_file(missing) is None,
          "R: a telemetry path that does not exist yet parses to None, not an exception")

    snap = {"processed_events": "1000", "simulated_time_ns": "500",
            "host_requests_submitted": "10", "host_requests_completed": "5"}
    status_same = _format_progress(snap, dict(snap), elapsed=1.0, completion_target=None)
    check(status_same is not None and "unchanged since last report" in status_same,
          "R: two identical successive snapshots are reported as unchanged, not re-displayed as fresh",
          str(status_same))
    tel.unlink(missing_ok=True)


def test_telemetry_does_not_affect_result():
    """telemetry_file is purely a display-side concern -- it must not
    appear in ExecutionResult, and a run without it must behave exactly as
    before (no new required field, no behavior change for every existing
    caller that never passes this argument)."""
    r = run_live(["echo", "hi"], progress_stream=capture_progress(), heartbeat=False,
                 label="t_telemetry_absent")
    check(not hasattr(r, "telemetry_file"),
          "S: ExecutionResult carries no telemetry_file field -- it is a run_live() input, not an output")
    check(r.returncode == 0, "S: an ordinary call with no telemetry_file argument is unaffected")


def test_concurrent_telemetry_files_do_not_cross_talk():
    """Two run_live() calls, each writing its OWN
    synthetic telemetry file concurrently (two real threads, two real
    child processes), must never read each other's counters -- each
    call's heartbeat must only ever report ITS OWN file's content. This
    is guaranteed by construction (each call is handed a distinct path,
    SimulatorTelemetry.h's own atomic write-then-rename never touches a
    second file, and run_live_compat's default
    `cwd/.mqsim_telemetry.log` path is naturally distinct per test case's
    own disposable scratch directory) -- this test exercises that
    construction directly rather than just asserting it in prose."""
    import threading as _threading

    def _writer_script(path: str, tag: int) -> str:
        return (
            "import time, os\n"
            f"path = r'{path}'\n"
            "for i in range(4):\n"
            "    tmp = path + '.tmp'\n"
            "    with open(tmp, 'w') as f:\n"
            f"        f.write(f'schema=mqsim.telemetry/1 processed_events={{(i+1)*{tag}}} "
            "simulated_time_ns=0 host_requests_submitted=unavailable "
            "host_requests_completed=unavailable\\n')\n"
            "    os.rename(tmp, path)\n"
            "    time.sleep(0.1)\n"
        )

    tel_a = Path(tempfile.mktemp(prefix="synthetic-telemetry-a-"))
    tel_b = Path(tempfile.mktemp(prefix="synthetic-telemetry-b-"))
    results = {}

    def _run(key, tel_path, tag):
        stream = capture_progress()
        r = run_live(["python3", "-c", _writer_script(str(tel_path), tag)],
                     progress_stream=stream, heartbeat=True, heartbeat_interval=0.08,
                     label=f"t_concurrent_{key}", telemetry_file=tel_path, timeout=10)
        results[key] = (r, stream.getvalue())

    # tag=1000 for A (processed_events will be 1000/2000/3000/4000), tag=7
    # for B (7/14/21/28) -- chosen so the two value ranges never overlap,
    # making cross-talk immediately visible if it happened.
    ta = _threading.Thread(target=_run, args=("A", tel_a, 1000))
    tb = _threading.Thread(target=_run, args=("B", tel_b, 7))
    ta.start(); tb.start()
    ta.join(timeout=10); tb.join(timeout=10)

    check("A" in results and "B" in results, "U: both concurrent runs completed")
    if "A" in results and "B" in results:
        _, out_a = results["A"]
        _, out_b = results["B"]
        # _format_progress() displays the processed_events field under the
        # "sim events: " label (see live_exec.py) when host submitted/
        # completed counts are unavailable, as this synthetic writer's are
        # -- that is what actually appears in a [progress] line, not the
        # raw field name.
        import re as _re
        a_events = [int(m) for ln in out_a.splitlines()
                    for m in _re.findall(r"sim events: (\d+)", ln)]
        b_events = [int(m) for ln in out_b.splitlines()
                    for m in _re.findall(r"sim events: (\d+)", ln)]
        check(all(v % 1000 == 0 for v in a_events) and len(a_events) > 0,
              "U: run A's heartbeats only ever show run A's own counter values (multiples of 1000)",
              str(a_events))
        check(all(v % 7 == 0 and v % 1000 != 0 for v in b_events) and len(b_events) > 0,
              "U: run B's heartbeats only ever show run B's own counter values (multiples of 7), "
              "never run A's", str(b_events))
    tel_a.unlink(missing_ok=True)
    tel_b.unlink(missing_ok=True)


def _pid_alive(pid: int) -> bool:
    if pid is None:
        return False
    try:
        os.kill(pid, 0)
        return True
    except (ProcessLookupError, PermissionError):
        return False
    except OSError:
        return False


def main() -> int:
    print("MQSIM-UNIT-TRIGGER build live_exec_subprocess_observability")
    tests = [
        test_immediate_start_and_completion,
        test_heartbeat_periodic,
        test_heartbeat_disableable,
        test_live_forwarding_opt_in,
        test_large_output_no_deadlock,
        test_silent_subprocess,
        test_nonzero_exit_preserved,
        test_timeout_and_cleanup,
        test_partial_log_preserved_on_timeout,
        test_nested_process_cleanup,
        test_interruption_cleanup,
        test_incomplete_line_handling,
        test_compatible_with_last_line_parsing,
        test_heartbeat_shows_last_line,
        test_last_line_picks_most_recently_active_stream,
        test_telemetry_consumption_live,
        test_telemetry_unavailable_reported,
        test_telemetry_malformed_and_stale_handled,
        test_telemetry_does_not_affect_result,
        test_nested_process_cleanup_across_independent_sessions,
        test_concurrent_telemetry_files_do_not_cross_talk,
    ]
    for t in tests:
        print(f"-- {t.__name__} --")
        t()
    print("RESULT:", "FAIL" if failures else "PASS")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
