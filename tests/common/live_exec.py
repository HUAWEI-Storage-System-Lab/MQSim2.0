#!/usr/bin/env python3
"""One shared subprocess-execution primitive for compatible Python
test runners, so heartbeats, logging and timeout handling are not
reimplemented independently in every script (every runner in this suite
used to buffer its child's entire output via
`subprocess.run(capture_output=True)`/`.communicate()` and report nothing
until the child exited).

WHAT THIS IS NOT.  Not a test framework, not a replacement for
`tests/common/execution_record.py`'s provenance contract (binary hashing,
result-document identity) -- `execution_record.execute()` calls this module
for the one line that used to block silently, and keeps everything else.
Not a parallel-execution mechanism: one call runs one subprocess; "concurrent"
here means the two reader threads draining ONE child's stdout and stderr at
the same time, never two children at once.

DESIGN requirements:

  * Two reader threads per call, one per stream, each reading raw chunks via
    `os.read(fd, 65536)` in a loop -- never `readline()`, so a child that
    writes a long line with no trailing newline (or no output at all) is
    still drained promptly and cannot block the child on a full pipe buffer.
    Each chunk is written to its own log FILE immediately (flushed), and
    folded into a small, fixed-size in-memory tail (bytearray, trimmed to
    `tail_bytes`) -- never an unbounded accumulation of the full output.
  * A heartbeat thread, independent of whether the child has produced any
    output, prints one line every `heartbeat_interval` seconds (default 10,
    per task) carrying elapsed wall-clock time, the child's pid, and how long
    ago the last byte of output was seen -- the one way a human (or a nested
    runner's own log) can tell "still alive, still producing" from "still
    alive, gone quiet" without waiting for the process to exit. Disable with
    `heartbeat=False`.
  * Timeout and interruption both go through the SAME cleanup path: kill the
    whole process GROUP (`start_new_session=True` + `os.killpg`, the exact
    pattern already used by `tests/build/run_tests.py`'s own `run_subprocess`
    before this module existed), not just the immediate child -- a timed-out
    or Ctrl+C'd test must not leave an orphaned MQSim process still consuming
    CPU. `os.killpg` is POSIX (Linux and macOS both); guarded by
    `hasattr(os, "killpg")` so this degrades to `proc.kill()` rather than
    crashing on a platform without it.
  * The result is a plain, structured `ExecutionResult` -- never an
    exception on a timeout or a nonzero exit, so existing callers keep
    deciding for themselves what a timeout or a failure means to them (see
    `execution_record.execute()`'s own integration, which re-raises
    `subprocess.TimeoutExpired` itself to preserve ITS pre-existing contract
    exactly, rather than this module imposing one).
  * Live forwarding of the child's own bytes to this process's terminal is
    opt-in (`forward=True`), off by default: every runner already decides
    for itself whether to print a child's raw output, and turning that on
    unconditionally would flood batch/suite logs that only want pass/fail.
    Heartbeats and logging happen regardless of `forward`.
"""
from __future__ import annotations

import os
import re
import signal
import subprocess
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

# Lowered from 10.0. The overwhelming majority of this repo's
# individual simulator invocations complete in 1-9 wall-clock seconds
# (confirmed directly: nvme/zns/storage fixtures), so a 10s-interval
# heartbeat thread never got a chance to fire even once before most runs
# already exited -- the live simulator telemetry (host I/O counts,
# wired end-to-end) was real and correct but essentially never seen in
# ordinary use. 3s is still a handful of lines for a multi-minute
# run and negligible per-tick cost (one print, one small file read), but
# lets a realistic 5-10s run actually produce at least one progress report.
DEFAULT_HEARTBEAT_INTERVAL = 3.0
DEFAULT_TAIL_BYTES = 4000
_READ_CHUNK = 65536


@dataclass
class ExecutionResult:
    label: str
    argv: list
    pid: int | None
    returncode: int | None          # None exactly when timed_out is True
    timed_out: bool
    elapsed_seconds: float
    stdout_path: Path | None
    stderr_path: Path | None
    stdout_tail: str
    stderr_tail: str
    heartbeats_emitted: int = 0
    last_line: str = ""

    @property
    def ok(self) -> bool:
        return (not self.timed_out) and self.returncode == 0


def _safe_name(label: str) -> str:
    return re.sub(r"[^A-Za-z0-9_.-]+", "_", label).strip("_") or "run"


def _all_descendant_pids(root_pid: int) -> list:
    """Every PID descending from `root_pid`, found by
    walking `ps`'s own pid/ppid table -- NOT by trusting process-group
    membership. Needed because this module's own `run_live_compat()`
    (used by every migrated tests/storage/*.py script to invoke MQSim)
    calls run_live() with `start_new_session=True` for ITS child exactly
    as the outer, test-runner-level run_live() call already does for the
    storage script itself -- so a real three-level chain (run_tests.py ->
    storage script -> MQSim) puts MQSim in a THIRD, independent session,
    one `os.killpg` at the outermost level cannot reach at all (confirmed
    empirically: an outer timeout left the innermost MQSim process
    orphaned and still running). Walking the actual pid/ppid tree finds
    every descendant regardless of how many separate sessions/process
    groups exist along the way. `ps` is POSIX and available on both
    Linux and macOS; this stays stdlib-only, consistent with the rest of
    this module."""
    try:
        out = subprocess.run(["ps", "-axo", "pid,ppid"], capture_output=True,
                              text=True, timeout=5).stdout
    except Exception:
        return []
    children: dict = {}
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) < 2:
            continue
        try:
            pid, ppid = int(parts[0]), int(parts[1])
        except ValueError:
            continue
        children.setdefault(ppid, []).append(pid)
    result = []
    stack = [root_pid]
    while stack:
        pid = stack.pop()
        for child in children.get(pid, []):
            result.append(child)
            stack.append(child)
    return result


def _kill_process_group(proc: subprocess.Popen) -> None:
    """Best-effort: kill the whole process group a `start_new_session=True`
    child leads, AND every descendant found by walking the real process
    tree (see _all_descendant_pids -- needed for chains that nest more
    than one `start_new_session=True` level deep). Never raises -- a
    process may already be gone, which is the common, harmless race here.
    Descendants are killed before the immediate child/group so that a
    child killed first cannot leave a grandchild briefly un-discoverable
    (ps would no longer show it as that child's descendant once the
    intermediate parent is gone and it is reparented)."""
    for pid in _all_descendant_pids(proc.pid):
        try:
            os.kill(pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError, OSError):
            pass
    if hasattr(os, "killpg"):
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
            return
        except (ProcessLookupError, PermissionError, OSError):
            pass
    try:
        proc.kill()
    except (ProcessLookupError, OSError):
        pass


class _PipeDrain(threading.Thread):
    """Reads one pipe to EOF in raw chunks (not line-buffered), writing every
    chunk to `log_path` immediately and keeping only a bounded tail in
    memory. Updates `self.last_activity` (its own monotonic-time cell,
    read directly by the heartbeat loop -- a plain float attribute, not a
    lock-guarded one: CPython reads/writes of a single float attribute are
    already atomic under the GIL, and a heartbeat that reads a value one
    chunk stale is harmless) for the heartbeat thread's liveness reporting.

    Also exposes `self.last_line`, the most recent complete (or, failing
    that, in-progress) line decoded from this stream -- this is what
    turns a heartbeat from "still alive" into
    "still alive, and here is what it is doing right now" (a compiler
    invocation, a `PASS run <test>` line, a scenario name) without this
    module needing to know anything caller-specific about what a "phase",
    "scenario" or "current test" means for any given child process: it is
    simply whatever text that child itself most recently produced."""

    def __init__(self, fileobj, log_path: Path, tail_bytes: int, forward_to=None):
        super().__init__(daemon=True)
        self._fileobj = fileobj
        self._log_path = log_path
        self._tail_bytes = tail_bytes
        self._forward_to = forward_to
        self.tail = bytearray()
        self.last_activity = time.monotonic()
        self.last_line = ""
        self._partial = ""

    def _update_last_line(self, chunk: bytes) -> None:
        text = chunk.decode("utf-8", "replace")
        combined = self._partial + text
        lines = combined.split("\n")
        self._partial = lines[-1]
        complete = [ln for ln in lines[:-1] if ln.strip()]
        if complete:
            self.last_line = complete[-1].strip()
        elif self._partial.strip():
            # No newline yet, but there IS in-progress output (e.g. a
            # prompt or a line still being written) -- show it rather than
            # a stale previous line, since it is more current information.
            self.last_line = self._partial.strip()

    def run(self) -> None:
        fd = self._fileobj.fileno()
        with open(self._log_path, "wb") as logf:
            while True:
                try:
                    chunk = os.read(fd, _READ_CHUNK)
                except OSError:
                    break
                if not chunk:
                    break
                self.last_activity = time.monotonic()
                logf.write(chunk)
                logf.flush()
                self.tail += chunk
                if len(self.tail) > self._tail_bytes:
                    del self.tail[: len(self.tail) - self._tail_bytes]
                self._update_last_line(chunk)
                if self._forward_to is not None:
                    try:
                        self._forward_to.write(chunk.decode("utf-8", "replace"))
                        self._forward_to.flush()
                    except Exception:
                        pass
        try:
            self._fileobj.close()
        except Exception:
            pass


def _parse_telemetry_file(path: Path) -> dict | None:
    """Best-effort parse of one src/sim/SimulatorTelemetry.h snapshot line
    (`schema=... key=value key=value ...`). Returns None for anything that
    is not a complete, readable snapshot -- a file that does not exist yet,
    one caught mid atomic-rename, or one from a format this function does
    not recognize -- never a partially-parsed dict that could be mistaken
    for a real reading. The write-to-.tmp-then-rename pattern in
    SimulatorTelemetry.h means a reader here only ever sees a complete line
    or no file at all; this still guards defensively against any OS-level
    partial read."""
    try:
        text = path.read_text()
    except (FileNotFoundError, OSError):
        return None
    line = text.strip()
    if not line or "=" not in line:
        return None
    fields: dict = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            fields[k] = v
    return fields or None


def _telemetry_num(d: dict, k: str) -> int | None:
    v = d.get(k)
    if v is None or v == "unavailable":
        return None
    try:
        return int(v)
    except ValueError:
        return None


def _format_progress(prev: dict | None, cur: dict | None, elapsed: float,
                      completion_target: int | None) -> str | None:
    """Render one telemetry snapshot as a concise,
    human-readable progress line -- distinct units (simulated seconds vs.
    wall-clock seconds, never conflated), a completion percentage ONLY when
    the caller supplied a known target (never inferred from `submitted`,
    which can still be mid-ramp and would otherwise risk reporting 100%
    while generation is still in flight), and an explicit "unchanged"
    report rather than silence when the two snapshots carry identical
    counters. Returns None when there is no snapshot at all yet (the
    caller falls back to the plain liveness heartbeat in that case -- this
    function never fabricates a reading)."""
    if cur is None:
        return None

    events_cur = _telemetry_num(cur, "processed_events")
    time_cur = _telemetry_num(cur, "simulated_time_ns")
    sub_cur = _telemetry_num(cur, "host_requests_submitted")
    comp_cur = _telemetry_num(cur, "host_requests_completed")

    if sub_cur is None and comp_cur is None and events_cur is None:
        return None

    if prev is not None and prev == cur:
        parts = []
        if comp_cur is not None:
            parts.append(f"completed={comp_cur}")
        if sub_cur is not None:
            parts.append(f"submitted={sub_cur}")
        detail = ", ".join(parts) if parts else "no counters"
        return f"Host I/O: unchanged since last report ({detail}); elapsed: {elapsed:.1f}s"

    bits = []
    if comp_cur is not None:
        if completion_target and completion_target > 0:
            # Never let a transient counter overshoot read as more than
            # 100% complete, and never claim 100% while outstanding work
            # (submitted but not yet completed) remains.
            pct = min(100.0, 100.0 * comp_cur / completion_target)
            outstanding_vs_target = max(0, completion_target - comp_cur)
            if outstanding_vs_target > 0:
                pct = min(pct, 99.9)
            bits.append(f"Host I/O: {comp_cur}/{completion_target} completed ({pct:.1f}%)")
        else:
            bits.append(f"Host I/O: {comp_cur} completed")
    elif sub_cur is None and events_cur is not None:
        bits.append(f"sim events: {events_cur}")

    if sub_cur is not None:
        bits.append(f"submitted: {sub_cur}")
    if sub_cur is not None and comp_cur is not None:
        bits.append(f"outstanding: {max(0, sub_cur - comp_cur)}")
    if time_cur is not None:
        bits.append(f"sim time: {time_cur / 1e9:.2f}s")
    bits.append(f"elapsed: {elapsed:.1f}s")

    if not bits:
        return None
    return "; ".join(bits)


def run_live(argv: list, *, cwd=None, env: dict | None = None,
             timeout: float | None = None,
             heartbeat: bool = True,
             heartbeat_interval: float = DEFAULT_HEARTBEAT_INTERVAL,
             label: str | None = None, phase: str = "",
             arm_index: int | None = None, arm_total: int | None = None,
             log_dir: Path | str | None = None,
             stdin=subprocess.DEVNULL, forward: bool = False,
             progress_stream=None, tail_bytes: int = DEFAULT_TAIL_BYTES,
             start_new_session: bool = True,
             telemetry_file: Path | str | None = None,
             completion_target: int | None = None) -> ExecutionResult:
    """Run `argv` once, with immediate start/heartbeat/completion reporting,
    persistent logs, and process-group cleanup on timeout or interruption.

    `label` identifies the test/experimental-arm in every message this
    function prints (defaults to the basename of argv[0]). `phase` is an
    optional free-text tag ("build"/"simulate"/"validate"/...) folded into
    the start/heartbeat lines, since this module has no way to know what the
    caller's subprocess is actually doing. `arm_index`/`arm_total` are
    folded in the same way for "invocation 3 of 6"-style reporting.

    `completion_target`: an optional, CALLER-SUPPLIED
    total expected host request count (e.g. a fixed-request-count
    workload's own declared `Limit`/`Generated_Request_Count`). When given,
    the progress line computed from `telemetry_file` reports completed
    work as a percentage of it; when omitted (the default), only raw
    counters are ever shown -- this module never infers a target from
    `host_requests_submitted` itself, since that counter can still be
    mid-ramp and inferring from it risks reporting completion while
    generation is still in flight.

    `telemetry_file`: when set, this function sets
    MQSIM_TELEMETRY_FILE to that path in the CHILD's own environment (no
    caller-side wiring needed beyond passing this one argument) and the
    heartbeat loop polls that path, folding host I/O counts, processed
    events and simulated time directly into each `[heartbeat]` line --
    automatic consumption, with no manual
    side-channel inspection required. A child that is not MQSim itself (or
    one that never gets as far as enabling telemetry) simply never produces
    that file; this stays silent about telemetry in that case rather than
    treating its absence as an error. The file is deliberately NOT read
    back into `ExecutionResult` (unlike stdout/stderr) -- its value is
    purely as live, human-facing progress; a caller wanting the final
    simulator counts already has them in the fixture's own result XML.

    Returns an ExecutionResult; never raises on a timeout or a nonzero exit
    (a KeyboardInterrupt IS re-raised, after the child is cleaned up -- see
    the module docstring).
    """
    label = label or Path(str(argv[0])).name
    stream = progress_stream if progress_stream is not None else sys.stderr
    arm_suffix = f" [{arm_index}/{arm_total}]" if arm_total else ""
    phase_suffix = f" phase={phase}" if phase else ""

    if telemetry_file is not None:
        env = dict(env) if env is not None else dict(os.environ)
        env["MQSIM_TELEMETRY_FILE"] = str(telemetry_file)
    telemetry_path = Path(telemetry_file) if telemetry_file is not None else None

    log_dir = Path(log_dir) if log_dir else Path(
        __import__("tempfile").mkdtemp(prefix="live-exec-"))
    log_dir.mkdir(parents=True, exist_ok=True)
    base = _safe_name(label)
    stdout_path = log_dir / f"{base}.stdout.log"
    stderr_path = log_dir / f"{base}.stderr.log"

    t_start = time.monotonic()

    def _p(msg: str) -> None:
        print(msg, file=stream, flush=True)

    _p(f"[start]  {label}{arm_suffix}{phase_suffix} timeout={timeout!r}s "
       f"logs={stdout_path.name},{stderr_path.name}")

    try:
        proc = subprocess.Popen(argv, cwd=cwd, env=env, stdin=stdin,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                 start_new_session=start_new_session)
    except OSError as e:
        _p(f"[error]  {label}: could not start ({e})")
        return ExecutionResult(label=label, argv=list(argv), pid=None,
                                returncode=None, timed_out=False,
                                elapsed_seconds=time.monotonic() - t_start,
                                stdout_path=None, stderr_path=None,
                                stdout_tail="", stderr_tail="")

    _p(f"[running] {label}{arm_suffix} pid={proc.pid}")

    stdout_drain = _PipeDrain(proc.stdout, stdout_path, tail_bytes,
                               forward_to=(sys.stdout if forward else None))
    stderr_drain = _PipeDrain(proc.stderr, stderr_path, tail_bytes,
                               forward_to=(sys.stderr if forward else None))
    stdout_drain.start()
    stderr_drain.start()

    stop_heartbeat = threading.Event()
    heartbeats_emitted = [0]

    def _most_recent_line() -> str:
        # Whichever stream produced output more recently wins -- this is
        # "what is the child doing right now", not "what did stdout say",
        # so stderr-only diagnostics (warnings, a build's own `cp` lines on
        # some platforms) are not permanently shadowed by an otherwise
        # quieter stdout.
        if stderr_drain.last_activity > stdout_drain.last_activity:
            return stderr_drain.last_line
        return stdout_drain.last_line or stderr_drain.last_line

    last_telemetry = [None]  # 1-cell mutable: previous snapshot, for the trend note in _telemetry_status

    def _heartbeat_loop():
        while not stop_heartbeat.wait(heartbeat_interval):
            now = time.monotonic()
            elapsed = now - t_start
            progress_line = None
            if telemetry_path is not None:
                cur = _parse_telemetry_file(telemetry_path)
                progress_line = _format_progress(last_telemetry[0], cur, elapsed,
                                                   completion_target)
                last_telemetry[0] = cur if cur is not None else last_telemetry[0]
            if progress_line is not None:
                # Real simulator progress, when available,
                # IS the primary report -- the plain liveness heartbeat below
                # is the fallback, not the other way around.
                _p(f"[progress] {label}{arm_suffix}{phase_suffix} {progress_line}")
            else:
                since_output = now - max(stdout_drain.last_activity, stderr_drain.last_activity)
                last_line = _most_recent_line()
                last_line_suffix = f" last_line={last_line[:120]!r}" if last_line else ""
                # A caller that asked for telemetry (passed telemetry_file)
                # but has not gotten a snapshot yet -- the child is not
                # MQSim, or it is MQSim but has not produced one yet -- says
                # so explicitly, rather than looking identical to a caller
                # that never asked for telemetry at all.
                telemetry_suffix = " telemetry unavailable" if telemetry_path is not None else ""
                _p(f"[heartbeat] {label}{arm_suffix}{phase_suffix} "
                   f"elapsed={elapsed:.0f}s pid={proc.pid} "
                   f"last_output={since_output:.0f}s_ago{last_line_suffix}{telemetry_suffix}")
            heartbeats_emitted[0] += 1

    hb_thread = None
    if heartbeat and heartbeat_interval > 0:
        hb_thread = threading.Thread(target=_heartbeat_loop, daemon=True)
        hb_thread.start()

    timed_out = False
    try:
        try:
            proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            _p(f"[timeout] {label}{arm_suffix} exceeded {timeout}s -- "
               f"killing process group")
            _kill_process_group(proc)
            proc.wait()
    except KeyboardInterrupt:
        _p(f"[interrupt] {label}{arm_suffix}: cleaning up pid={proc.pid}")
        _kill_process_group(proc)
        proc.wait()
        stop_heartbeat.set()
        if hb_thread:
            hb_thread.join(timeout=2)
        stdout_drain.join(timeout=5)
        stderr_drain.join(timeout=5)
        raise
    finally:
        stop_heartbeat.set()
        if hb_thread:
            hb_thread.join(timeout=2)

    stdout_drain.join(timeout=30)
    stderr_drain.join(timeout=30)

    elapsed = time.monotonic() - t_start
    returncode = None if timed_out else proc.returncode
    status = "timeout" if timed_out else ("ok" if returncode == 0 else f"exit={returncode}")
    _p(f"[done]   {label}{arm_suffix} {status} elapsed={elapsed:.1f}s")

    return ExecutionResult(
        label=label, argv=list(argv), pid=proc.pid,
        returncode=returncode, timed_out=timed_out, elapsed_seconds=elapsed,
        stdout_path=stdout_path, stderr_path=stderr_path,
        stdout_tail=bytes(stdout_drain.tail).decode("utf-8", "replace"),
        stderr_tail=bytes(stderr_drain.tail).decode("utf-8", "replace"),
        heartbeats_emitted=heartbeats_emitted[0],
        last_line=_most_recent_line(),
    )


@dataclass
class CompatResult:
    """Just enough of subprocess.CompletedProcess's own interface (.returncode,
    .stdout, .stderr) for run_live_compat to be a drop-in replacement at each
    of the ~55 tests/storage/*.py call sites this was written for -- every one
    of which was `p = subprocess.run([...], cwd=d, stdin=subprocess.DEVNULL,
    capture_output=True, text=True, timeout=timeout)` followed by reading
    `p.returncode`/`p.stdout`/`p.stderr` (combined or separately) from the
    result. Not a general subprocess.CompletedProcess substitute -- e.g. no
    .check_returncode(), which nothing at any of those call sites uses."""
    returncode: int
    stdout: str
    stderr: str


def run_live_compat(argv: list, *, cwd=None, timeout: float | None = None,
                     label: str | None = None, log_dir: Path | str | None = None,
                     telemetry: bool = True,
                     completion_target: int | None = None,
                     **kwargs) -> CompatResult:
    """One drop-in replacement for the
    `subprocess.run([...], cwd=d, stdin=subprocess.DEVNULL,
    capture_output=True, text=True, timeout=timeout)` call shape repeated,
    essentially verbatim, across ~55 tests/storage/*.py scripts (an earlier
    migration pass migrated 3 of the highest-leverage ones by hand, each writing its own
    small local wrapper around run_live(); this is that same wrapper, written
    once, for every remaining script to call directly instead of
    reimplementing it a 55th time).

    Preserves the exact two behaviors every one of those call sites already
    depends on:
      * `.returncode`, `.stdout`, `.stderr` readable as attributes (not a
        tuple) -- several call sites do `p.stdout + p.stderr`, others read
        them separately; this returns both, read back in FULL from the log
        files run_live() always writes (never the bounded in-memory tail),
        since multiple call sites search for a substring -- "ERROR", a
        specific occupancy value -- not guaranteed to be near the end of a
        long simulation's output.
      * A timeout raises `subprocess.TimeoutExpired`, exactly as the
        subprocess.run() call it replaces did -- confirmed necessary, not
        just defensive: at least 32 of these scripts have their own
        `except subprocess.TimeoutExpired:` around this exact call, treating
        it as a `rc="TIMEOUT"` sentinel result rather than a crash. A
        same-shaped but silently-returning replacement would have turned
        every one of those into a different, wrong code path instead of
        preserving it.

    `log_dir` defaults to `cwd` (the test's own disposable scratch directory
    for this one case/configuration) rather than a fresh, unrelated tempdir,
    so a case's simulator stdout/stderr logs land next to the
    ssdconfig.xml/workload.xml/workload_scenario_1.xml they belong with --
    convenient for a human inspecting one failed case's own directory, and
    consistent with test_p5/test_p6/test_t6's own already-migrated
    convention. `kwargs` absorbs `stdin=subprocess.DEVNULL`,
    `capture_output=True`, `text=True` unchanged at call sites that still
    pass them (so a call site did not strictly need to drop them to switch
    functions) -- they are meaningless to run_live() (which always captures
    text output to DEVNULL-fed children) and are simply ignored.

    `telemetry` (default True): every call site here
    invokes the MQSim binary itself, so unlike run_live()'s own general
    `telemetry_file` parameter (opt-in, since most of ITS callers are not
    MQSim), this one defaults ON -- a telemetry snapshot path inside the
    test's own `cwd` is wired automatically, giving every one of these ~55
    scripts' own [heartbeat] lines live host-request-submitted/completed
    and simulated-event/time counters with no per-script change. Confirmed
    negligible overhead (statistically indistinguishable from zero on
    representative workloads) is why this
    defaults on rather than requiring each script to opt in individually.
    Pass `telemetry=False` to suppress it for a call site that has its own
    reason not to want it (e.g. one that already manages
    MQSIM_TELEMETRY_FILE itself).

    `completion_target`: forwarded to run_live() unchanged --
    pass the workload's own known total host-request count, if the caller
    has one, to get a completion percentage in the progress line.
    """
    telemetry_file = (Path(cwd) / ".mqsim_telemetry.log") if (telemetry and cwd is not None) else None
    result = run_live(argv, cwd=cwd, stdin=subprocess.DEVNULL, timeout=timeout,
                       label=label, phase="simulate",
                       log_dir=log_dir if log_dir is not None else cwd,
                       telemetry_file=telemetry_file,
                       completion_target=completion_target)
    if result.timed_out:
        raise subprocess.TimeoutExpired(cmd=argv, timeout=timeout)
    stdout = result.stdout_path.read_text(errors="replace") if result.stdout_path else ""
    stderr = result.stderr_path.read_text(errors="replace") if result.stderr_path else ""
    return CompatResult(returncode=result.returncode, stdout=stdout, stderr=stderr)
