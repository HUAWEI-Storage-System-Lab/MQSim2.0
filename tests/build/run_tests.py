#!/usr/bin/env python3
"""Public test orchestrator behind `make test*`.

WHY THIS EXISTS.  There was previously no single, honest entry point for
"run the mandatory core regression": each test area (unit, NVMe, ZNS, storage,
KV, MoE) has its own runner with its own CLI and its own exit-code convention,
and the 58-script storage area in particular had no aggregator at all. This
file is a thin, data-driven dispatcher over `tests/build/test_inventory.json`
(the machine-readable target-to-suite mapping) -- it does not reimplement any
test, it only runs the existing ones with an explicitly identified binary and
aggregates their own pass/fail/skip signal honestly.

BINARY PROVENANCE.  Every invocation prints the resolved binary's absolute
path and SHA-256 before running anything, and that is the ONLY binary used for
every suite in the run -- never a historical binary discovered from some other
directory. Default: `<repo_root>/MQSim`, built fresh by `make` if the Makefile
target that calls this script depends on it (every `make test*` target does).
Override with `--binary PATH`.

CLASSIFICATION.  "core" categories are the mandatory release-qualification
suites; a failure there is a real failure and this script's exit code says
so. "experimental" categories (KV, MoE, and the storage/example items that
depend on that framework) are run and reported in full, with real failures
and skips visible -- but a known, already-documented experimental failure
does not, by itself, make `--category core`/`all` report a false pass OR a
false fail: `core`'s exit code depends only on core categories; `experimental`
and `all` propagate their own genuine results honestly (see --category all).

USAGE
    tests/build/run_tests.py --category core        # make test
    tests/build/run_tests.py --category unit         # make test-unit
    tests/build/run_tests.py --category nvme         # make test-nvme
    tests/build/run_tests.py --category zns          # make test-zns
    tests/build/run_tests.py --category storage      # make test-storage
    tests/build/run_tests.py --category examples     # make test-examples
    tests/build/run_tests.py --category experimental # make test-experimental
    tests/build/run_tests.py --category all          # make test-all
    tests/build/run_tests.py --category core --binary /path/to/MQSim
    tests/build/run_tests.py --category storage --json /tmp/storage_summary.json

EXIT STATUS.  0 when every suite in the selected category's own classification
contract is satisfied (core categories: all passed; experimental categories:
the orchestration itself ran cleanly -- genuine experimental failures are
reported, not swallowed, but see the module docstring above: they are
EXPECTED and documented, so `--category experimental`'s own exit code reports
them plainly rather than pretending success). Nonzero otherwise. `all`'s exit
code is nonzero if ANY core suite failed, OR if the orchestration itself could
not run every suite (a crash, a missing dependency) -- never silently 0 on a
real core failure.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
INVENTORY_PATH = REPO / "tests" / "build" / "test_inventory.json"

sys.path.insert(0, str(REPO / "tests" / "common"))
from live_exec import run_live  # noqa: E402

# One fresh, disposable log directory per `run_tests.py`
# invocation (printed once, in print_header(), so "where are the logs"
# has one obvious answer for the whole run) -- not a persistent,
# repo-relative path, consistent with every other mktemp-based scratch
# directory already used throughout this test infrastructure.
RUN_LOG_DIR = Path(tempfile.mkdtemp(prefix="mqsim-run-logs-"))


def load_inventory() -> dict:
    return json.loads(INVENTORY_PATH.read_text())


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


class SuiteResult:
    def __init__(self, name: str, classification: str):
        self.name = name
        self.classification = classification
        self.status = None  # "PASS" | "FAIL" | "SKIP" | "BLOCKED" | "NOT_EXECUTED"
        self.detail = ""
        self.seconds = 0.0

    def as_dict(self):
        return {"name": self.name, "classification": self.classification,
                "status": self.status, "detail": self.detail,
                "seconds": round(self.seconds, 1)}


def run_subprocess(argv, cwd=None, env=None, timeout=None, label=None, phase="",
                    arm_index=None, arm_total=None, forward=False):
    """Run argv, killing its ENTIRE process group on timeout.

    A plain `subprocess.run(..., timeout=...)` only kills its immediate
    child. Every suite here is itself a test-runner script that launches its
    own MQSim child (a two-level chain), and a timeout at this level used to
    leave that grandchild orphaned and running indefinitely -- reproduced
    directly: an outer timeout fired while test_p5_preconditioning_
    correctness.py was blocked in its own internal subprocess.run() waiting
    on MQSim, and killing the python process left that MQSim instance
    reparented and still running. `start_new_session=True` puts the whole
    chain in its own process group so `os.killpg` reaches every descendant.

    Delegates to live_exec.run_live(), which performs exactly the
    same process-group kill on timeout (this function's own original
    rationale, unchanged), while adding the immediate [start]/[running]
    line, a periodic [heartbeat] (default every 10s) and real on-disk logs
    under RUN_LOG_DIR -- this is the ONE place every category's own suite
    dispatch (run_script_suite, run_unit_suite, run_example*) ultimately
    goes through, so fixing it here is what makes every one of them
    observable rather than silent. `out` keeps its pre-existing shape (the
    combined text a caller's `out.strip().splitlines()[-1]` already relies
    on) by concatenating stdout's and stderr's tails -- run_live keeps the
    two streams separately logged on disk, but no existing caller here
    depends on their exact interleaving, only on being able to find the
    last meaningful line.
    """
    result = run_live(argv, cwd=cwd, env=env, timeout=timeout,
                       label=label or " ".join(str(a) for a in argv)[:60],
                       phase=phase, log_dir=RUN_LOG_DIR,
                       arm_index=arm_index, arm_total=arm_total, forward=forward)
    rc = "TIMEOUT" if result.timed_out else result.returncode
    out = (result.stdout_tail or "") + (result.stderr_tail or "")
    return rc, out, result.elapsed_seconds


def run_script_suite(entry: dict, binary: Path, timeout=None,
                      arm_index=None, arm_total=None) -> SuiteResult:
    path = REPO / entry["path"]
    r = SuiteResult(entry["path"], entry["classification"])
    if not path.exists():
        r.status, r.detail = "BLOCKED", f"missing: {path}"
        return r
    argv = [sys.executable, str(path)]
    env = os.environ.copy()
    if entry.get("binary_flag"):
        argv += [entry["binary_flag"], str(binary)]
    if entry.get("binary_env"):
        env[entry["binary_env"]] = str(binary)
    argv += entry.get("extra_args", [])
    rc, out, dt = run_subprocess(argv, timeout=timeout, label=entry["path"], phase="test",
                                  arm_index=arm_index, arm_total=arm_total)
    r.seconds = dt
    if rc == 0:
        r.status = "PASS"
    elif rc == "TIMEOUT":
        r.status, r.detail = "BLOCKED", "timed out"
    else:
        last_line = out.strip().splitlines()[-1] if out.strip() else ""
        r.status, r.detail = "FAIL", f"rc={rc}; {last_line}"
    return r


def _print_suite_result_now(r: "SuiteResult", index: int, total: int, tally: dict) -> None:
    """Print one script's own result THE MOMENT it is
    known, with the suite's own running position and pass/fail/skip tally
    -- never buffered until summarize() walks the full, already-complete
    results list at the very end (which is what every one of these
    dispatch loops did before: a 58-script storage run produced NOTHING
    about which of the 58 had finished until script #58 itself returned).
    `tally` is the caller's own running dict, mutated here, so the same
    counts are both printed immediately and available for the final
    summarize() call afterwards -- one source of truth, not two."""
    tally[r.status] = tally.get(r.status, 0) + 1
    remaining = total - index
    counts = " ".join(f"{k.lower()}={v}" for k, v in tally.items() if v)
    mark = {"PASS": "PASS", "FAIL": "FAIL", "BLOCKED": "BLKD", "SKIP": "SKIP"}.get(r.status, r.status)
    line = (f"  [{index}/{total}] [{mark:4s}] {r.name} ({r.seconds:.1f}s) -- "
            f"{counts}, {remaining} remaining")
    if r.detail:
        line += f"  -- {r.detail}"
    print(line, flush=True)


def run_script_list_suite(dir_rel: str, scripts: list, classification: str,
                           binary_flag: str, binary: Path, timeout=None) -> list:
    results = []
    total = len(scripts)
    tally: dict = {}
    for i, name in enumerate(scripts, start=1):
        entry = {"path": f"{dir_rel}/{name}", "classification": classification,
                 "binary_flag": binary_flag}
        r = run_script_suite(entry, binary, timeout=timeout, arm_index=i, arm_total=total)
        _print_suite_result_now(r, i, total, tally)
        results.append(r)
    return results


def run_unit_suite() -> SuiteResult:
    r = SuiteResult("tests/unit (make)", "core")
    # 3600s is a leftover, now very generous, budget from before
    # tests/unit/Makefile's production-object cache was made reusable
    # across linked tests: `make -C tests/unit` used to recompile its own
    # shared production closure once per LINKED test with no object reuse
    # at all, and two real attempts under ordinary load on this host both
    # made genuine, confirmed forward progress but still exceeded 1800s --
    # a throughput problem with that architecture, not a stall. The
    # reusable-cache design replaced it with a cached, incremental object
    # graph: a clean `make check` (119/119 tests, build+execute) now
    # measures ~117s on this same host, ~15x faster. Left at 3600s rather
    # than tightened, since retuning an existing, still-correct timeout is
    # out of scope here; see tests/unit/Makefile for the measurement this
    # comment now reflects.
    # forward=True -- the Makefile's own
    # check-compile-only/check-linked recipes already print one
    # "[n/total] PASS/FAIL compile|run|build <test>" line per test,
    # unbuffered at the shell level (plain `echo`), the moment each test
    # finishes. Before this, that output only ever reached a human via the
    # heartbeat's own 10s-sampled "last_line" snapshot -- real, but far too
    # coarse to show which of ~121 tests had completed. Forwarding it live
    # costs nothing extra (heartbeats/logging still happen regardless of
    # `forward`, per live_exec's own design) and needs no change to the
    # Makefile's test-selection or execution semantics.
    rc, out, dt = run_subprocess(["make", "-C", "tests/unit"], cwd=REPO, timeout=3600,
                                  label="tests/unit (make)", phase="build", forward=True)
    r.seconds = dt
    if rc == 0:
        r.status = "PASS"
    else:
        r.status, r.detail = "FAIL", (out.strip().splitlines()[-1] if out.strip() else f"rc={rc}")
    return r


def _read_results_csv(path: Path) -> list:
    """Parse a results.csv, skipping leading '#'-prefixed provenance
    comment lines (binary_sha256, ssdconfig_sha256, etc.) that several
    examples' own scripts emit before the real header row."""
    lines = [ln for ln in path.read_text().splitlines() if not ln.startswith("#")]
    return list(csv.DictReader(lines))


def _need(rows: list, n: int) -> str | None:
    return None if len(rows) == n else f"expected {n} rows, got {len(rows)}"


def _completed(r: dict, gen_key="requests_generated", serv_key="requests_serviced", label=""):
    """requires generated == serviced > 0; returns an error string or None."""
    g, s = int(r[gen_key]), int(r[serv_key])
    if g <= 0 or s <= 0:
        return f"{label}: zero generated/serviced requests (generated={g} serviced={s})"
    if g != s:
        return f"{label}: generated ({g}) != serviced ({s}) -- host-level completion did not reach quiescence"
    return None


def _check_01_basic_nvme(rows):
    if (e := _need(rows, 11)): return e
    for r in rows:
        lbl = f"QD={r['queue_depth']}"
        if (e := _completed(r, label=lbl)): return e
        for field in ("iops", "device_response_time_us", "end_to_end_delay_us"):
            if float(r[field]) <= 0: return f"{lbl}: non-positive {field}"
    return None


def _check_02_nand_technologies(rows):
    if (e := _need(rows, 9)): return e
    for r in rows:
        lbl = f"{r['technology']}/{r['study']}"
        if (e := _completed(r, label=lbl)): return e
        if float(r["device_response_time_us"]) <= 0: return f"{lbl}: non-positive device_response_time_us"
        if int(r["usable_logical_page_capacity"]) <= 0: return f"{lbl}: non-positive usable_logical_page_capacity"
    return None


def _check_03_one_shot_programming(rows):
    if (e := _need(rows, 2)): return e
    for r in rows:
        lbl = f"mode={r['mode']}"
        if (e := _completed(r, label=lbl)): return e
        if float(r["device_response_time_write_us"]) <= 0: return f"{lbl}: non-positive device_response_time_write_us"
        if r["total_gc_executions"] != "0":
            return f"{lbl}: total_gc_executions={r['total_gc_executions']} (expected 0 -- command counts untrustworthy otherwise)"
        one_shot = int(r["one_shot_single_cmd"]) + int(r["one_shot_multi_cmd"])
        ordinary = int(r["ordinary_single_cmd"]) + int(r["ordinary_multiplane_cmd"])
        if r["mode"] == "on" and not (one_shot > 0 and ordinary == 0):
            return f"{lbl}: expected one-shot commands > 0 and ordinary commands == 0, got one_shot={one_shot} ordinary={ordinary}"
        if r["mode"] == "off" and not (ordinary > 0 and one_shot == 0):
            return f"{lbl}: expected ordinary commands > 0 and one-shot commands == 0, got one_shot={one_shot} ordinary={ordinary}"
    return None


def _check_04_pslc(rows):
    if (e := _need(rows, 4)): return e
    for r in rows:
        lbl = f"{r['config']}/{r['workload']}"
        if (e := _completed(r, label=lbl)): return e
        for field in ("device_response_time_write_us", "iops_write", "lifetime_seconds",
                      "workload_window_seconds", "implied_concurrency"):
            if float(r[field]) <= 0: return f"{lbl}: non-positive {field}"
    return None


def _check_05_fdp(rows):
    if (e := _need(rows, 2)): return e
    for r in rows:
        lbl = f"placement={r['placement']}"
        if int(r["requests_serviced_hot"]) <= 0 or int(r["requests_serviced_cold"]) <= 0:
            return f"{lbl}: zero requests serviced for hot or cold stream"
        if int(r["total_gc_executions"]) <= 0:
            return f"{lbl}: total_gc_executions=0 -- the GC-pressure precondition this example's own numbers depend on did not hold"
        if int(r["issued_userio_flash_program_transaction"]) <= 0:
            return f"{lbl}: no physical user-write program transactions"
    return None


def _check_06_zns(rows):
    if (e := _need(rows, 3)): return e
    by_config = {r["config"]: r for r in rows}
    for name in ("conventional_fdp", "conventional_nonfdp", "zns"):
        if name not in by_config: return f"missing expected config row '{name}'"
    for r in rows:
        if int(r["logical_sectors_written"]) <= 0:
            return f"{r['config']}: non-positive logical_sectors_written"
        if r.get("write_amplification_valid") != "true":
            return f"{r['config']}: write_amplification_valid={r.get('write_amplification_valid')!r} (expected 'true' -- a WAF figure computed from an invalid/zero-denominator run cannot be trusted)"

    # Controlled comparison: all three arms are expected to write the
    # IDENTICAL logical volume (only the placement/management policy
    # differs) -- already enforced by run_experiment.sh itself before this
    # CSV is even written, but checked again here independently, directly
    # against the actual produced numbers, not merely trusting the
    # producer's own exit code.
    sectors = {r["config"]: int(r["logical_sectors_written"]) for r in rows}
    if len(set(sectors.values())) != 1:
        return f"logical_sectors_written diverges across arms (expected identical across all three): {sectors}"

    fdp = by_config["conventional_fdp"]
    if int(fdp["total_gc_executions"]) <= 0:
        return "conventional_fdp: total_gc_executions=0 -- the GC-pressure baseline this example contrasts against ZNS did not materialize"
    if float(fdp["device_response_time_write_us"]) <= 0:
        return "conventional_fdp: non-positive device_response_time_write_us"

    zns = by_config["zns"]
    # This example's own workload specifically cycles the same zone through
    # fill/reset/refill EXACTLY three separate times (see README's
    # "Experimental setup") -- required to be exactly 3, not merely ">= 3":
    # a workload or scheduling regression that produced an extra,
    # unintended reset would still pass a ">=" check.
    if int(zns["total_zone_resets"]) != 3:
        return f"zns: total_zone_resets={zns['total_zone_resets']} (expected exactly 3 -- this example's own workload design cycles one zone through fill/reset/refill exactly three times)"
    if zns["total_gc_executions"] != "0":
        return f"zns: total_gc_executions={zns['total_gc_executions']} (expected 0 for host-managed sequential writes)"
    # derived_waf_x1000 == 1000 is an INTEGER-TRUNCATED figure
    # ((user+gc+map)*1000 // user) -- a nonzero gc+map smaller than
    # user/1000 would ALSO truncate to exactly 1000 and look
    # indistinguishable from true unity. The only mathematically exact
    # proof that WAF is exactly 1.000 (not merely "rounds to 1.000") is
    # that GC and mapping issued ZERO physical program transactions of
    # their own -- checked directly here, never inferred from the rounded
    # derived_waf_x1000 figure alone.
    if zns.get("issued_gc_program_tr") != "0":
        return f"zns: issued_gc_program_tr={zns.get('issued_gc_program_tr')!r} (expected exactly '0' -- WAF cannot be claimed as exactly 1.000 with nonzero GC writes, regardless of what the truncated derived_waf_x1000 figure shows)"
    if zns.get("issued_mapping_program_tr") != "0":
        return f"zns: issued_mapping_program_tr={zns.get('issued_mapping_program_tr')!r} (expected exactly '0' -- WAF cannot be claimed as exactly 1.000 with nonzero mapping writes, regardless of what the truncated derived_waf_x1000 figure shows)"
    if zns["derived_waf_x1000"] != "1000":
        return f"zns: derived_waf_x1000={zns['derived_waf_x1000']} (expected exactly 1000, i.e. WAF 1.000)"
    return None


def _check_07_onfi(rows):
    if (e := _need(rows, 8)): return e
    for r in rows:
        lbl = f"{r['geometry']}/{r['mode']}/qd{r['queue_depth']}"
        if (e := _completed(r, label=lbl)): return e
        if float(r["device_response_time_us"]) <= 0: return f"{lbl}: non-positive device_response_time_us"
    return None


def _check_08_splitftl_jbof(rows):
    if (e := _need(rows, 4)): return e
    for r in rows:
        lbl = f"{r['backends']}dev/{r['dpu']}"
        if (e := _completed(r, label=lbl)): return e
        if float(r["iops"]) <= 0: return f"{lbl}: non-positive IOPS"
        if float(r["device_response_time_us"]) <= 0: return f"{lbl}: non-positive device_response_time_us"
        # fragments_queued_for_core is legitimately 0 for every uncapped row
        # (no DPU constraint to queue against) -- not checked for positivity.
    return None


def _check_11_warp_fig5(rows):
    if (e := _need(rows, 6)): return e
    for r in rows:
        lbl = f"{r['condition_label']}/M={r['M']}"
        g, s = int(r["total_generated"]), int(r["total_serviced"])
        if g <= 0 or s <= 0 or g != s:
            return f"{lbl}: generated/serviced mismatch or zero (generated={g} serviced={s})"
        if float(r["waf"]) <= 0: return f"{lbl}: non-positive WAF"
        if int(r["total_gc_executions"]) <= 0:
            return f"{lbl}: total_gc_executions=0 -- no GC activity, placement attribution is vacuous"
    return None


def _check_12_pslc_conventional(rows):
    if (e := _need(rows, 10)): return e
    for r in rows:
        lbl = f"v={r['write_volume_requests']}/seed={r['seed']}"
        if (e := _completed(r, label=lbl)): return e
        if r["total_gc_executions"] != "0" or r["total_wl_executions"] != "0":
            return f"{lbl}: conventional GC/WL fired (gc={r['total_gc_executions']} wl={r['total_wl_executions']}) -- this sweep's fold-back-only overhead reading assumes neither ever does"
        if int(r["pslc_host_writes"]) <= 0:
            return f"{lbl}: pslc_host_writes=0 -- the pSLC cache was never exercised"
    return None


def _check_13_warp_fig4(rows):
    if (e := _need(rows, 72)): return e
    for r in rows:
        lbl = f"split={r['capacity_split_seq']}/{r['condition']}/t={r['total_requests']}/seed{r['seed_idx']}"
        g, s = int(r["total_generated"]), int(r["total_serviced"])
        if g <= 0 or s <= 0 or g != s:
            return f"{lbl}: generated/serviced mismatch or zero (generated={g} serviced={s})"
        if float(r["waf"]) <= 0: return f"{lbl}: non-positive WAF"
        int(r["total_gc_executions"])  # must parse as an int; may legitimately be 0 at the smallest checkpoint
    return None


def _check_14_zlfs_fig1(rows):
    if (e := _need(rows, 45)): return e
    for r in rows:
        lbl = r["run_id"]
        # n_zones_observed is NOT a concurrency proof by itself -- it reads
        # the same for this single-flow sequential-traversal dataset as it
        # does for the genuinely concurrent one (both report
        # n_zones_observed == n_zones), so it is checked here only as a
        # sanity bound (a zone really was touched, within the configured
        # range), never as evidence of simultaneous cross-zone activity.
        # See _check_14_concurrent_zone_diagnostic below for the actual
        # concurrency check, which this dataset is not expected to pass.
        n_zones, n_obs = int(r["n_zones"]), int(r["n_zones_observed"])
        if n_obs <= 0 or n_obs > n_zones:
            return f"{lbl}: n_zones_observed={n_obs} out of range for n_zones={n_zones}"
        if float(r["lifetime_seconds"]) <= 0: return f"{lbl}: non-positive lifetime_seconds"
        if r["mode"] == "write" and int(r["issued_userio_program_tr"]) <= 0:
            return f"{lbl}: zero physical program transactions for a WRITE run"
        if r["mode"] == "read" and int(r["issued_userio_read_tr"]) <= 0:
            return f"{lbl}: zero physical read transactions for a READ run"
    return None


# Minimum throughput-scaling ratio (bandwidth at n_zones=16 over bandwidth
# at n_zones=1, same workload/topology) required to accept a dataset as
# PERFORMANCE evidence consistent with genuine concurrent cross-zone
# activity. Chosen well below the ~14-16x actually measured for the real
# concurrent mechanism (see concurrent_zone_diagnostic.csv), and well
# above the ~1.0-1.05x the old single-flow sequential-traversal
# mechanism's own results.csv produces for reads specifically (confirmed
# directly, see _demonstrate_sequential_data_fails_concurrency_check
# below) -- a wide margin on both sides, not a threshold tuned to the
# exact numbers on either side of it.
#
# IMPORTANT, stated plainly: this ratio is a PERFORMANCE-REGRESSION check,
# not a direct concurrency CORRECTNESS measurement. This simulator's
# output schema has no request-level instrumentation (no counter of how
# many individual host requests were simultaneously outstanding across
# distinct zones at any instant) -- see EVIDENCE_FINDINGS.md item 8 for
# the full analysis. Aggregate bandwidth scaling with zone count is
# strong, falsifiable, mechanistically-grounded evidence CONSISTENT WITH
# genuine concurrent access (a strictly sequential, non-overlapping
# service model cannot produce it), but a ratio check can only catch a
# regression away from that signature; it cannot, by itself, prove
# request-level overlap occurred. This limitation is inherent to what
# this simulator currently reports, not a gap in this specific check.
MIN_CONCURRENCY_SCALING_RATIO = 5.0

# The exact configurations examples/14-zlfs-fig1/diagnose_true_concurrency.py
# is expected to have produced (see that script's own `points` list) --
# checked for completeness, not merely "at least one point to compare."
# An earlier version of this check only required ONE (workload, topology)
# key to exist with both n_zones=1 and n_zones=16 present, which a
# reviewer confirmed still passes when every other row (including the
# entire topology=b sweep) is deleted.
EXPECTED_CONCURRENT_ZONE_MATRIX = {
    ("write_4k", "a"): (1, 4, 8, 16, 32),
    ("read_4k", "a"): (1, 4, 8, 16, 32),
    ("write_4k", "b"): (16, 32),
}
# gen_workload_concurrent.py's own fixed constants (AGGREGATE_QD,
# REQS_PER_ZONE) -- duplicated here deliberately (not imported) so this
# checker verifies the PRODUCER's output against an independently-stated
# expectation, not against the producer's own constants reflected back at
# itself.
CONCURRENT_ZONE_AGGREGATE_QD = 32
CONCURRENT_ZONE_REQS_PER_ZONE = 1024


def _check_concurrency_scaling(rows_by_workload_topology: dict) -> str | None:
    """rows_by_workload_topology: {(workload, topology): {n_zones: bandwidth_bps}}.
    Requires n_zones=16 bandwidth >= MIN_CONCURRENCY_SCALING_RATIO x n_zones=1
    bandwidth, for every (workload, topology) pair that has both points.
    See MIN_CONCURRENCY_SCALING_RATIO's own module-level comment for why
    this is a performance-regression signal, not a direct correctness
    proof of request-level concurrency."""
    checked_any = False
    for (workload, topology), by_n in rows_by_workload_topology.items():
        if 1 not in by_n or 16 not in by_n:
            continue
        checked_any = True
        ratio = by_n[16] / by_n[1]
        if ratio < MIN_CONCURRENCY_SCALING_RATIO:
            return (f"{workload}/topology={topology}: bandwidth ratio at n_zones=16 vs n_zones=1 "
                     f"is only {ratio:.2f}x (required >= {MIN_CONCURRENCY_SCALING_RATIO}x) -- "
                     f"this is not evidence of concurrent cross-zone access")
    if not checked_any:
        return "no (workload, topology) pair had both n_zones=1 and n_zones=16 to compare"
    return None


def _check_14_concurrent_zone_diagnostic(rows):
    """Checked against concurrent_zone_diagnostic.csv (produced by
    diagnose_true_concurrency.py, NOT run_experiment.sh / results.csv) --
    the genuinely-concurrent-flows mechanism. Three layers, in order:

    1. Matrix completeness: every (workload, topology, n_zones)
       combination in EXPECTED_CONCURRENT_ZONE_MATRIX must be present.
       Confirmed to actually reject an incomplete matrix (a reviewer's
       disposable copy with all but 3 rows deleted) -- previously it did
       not.
    2. Per-row correctness: total_requests_completed must equal exactly
       n_zones x CONCURRENT_ZONE_REQS_PER_ZONE (every flow completes its
       own fixed request count, not merely "some positive number"),
       per_flow_queue_depth must equal exactly
       CONCURRENT_ZONE_AGGREGATE_QD // n_zones (the configured aggregate
       queue depth was actually split as designed), and bandwidth/lifetime
       must be positive.
    3. The bandwidth-scaling check (see _check_concurrency_scaling) --
       explicitly a performance-regression signal, not a direct
       concurrency-correctness proof; see MIN_CONCURRENCY_SCALING_RATIO's
       own comment. Checked for BOTH reads and writes, since the old
       single-flow mechanism's own early-write-acknowledgment behavior can
       make writes alone look falsely flat-then-scaling regardless of real
       concurrency (see README's "Genuine concurrent zone access" section)
       -- reads are the mechanism-distinguishing signal that cannot be
       explained by acknowledgment timing alone."""
    seen = {}
    for r in rows:
        key = (r["workload"], r["topology"])
        seen.setdefault(key, set()).add(int(r["n_zones"]))

    for key, expected_ns in EXPECTED_CONCURRENT_ZONE_MATRIX.items():
        if key not in seen:
            return f"missing {key[0]}/topology={key[1]} entirely"
        missing_ns = set(expected_ns) - seen[key]
        if missing_ns:
            return f"{key[0]}/topology={key[1]}: missing n_zones={sorted(missing_ns)}"

    by_workload_topology_bw = {}
    for r in rows:
        key = (r["workload"], r["topology"])
        n = int(r["n_zones"])
        if key not in EXPECTED_CONCURRENT_ZONE_MATRIX or n not in EXPECTED_CONCURRENT_ZONE_MATRIX[key]:
            continue  # an unexpected extra row is not itself a failure; completeness is already checked above
        lbl = f"{r['workload']}/topology={r['topology']}/n={n}"

        completed = int(r["total_requests_completed"])
        expected_completed = n * CONCURRENT_ZONE_REQS_PER_ZONE
        if completed != expected_completed:
            return (f"{lbl}: total_requests_completed={completed}, expected exactly "
                     f"{expected_completed} ({n} flows x {CONCURRENT_ZONE_REQS_PER_ZONE} each)")

        qd = int(r["per_flow_queue_depth"])
        expected_qd = CONCURRENT_ZONE_AGGREGATE_QD // n
        if qd != expected_qd:
            return (f"{lbl}: per_flow_queue_depth={qd}, expected exactly {expected_qd} "
                     f"(configured aggregate QD {CONCURRENT_ZONE_AGGREGATE_QD} // {n} zones)")

        bw = float(r["total_bandwidth_bps"])
        if bw <= 0:
            return f"{lbl}: non-positive total_bandwidth_bps"
        if float(r["lifetime_seconds"]) <= 0:
            return f"{lbl}: non-positive lifetime_seconds"

        by_workload_topology_bw.setdefault(key, {})[n] = bw

    return _check_concurrency_scaling(by_workload_topology_bw)


def _demonstrate_sequential_data_fails_concurrency_check(results_csv_rows) -> str | None:
    """Negative control: feeds the OLD single-flow sequential-traversal
    mechanism's own results.csv (reshaped into the same {(workload,
    topology): {n_zones: bandwidth}} structure _check_concurrency_scaling
    expects, with a placeholder topology label) through the identical
    concurrency-scaling check used for the real diagnostic. Returns None
    (i.e. reports no problem) ONLY IF the check incorrectly PASSES this
    data -- which would mean the check has no discriminating power at
    all. A working check must reject this data, so the normal call
    convention is inverted here on purpose; see its one call site in
    run_self_tests()-equivalent usage for how it's actually asserted."""
    by_workload_topology = {}
    for r in results_csv_rows:
        if r["workload"] not in ("write_4k", "read_4k"):
            continue
        key = (r["workload"], "sequential-traversal-old-mechanism")
        by_workload_topology.setdefault(key, {})[int(r["n_zones"])] = float(r["bandwidth_bps"])
    return _check_concurrency_scaling(by_workload_topology)


# One semantic checker per core example: establishes that the intended
# experiment actually occurred (non-vacuous request completion, the
# specific physical/GC/placement activity each example's own README claims
# to measure), not merely that run_experiment.sh exited 0. A script can
# exit 0 while writing empty or garbage fields if its own internal checks
# have a gap; this is an independent second layer that reads the actual
# results.csv content, per example. See docs/BUILD_AND_TESTING.md for the
# full rationale and docs/EXAMPLE_VERIFICATION.md for what each check does
# and does not establish.
def _check_14_zlfs_fig1_smoke(rows):
    """Example 14's run_experiment.sh DEFAULT invocation (the one
    run_example() below actually uses, with no mode argument) is 'smoke'
    mode: a deliberately small, fast 6-row matrix (2 workloads x 3 zone
    counts -- see that script's own WORKLOADS/ZONE_COUNTS smoke arrays),
    written to _regenerated/results_smoke.csv. This is a COMPLETELY
    SEPARATE dataset from the 45-row 'full' matrix _check_14_zlfs_fig1
    checks (5 workloads x 9 zone counts, _regenerated/results_full.csv,
    produced only by the explicit 'full' mode argument used by the
    reference-reproduction tooling, never by this smoke path). An
    independent reviewer confirmed these two were previously conflated:
    this example's registered checker read the committed 45-row
    results.csv -- an untouched stale copy -- even when only a 6-row smoke
    run had actually just happened, so a no-op run_experiment.sh (or one
    that only ever runs smoke mode) still reported PASS against the real
    45-row reference data it never produced."""
    if (e := _need(rows, 6)): return e
    for r in rows:
        lbl = r["run_id"]
        n_zones, n_obs = int(r["n_zones"]), int(r["n_zones_observed"])
        if n_obs <= 0 or n_obs > n_zones:
            return f"{lbl}: n_zones_observed={n_obs} out of range for n_zones={n_zones}"
        if float(r["lifetime_seconds"]) <= 0: return f"{lbl}: non-positive lifetime_seconds"
        if r["mode"] == "write" and int(r["issued_userio_program_tr"]) <= 0:
            return f"{lbl}: zero physical program transactions for a WRITE run"
        if r["mode"] == "read" and int(r["issued_userio_read_tr"]) <= 0:
            return f"{lbl}: zero physical read transactions for a READ run"
    return None


# One semantic checker per core example, read from dst/_regenerated/<name>
# (NEVER dst/<name> at the top level -- that path is only ever the
# committed reference, copied verbatim by shutil.copytree and never
# written to by any producer script; see docs/EXAMPLE_VERIFICATION.md).
# This establishes that the intended experiment actually occurred
# (non-vacuous request completion, the specific physical/GC/placement
# activity each example's own README claims to measure), not merely that
# run_experiment.sh exited 0. A script can exit 0 while writing empty or
# garbage fields if its own internal checks have a gap; this is an
# independent second layer that reads the actual freshly-produced CSV
# content, per example. See docs/BUILD_AND_TESTING.md for the full
# rationale and docs/EXAMPLE_VERIFICATION.md for what each check does and
# does not establish.
#
# This is the registry run_example()'s DEFAULT invocation uses -- for
# every example except 14-zlfs-fig1, that default invocation and the
# "full" reference-reproduction invocation produce the identical dataset
# (results.csv), so one registry serves both. 14-zlfs-fig1 is the sole
# exception (see EXAMPLE_FULL_SEMANTIC_CHECKS below and
# _check_14_zlfs_fig1_smoke's own docstring for why).
EXAMPLE_SEMANTIC_CHECKS = {
    "01-basic-nvme": ("results.csv", _check_01_basic_nvme),
    "02-nand-technologies": ("results.csv", _check_02_nand_technologies),
    "03-one-shot-programming": ("results.csv", _check_03_one_shot_programming),
    "04-pslc": ("results.csv", _check_04_pslc),
    "05-fdp": ("results.csv", _check_05_fdp),
    "06-zns": ("results.csv", _check_06_zns),
    "07-onfi": ("results.csv", _check_07_onfi),
    "08-splitftl-jbof": ("results.csv", _check_08_splitftl_jbof),
    "11-warp-fig5": ("results.csv", _check_11_warp_fig5),
    "12-pslc-conventional": ("results.csv", _check_12_pslc_conventional),
    "13-warp-fig4": ("results.csv", _check_13_warp_fig4),
    "14-zlfs-fig1": ("results_smoke.csv", _check_14_zlfs_fig1_smoke),
}

# Used only by the FULL reference-reproduction tooling
# (verify_example_reference.py / update_example_reference.py), which
# invoke run_experiment.sh with the "full" mode argument, not the default
# smoke invocation run_example() uses. Identical to EXAMPLE_SEMANTIC_CHECKS
# for every example except 14-zlfs-fig1, whose 45-row full matrix is a
# materially different (and much slower -- see run_experiment.sh's own
# header comment) dataset from its 6-row smoke matrix.
EXAMPLE_FULL_SEMANTIC_CHECKS = {
    **EXAMPLE_SEMANTIC_CHECKS,
    "14-zlfs-fig1": ("results_full.csv", _check_14_zlfs_fig1),
}


def verify_example_semantics(example_dir: str, dst: Path, registry: dict | None = None) -> str | None:
    """Returns None if the example's own freshly-produced
    dst/_regenerated/<name> (written by the producer script that was just
    invoked against `dst`, in THIS same function call's own caller -- never
    the committed dst/<name> that shutil.copytree already placed there
    before that producer ran) passes its semantic checks, or a
    human-readable reason it did not. Absent from the registry means no
    semantic checker is defined yet for that example (never silently
    skipped without saying so in the detail string)."""
    registry = EXAMPLE_SEMANTIC_CHECKS if registry is None else registry
    entry = registry.get(example_dir)
    if entry is None:
        return f"no semantic checker registered for {example_dir}"
    csv_name, check_fn = entry
    csv_path = dst / "_regenerated" / csv_name
    if not csv_path.is_file():
        return f"_regenerated/{csv_name} was not produced"
    try:
        rows = _read_results_csv(csv_path)
    except Exception as e:
        return f"_regenerated/{csv_name} could not be parsed: {e}"
    try:
        return check_fn(rows)
    except (KeyError, ValueError) as e:
        return f"_regenerated/{csv_name} is missing an expected field or has a malformed value: {e}"


def run_example_14_concurrency(binary: Path, timeout=300, examples_root: Path | None = None) -> SuiteResult:
    """Separate from the main examples/14-zlfs-fig1 suite above: runs
    diagnose_true_concurrency.py (NOT run_experiment.sh) in its own
    scratch copy and checks the resulting
    _regenerated/concurrent_zone_diagnostic.csv for the actual
    concurrency-scaling signature (see _check_14_concurrent_zone_diagnostic),
    not merely positive NAND activity or a configured zone count. This is
    the check that would catch a regression back to the old single-flow
    sequential-traversal mechanism being mistaken for genuine concurrent
    zone access.

    `examples_root` defaults to REPO/"examples"; overridable so a
    disposable fixture directory can exercise this exact function as a
    negative control (see run_self_tests)."""
    r = SuiteResult("examples/14-zlfs-fig1 (concurrent-zone access)", "core")
    example_dir = "14-zlfs-fig1"
    src = (examples_root or REPO / "examples") / example_dir
    if not src.is_dir():
        r.status, r.detail = "BLOCKED", "missing example directory"
        return r
    with tempfile.TemporaryDirectory(prefix="mqsim-pub-14-conc-") as tmp:
        dst = Path(tmp) / example_dir
        shutil.copytree(src, dst)
        # Defense in depth: a locally-present, gitignored _regenerated/
        # leftover from a prior manual run must never be copied in and
        # mistaken for THIS invocation's own fresh output.
        shutil.rmtree(dst / "_regenerated", ignore_errors=True)
        rc, out, dt = run_subprocess(["python3", "diagnose_true_concurrency.py", str(binary)],
                                      cwd=dst, timeout=timeout,
                                      label=f"examples/{example_dir} (concurrency)")
        r.seconds = dt
        if rc == "TIMEOUT":
            r.status, r.detail = "BLOCKED", "timed out"
        elif rc != 0:
            r.status, r.detail = "FAIL", (out.strip().splitlines()[-1] if out.strip() else f"rc={rc}")
        else:
            diag_csv = dst / "_regenerated" / "concurrent_zone_diagnostic.csv"
            if not diag_csv.is_file():
                r.status, r.detail = "FAIL", "_regenerated/concurrent_zone_diagnostic.csv was not produced"
            else:
                rows = _read_results_csv(diag_csv)
                failure = _check_14_concurrent_zone_diagnostic(rows)
                if failure is None:
                    r.status = "PASS"
                else:
                    r.status, r.detail = "FAIL", f"concurrency check failed: {failure}"
    return r


def run_example(example_dir: str, binary: Path, timeout=900, examples_root: Path | None = None) -> SuiteResult:
    """`examples_root` defaults to REPO/"examples"; overridable so a
    disposable fixture directory can exercise this exact function as a
    negative control (see run_self_tests)."""
    r = SuiteResult(f"examples/{example_dir}", "core")
    src = (examples_root or REPO / "examples") / example_dir
    if not src.is_dir():
        r.status, r.detail = "BLOCKED", "missing example directory"
        return r
    with tempfile.TemporaryDirectory(prefix=f"mqsim-pub-{example_dir}-") as tmp:
        dst = Path(tmp) / example_dir
        shutil.copytree(src, dst)
        shutil.rmtree(dst / "_regenerated", ignore_errors=True)
        rc, out, dt = run_subprocess(["bash", "run_experiment.sh", str(binary)],
                                      cwd=dst, timeout=timeout,
                                      label=f"examples/{example_dir}")
        r.seconds = dt
        if rc == "TIMEOUT":
            r.status, r.detail = "BLOCKED", "timed out"
        elif rc != 0:
            r.status, r.detail = "FAIL", (out.strip().splitlines()[-1] if out.strip() else f"rc={rc}")
        else:
            # Process termination with rc==0 is necessary but not
            # sufficient -- confirm the experiment actually happened by
            # checking the results it just wrote, not just that nothing
            # crashed.
            semantic_failure = verify_example_semantics(example_dir, dst)
            if semantic_failure is None:
                r.status = "PASS"
            else:
                r.status, r.detail = "FAIL", f"semantic check failed: {semantic_failure}"
    return r


def _check_10_moe_smoke(rows):
    """Experimental-tier semantic smoke check (not a core-qualification
    gate): confirms the MoE expert-cache sweep actually exercised the
    cache mechanism it claims to, not merely that results.csv is
    non-empty."""
    if (e := _need(rows, 5)): return e
    for r in rows:
        lbl = f"cap={r['gpu_cache_experts']}"
        steps, demands = int(r["steps_executed"]), int(r["expert_demands"])
        if steps <= 0: return f"{lbl}: non-positive steps_executed"
        if demands <= 0: return f"{lbl}: non-positive expert_demands"
        gpu_hits, ssd_loads = int(r["gpu_hits"]), int(r["ssd_loads"])
        # host_hits is legitimately always 0 in this workload (no host-side
        # cache tier modeled) -- not checked for positivity.
        if gpu_hits + ssd_loads != demands:
            return f"{lbl}: gpu_hits({gpu_hits}) + ssd_loads({ssd_loads}) != expert_demands({demands})"
        hit_ratio = float(r["hit_ratio"])
        expected_ratio = gpu_hits / demands
        if abs(hit_ratio - expected_ratio) > 1e-9:
            return f"{lbl}: hit_ratio={hit_ratio} does not match gpu_hits/expert_demands={expected_ratio}"
        if not (0.0 <= hit_ratio <= 1.0):
            return f"{lbl}: hit_ratio={hit_ratio} out of [0, 1]"
        mean_fetch, max_fetch = float(r["mean_fetch_ns"]), float(r["max_fetch_ns"])
        if mean_fetch <= 0: return f"{lbl}: non-positive mean_fetch_ns"
        if max_fetch < mean_fetch: return f"{lbl}: max_fetch_ns ({max_fetch}) < mean_fetch_ns ({mean_fetch})"
        if float(r["mean_step_ns"]) <= 0: return f"{lbl}: non-positive mean_step_ns"
    return None


def _check_09_kv_cache_smoke(xml_text: str):
    """Experimental-tier semantic smoke check for the single-command
    quick-start run (Limit=5): reads MQSim's own raw result document
    directly (this smoke path runs MQSim without run_experiment.sh, so
    there is no results.csv here -- see run_example_smoke)."""
    import re as _re

    def field(name):
        m = _re.search(rf"<{name}>([^<]*)</{name}>", xml_text)
        return m.group(1) if m else None

    block_refs, write_count = field("Block_Refs"), field("Write_Request_Count")
    cw_applied, cw_stale = field("CompleteWrite_Applied"), field("CompleteWrite_Stale")
    ops_gen, ops_sub, trim, ops_pending = (field("Ops_Generated"), field("Ops_Submitted"),
                                           field("Trim_Requested"), field("Ops_Pending_At_End"))
    for name, val in [("Block_Refs", block_refs), ("Write_Request_Count", write_count),
                      ("CompleteWrite_Applied", cw_applied), ("CompleteWrite_Stale", cw_stale),
                      ("Ops_Generated", ops_gen), ("Ops_Submitted", ops_sub),
                      ("Trim_Requested", trim), ("Ops_Pending_At_End", ops_pending)]:
        if val is None:
            return f"missing {name} in result document"
    if int(block_refs) <= 0:
        return "Block_Refs=0 -- the KV cache was never referenced"
    if int(ops_pending) != 0:
        return f"Ops_Pending_At_End={ops_pending} (expected 0 -- work left outstanding at run end)"
    if int(ops_sub) + int(trim) + int(ops_pending) != int(ops_gen):
        return (f"accounting identity failed: Ops_Generated({ops_gen}) != "
                f"Ops_Submitted({ops_sub})+Trim_Requested({trim})+Ops_Pending_At_End({ops_pending})")
    if int(cw_applied) + int(cw_stale) != int(write_count):
        return f"CompleteWrite_Applied({cw_applied})+CompleteWrite_Stale({cw_stale}) != Write_Request_Count({write_count})"
    return None


def run_example_smoke(example_dir: str, binary: Path, timeout=180, examples_root: Path | None = None) -> SuiteResult:
    """Lightweight smoke check for an experimental example: the documented
    command executes and produces an output; no baseline comparison, no
    full sweep (per this task's explicit 'do not expand their qualification').

    `examples_root` defaults to REPO/"examples"; overridable so a
    disposable fixture directory can exercise this exact function as a
    negative control (see run_self_tests)."""
    r = SuiteResult(f"examples/{example_dir} (smoke)", "experimental")
    src = (examples_root or REPO / "examples") / example_dir
    if not src.is_dir():
        r.status, r.detail = "BLOCKED", "missing example directory"
        return r
    with tempfile.TemporaryDirectory(prefix=f"mqsim-pub-smoke-") as tmp:
        mirror = Path(tmp) / "examples" / example_dir
        mirror.parent.mkdir(parents=True, exist_ok=True)
        shutil.copytree(src, mirror)
        # Defense in depth: a locally-present, gitignored _regenerated/
        # leftover from a prior manual run must never be copied in and
        # mistaken for THIS invocation's own fresh output.
        shutil.rmtree(mirror / "_regenerated", ignore_errors=True)
        if example_dir == "09-kv-cache":
            dep_src = REPO / "tests" / "kvgen" / "traces" / "conversation_trace.jsonl"
            dep_dst = Path(tmp) / "tests" / "kvgen" / "traces"
            dep_dst.mkdir(parents=True, exist_ok=True)
            if dep_src.exists():
                shutil.copy(dep_src, dep_dst / dep_src.name)
            rc, out, dt = run_subprocess(
                [str(binary), "-i", "ssdconfig.xml", "-w", "workload.xml"],
                cwd=mirror, timeout=timeout, label=f"examples/{example_dir} (smoke)")
        else:
            dep_src = REPO / "tests" / "kvgen" / "measured" / "routing" / "gate-capture.routing.jsonl"
            dep_dst = Path(tmp) / "tests" / "kvgen" / "measured" / "routing"
            dep_dst.mkdir(parents=True, exist_ok=True)
            if dep_src.exists():
                shutil.copy(dep_src, dep_dst / dep_src.name)
            rc, out, dt = run_subprocess(["bash", "run_experiment.sh", str(binary)],
                                          cwd=mirror, timeout=timeout,
                                          label=f"examples/{example_dir} (smoke)")
        r.seconds = dt
        if rc == "TIMEOUT":
            r.status, r.detail = "BLOCKED", "timed out"
        elif rc != 0:
            r.status, r.detail = "FAIL", (out.strip().splitlines()[-1] if out.strip() else f"rc={rc}")
        else:
            # Successful process termination alone is not sufficient here
            # either -- same two-layer principle as the core examples
            # (see verify_example_semantics), kept explicitly in the
            # "experimental" classification rather than promoted to core.
            if example_dir == "09-kv-cache":
                xml_path = mirror / "workload_scenario_1.xml"
                if not xml_path.is_file():
                    r.status, r.detail = "FAIL", "workload_scenario_1.xml was not produced"
                else:
                    failure = _check_09_kv_cache_smoke(xml_path.read_text())
                    r.status, r.detail = ("PASS", "") if failure is None else ("FAIL", f"semantic check failed: {failure}")
            else:
                csv_path = mirror / "_regenerated" / "results.csv"
                if not csv_path.is_file():
                    r.status, r.detail = "FAIL", "_regenerated/results.csv was not produced"
                else:
                    try:
                        rows = _read_results_csv(csv_path)
                        failure = _check_10_moe_smoke(rows)
                    except (KeyError, ValueError) as e:
                        failure = f"_regenerated/results.csv is missing an expected field or has a malformed value: {e}"
                    r.status, r.detail = ("PASS", "") if failure is None else ("FAIL", f"semantic check failed: {failure}")
    return r


def run_self_tests() -> bool:
    """Negative controls -- no simulator invocation, run with `--self-test`.
    Each case is a deliberately broken input (either synthetic data fed
    directly to a checker function, or a no-op producer script run through
    the real orchestration functions) that MUST be rejected. A case that
    is NOT rejected is itself a self-test failure, printed as such.

    These exercise exactly the stale-copy-false-pass bug class an
    independent reviewer found: run_example(), run_example_14_concurrency(),
    and run_example_smoke() all previously returned PASS against a no-op
    producer script, because each read a path that shutil.copytree had
    already populated with the COMMITTED reference data, never touched by
    the (non-functioning) producer. Since the architectural fix (every
    producer writes to _regenerated/, never to the top-level committed
    path), a no-op producer never populates _regenerated/ at all, so these
    functions now correctly report FAIL -- asserted here directly, not
    merely argued in prose."""
    all_ok = True

    # 1. _check_concurrency_scaling must reject the OLD single-flow
    #    sequential-traversal mechanism's own (flat, non-scaling)
    #    bandwidth data -- previously defined but never actually invoked
    #    anywhere, i.e. untested despite its own docstring's claim.
    sequential_like_rows = []
    for wname in ("write_4k", "read_4k"):
        base_bw = 1.0e9
        for n in (1, 4, 8, 16, 32):
            # A strictly sequential, one-zone-at-a-time mechanism's
            # aggregate bandwidth stays roughly flat as n grows (a ~1.02x
            # wobble, not the >=5x scaling genuine concurrency produces).
            sequential_like_rows.append({"workload": wname, "n_zones": str(n),
                                          "bandwidth_bps": str(base_bw * (1.0 + 0.02 * (n / 32)))})
    failure = _demonstrate_sequential_data_fails_concurrency_check(sequential_like_rows)
    ok = failure is not None
    print(f"  [{'PASS' if ok else 'FAIL'}] _check_concurrency_scaling rejects flat/non-scaling (old-mechanism-like) bandwidth data" +
          ("" if ok else " -- it incorrectly reported no problem"))
    all_ok = all_ok and ok

    # 2. _check_14_concurrent_zone_diagnostic must reject an incomplete
    #    matrix -- a reviewer demonstrated that deleting all but 3 rows
    #    (including the entire topology=b sweep) still passed.
    complete_rows = []
    for workload, topology, zone_counts in (("write_4k", "a", (1, 4, 8, 16, 32)),
                                             ("read_4k", "a", (1, 4, 8, 16, 32)),
                                             ("write_4k", "b", (16, 32))):
        for n in zone_counts:
            complete_rows.append({"workload": workload, "topology": topology, "n_zones": str(n),
                                   "per_flow_queue_depth": str(32 // n),
                                   "total_requests_completed": str(n * 1024),
                                   "total_bandwidth_bps": str(1.0e9 * n), "lifetime_seconds": "1.0"})
    ok = _check_14_concurrent_zone_diagnostic(complete_rows) is None
    print(f"  [{'PASS' if ok else 'FAIL'}] a genuinely complete 12-row concurrent-zone matrix is accepted" +
          ("" if ok else f" -- incorrectly rejected: {_check_14_concurrent_zone_diagnostic(complete_rows)}"))
    all_ok = all_ok and ok

    # Reproduces the reviewer's exact finding: keep only 3 of the 12
    # required rows (the full topology=b sweep, among others, is entirely
    # missing) -- this previously still passed.
    truncated_rows = complete_rows[:3]
    failure = _check_14_concurrent_zone_diagnostic(truncated_rows)
    ok = failure is not None
    print(f"  [{'PASS' if ok else 'FAIL'}] an incomplete concurrent-zone matrix (3 of 12 required rows present) is rejected" +
          ("" if ok else " -- it incorrectly reported no problem"))
    all_ok = all_ok and ok

    bad_count_rows = [dict(r) for r in complete_rows]
    bad_count_rows[0]["total_requests_completed"] = str(int(bad_count_rows[0]["total_requests_completed"]) + 1)
    failure = _check_14_concurrent_zone_diagnostic(bad_count_rows)
    ok = failure is not None
    print(f"  [{'PASS' if ok else 'FAIL'}] a wrong total_requests_completed (off by one) is rejected" +
          ("" if ok else " -- it incorrectly reported no problem"))
    all_ok = all_ok and ok

    # 3. Integration-level negative controls: the real public entry points
    #    (run_example, run_example_14_concurrency, run_example_smoke),
    #    against a disposable fixture directory with a no-op producer
    #    script that never writes to _regenerated/ at all.
    trivial_check = lambda rows: None if len(rows) == 2 else f"expected 2 rows, got {len(rows)}"

    with tempfile.TemporaryDirectory(prefix="mqsim-selftest-examples-") as root:
        root = Path(root)
        fixture = root / "00-selftest-fixture"
        fixture.mkdir()
        (fixture / "results.csv").write_text("a,b\n1,2\n3,4\n")
        (fixture / "run_experiment.sh").write_text("#!/usr/bin/env bash\nexit 0\n")
        (fixture / "run_experiment.sh").chmod(0o755)
        EXAMPLE_SEMANTIC_CHECKS["00-selftest-fixture"] = ("results.csv", trivial_check)
        try:
            result = run_example("00-selftest-fixture", Path("/usr/bin/true"), timeout=30, examples_root=root)
        finally:
            del EXAMPLE_SEMANTIC_CHECKS["00-selftest-fixture"]
        ok = result.status == "FAIL"
        print(f"  [{'PASS' if ok else 'FAIL'}] run_example(): a no-op run_experiment.sh (never writes _regenerated/) is caught, "
              "not masked by the stale committed-copy results.csv" +
              ("" if ok else f" -- got status={result.status} detail={result.detail!r}"))
        all_ok = all_ok and ok

    with tempfile.TemporaryDirectory(prefix="mqsim-selftest-14conc-") as root:
        root = Path(root)
        fixture = root / "14-zlfs-fig1"
        fixture.mkdir()
        # A stale, previously-committed-looking concurrent_zone_diagnostic.csv
        # sitting at the OLD (pre-_regenerated/) top-level path -- must not
        # be mistaken for this invocation's own fresh output.
        (fixture / "concurrent_zone_diagnostic.csv").write_text("workload,topology,n_zones\nwrite_4k,a,1\n")
        (fixture / "diagnose_true_concurrency.py").write_text("#!/usr/bin/env python3\nimport sys\nsys.exit(0)\n")
        (fixture / "diagnose_true_concurrency.py").chmod(0o755)
        result = run_example_14_concurrency(Path("/usr/bin/true"), timeout=30, examples_root=root)
        ok = result.status == "FAIL"
        print(f"  [{'PASS' if ok else 'FAIL'}] run_example_14_concurrency(): a no-op diagnose_true_concurrency.py is caught, "
              "not masked by a stale top-level concurrent_zone_diagnostic.csv" +
              ("" if ok else f" -- got status={result.status} detail={result.detail!r}"))
        all_ok = all_ok and ok

    with tempfile.TemporaryDirectory(prefix="mqsim-selftest-smoke-") as root:
        root = Path(root)
        fixture = root / "10-moe"
        fixture.mkdir()
        (fixture / "results.csv").write_text(
            "gpu_cache_experts,steps_executed,expert_demands,gpu_hits,ssd_loads,host_hits,hit_ratio,mean_fetch_ns,max_fetch_ns,mean_step_ns\n"
            + "1,10,10,10,0,0,1.0,1.0,1.0,1.0\n" * 5)
        (fixture / "run_experiment.sh").write_text("#!/usr/bin/env bash\nexit 0\n")
        (fixture / "run_experiment.sh").chmod(0o755)
        result = run_example_smoke("10-moe", Path("/usr/bin/true"), timeout=30, examples_root=root)
        ok = result.status == "FAIL"
        print(f"  [{'PASS' if ok else 'FAIL'}] run_example_smoke(): a no-op run_experiment.sh (never writes _regenerated/) is caught, "
              "not masked by the stale committed-copy results.csv" +
              ("" if ok else f" -- got status={result.status} detail={result.detail!r}"))
        all_ok = all_ok and ok

    return all_ok


def print_header(binary: Path):
    print("=" * 78)
    print(f"MQSim public test orchestrator  (tests/build/run_tests.py)")
    print(f"  binary       : {binary}")
    print(f"  binary sha256: {sha256(binary) if binary.exists() else 'MISSING'}")
    print(f"  repo root    : {REPO}")
    try:
        head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                               capture_output=True, text=True).stdout.strip()
        print(f"  HEAD         : {head}")
    except Exception:
        pass
    print(f"  run logs     : {RUN_LOG_DIR}")
    print("=" * 78)


def summarize(results: list) -> int:
    counts = {"PASS": 0, "FAIL": 0, "SKIP": 0, "BLOCKED": 0, "NOT_EXECUTED": 0}
    for r in results:
        counts[r.status] = counts.get(r.status, 0) + 1
        mark = {"PASS": "PASS", "FAIL": "FAIL", "BLOCKED": "BLKD", "SKIP": "SKIP"}.get(r.status, r.status)
        line = f"  [{mark:4s}] {r.classification:12s} {r.name:55s} {r.seconds:6.1f}s"
        if r.detail:
            line += f"  -- {r.detail}"
        print(line)
    print("-" * 78)
    print(f"  totals: " + " ".join(f"{k}={v}" for k, v in counts.items() if v))
    # Every category this dispatcher builds contains only the classification(s)
    # that category is documented to run (see build_category): "core"/"unit"/
    # "nvme"/"zns"/"digest"/"storage"/"examples" are pure-core by construction,
    # so filtering by classification here vs. not makes no difference for
    # them. "experimental" and "all" deliberately mix in experimental results,
    # and per this task's explicit instruction ("make test-all must propagate
    # genuine failures... make test-all may return a failing status because of
    # these experimental issues") those must count toward the exit status too
    # -- a known experimental failure is still a genuine failure, just an
    # already-documented one, and `make test` (core-only; never runs these
    # suites at all) is the target that stays unaffected by it, not this one.
    any_fail = any(r.status in ("FAIL", "BLOCKED", "NOT_EXECUTED") for r in results)
    return 1 if any_fail else 0


def build_category(cat: str, inv: dict, binary: Path) -> list:
    results = []
    if cat in ("unit", "core", "all"):
        results.append(run_unit_suite())
    if cat in ("nvme", "core", "all"):
        results.append(run_script_suite(inv["nvme"], binary, timeout=600))
    if cat in ("zns", "core", "all"):
        results.append(run_script_suite(inv["zns"], binary, timeout=600))
    if cat in ("digest",):
        results.append(run_script_suite(inv["digest"], binary, timeout=300))
    if cat in ("storage", "core", "all"):
        e = inv["storage_core"]
        results += run_script_list_suite(e["dir"], e["scripts"], "core", e["binary_flag"], binary, timeout=900)
    if cat in ("examples", "core_examples", "all"):
        examples = inv["examples_core"]["examples"]
        total = len(examples) + 1
        tally: dict = {}
        for i, ex in enumerate(examples, start=1):
            r = run_example(ex, binary, timeout=900)
            _print_suite_result_now(r, i, total, tally)
            results.append(r)
        r = run_example_14_concurrency(binary)
        _print_suite_result_now(r, total, total, tally)
        results.append(r)
    if cat in ("experimental", "all"):
        e = inv["storage_experimental"]
        results += run_script_list_suite(e["dir"], e["scripts"], "experimental", e["binary_flag"], binary, timeout=300)
        results.append(run_script_suite(inv["kv"], binary, timeout=6000))
        ekv = inv["kv_harness_meta"]
        results += run_script_list_suite(ekv["dir"], ekv["scripts"], "experimental", ekv["binary_flag"], binary, timeout=600)
        results.append(run_script_suite(inv["moe"], binary, timeout=6000))
        emoe = inv["moe_harness_meta"]
        results += run_script_list_suite(emoe["dir"], emoe["scripts"], "experimental", emoe["binary_flag"], binary, timeout=600)
        for ex in inv["examples_experimental"]["examples"]:
            # The default 180s is comfortable for 09-kv-cache's single
            # Limit=5 run (~84s measured) but not for 10-moe's own full
            # 5-capacity sweep (~5 min measured directly) -- discovered by
            # actually exercising this path end to end while adding its
            # semantic check, not assumed.
            smoke_timeout = 600 if ex == "10-moe" else 180
            results.append(run_example_smoke(ex, binary, timeout=smoke_timeout))
    return results


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--category",
                     choices=["unit", "nvme", "zns", "digest", "storage", "examples",
                              "experimental", "core", "all"])
    ap.add_argument("--binary", default=str(REPO / "MQSim"))
    ap.add_argument("--json", default=None, help="also write a machine-readable summary here")
    ap.add_argument("--self-test", action="store_true",
                     help="run lightweight negative controls against the example-orchestration "
                          "functions themselves; no simulator invocation, no --category needed")
    args = ap.parse_args(argv)

    if args.self_test:
        print("Running lightweight negative controls (no simulator invocation)...\n")
        ok = run_self_tests()
        print()
        print("SELF-TEST RESULT:", "PASS" if ok else "FAIL")
        return 0 if ok else 1

    if not args.category:
        ap.error("--category is required unless --self-test is given")

    binary = Path(args.binary).resolve()
    inv = load_inventory()
    print_header(binary)
    if not binary.exists():
        print(f"ERROR: binary not found at {binary}. Build it first (`make`).", file=sys.stderr)
        return 2

    results = build_category(args.category, inv, binary)
    if not results:
        print(f"ERROR: unknown or empty category '{args.category}'", file=sys.stderr)
        return 2

    rc = summarize(results)
    if args.json:
        Path(args.json).write_text(json.dumps({
            "category": args.category, "binary": str(binary),
            "binary_sha256": sha256(binary),
            "results": [r.as_dict() for r in results],
        }, indent=2))
        print(f"  machine-readable summary: {args.json}")
    print("RESULT:", "PASS" if rc == 0 else "FAIL")
    return rc


if __name__ == "__main__":
    sys.exit(main())
