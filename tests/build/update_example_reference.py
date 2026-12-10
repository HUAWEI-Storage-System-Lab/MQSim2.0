#!/usr/bin/env python3
"""Explicit, separate operation for replacing a core example's committed
reference data (results.csv + its own figure(s)). This is the ONLY
sanctioned way those committed files are ever overwritten -- ordinary
`make test-examples` and `make test-examples-reference` never write to
the committed example directory (see docs/EXAMPLE_VERIFICATION.md).

This script defaults to a DRY RUN: it regenerates the data and figure(s)
in a scratch directory, prints a full diff against the currently
committed files, and exits without touching anything under examples/.
Pass --confirm to actually copy the regenerated files over the committed
ones, after the same diff has been printed and all of this example's own
semantic checks have passed against the freshly regenerated data.

USAGE
    python3 tests/build/update_example_reference.py EXAMPLE --binary PATH
        # dry run: shows what would change, changes nothing

    python3 tests/build/update_example_reference.py EXAMPLE --binary PATH --confirm
        # regenerates, verifies, and replaces the committed results.csv
        # and figure(s) for EXAMPLE

Only ever acts on one example per invocation -- there is no "update
everything" flag, so replacing all 12 core examples' reference data is 12
distinct, auditable, individually-logged operations, not one.
"""
from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(Path(__file__).parent))
from run_tests import EXAMPLE_FULL_SEMANTIC_CHECKS, verify_example_semantics, sha256, run_subprocess  # noqa: E402
from verify_example_reference import compare_results_csv_text, _data_lines  # noqa: E402

# Per-example: (csv_name, [(plot_script, [figure_names]), ...], [companion data files, e.g. ruh_attribution.csv])
# Only the PRIMARY run_experiment.sh + plot_results.py path per example --
# Example 13's writemix supplementary study and Example 14's diagnostic
# scripts (diagnose_concurrency.py, diagnose_true_concurrency.py) are
# deliberately out of scope here; see docs/EXAMPLE_VERIFICATION.md.
EXAMPLE_ARTIFACTS = {
    "01-basic-nvme": ("results.csv", [("plot_results.py", ["queue_depth_sweep.png"])], []),
    "02-nand-technologies": ("results.csv", [("plot_results.py", ["latency_by_technology.png"])], []),
    "03-one-shot-programming": ("results.csv", [("plot_results.py", ["one_shot_comparison.png"])], []),
    "04-pslc": ("results.csv", [("plot_results.py", ["pslc_latency_iops.png", "pslc_foldback_aggregates.png"])], []),
    "05-fdp": ("results.csv", [("plot_results.py", ["fdp_comparison.png", "fdp_ruh_attribution.png"])], []),
    "06-zns": ("results.csv", [("plot_results.py", ["zns_vs_conventional.png"])], []),
    "07-onfi": ("results.csv", [("plot_results.py", ["onfi_comparison.png"])], []),
    "08-splitftl-jbof": ("results.csv", [("plot_results.py", ["backend_scaling.png"])], []),
    "11-warp-fig5": ("results.csv", [("plot_results.py", ["quick_demo.png"])], ["ruh_attribution.csv"]),
    "12-pslc-conventional": ("results.csv", [("plot_results.py", ["pslc_writebreakdown_overhead.png"])], []),
    "13-warp-fig4": ("results.csv", [("plot_results.py", ["waf_vs_capacity_proportion.png"])], ["ruh_attribution.csv"]),
    "14-zlfs-fig1": ("results.csv", [("plot_results.py", ["throughput_vs_zone_count.png"])], []),
}


# Example 14's own run_experiment.sh deliberately never writes to the
# committed results.csv directly -- it requires an explicit "full" mode
# argument and writes _regenerated/results_full.csv instead (see
# verify_example_reference.py's own identical override and comment for
# why this matters: without it, a generic one-arg invocation silently
# runs Example 14's cheap default "smoke" mode and never touches
# results.csv or results_full.csv at all).
RUN_EXPERIMENT_EXTRA_ARGS = {"14-zlfs-fig1": ["full"]}
RUN_EXPERIMENT_OUTPUT_OVERRIDE = {"14-zlfs-fig1": "results_full.csv"}


def regenerate(example_dir: str, binary: Path, timeout: int = 900) -> Path:
    """Runs run_experiment.sh and every plot script in a fresh scratch
    copy; returns the scratch directory (caller owns cleanup). The
    regenerated CSV is left at BOTH its own produced path under
    _regenerated/ (read by verify_example_semantics, which only ever
    looks under _regenerated/) and copied to the scratch copy's top-level
    csv_name (read by plot scripts and by main()'s own diff/replace
    logic, both of which expect the example's ordinary, committed-style
    filename) -- the top-level copy lives only in this disposable scratch
    directory, never in the real examples/ tree, so this does not
    reintroduce the stale-committed-copy problem _regenerated/ exists to
    prevent."""
    src = REPO / "examples" / example_dir
    tmp = Path(tempfile.mkdtemp(prefix=f"mqsim-update-{example_dir}-"))
    dst = tmp / example_dir
    shutil.copytree(src, dst)
    # Defense in depth: a locally-present, gitignored _regenerated/
    # leftover from a prior manual run must never be copied in and
    # mistaken for THIS invocation's own fresh output.
    shutil.rmtree(dst / "_regenerated", ignore_errors=True)
    csv_name, plot_scripts, companions = EXAMPLE_ARTIFACTS[example_dir]
    produced_name = RUN_EXPERIMENT_OUTPUT_OVERRIDE.get(example_dir, csv_name)
    extra_args = RUN_EXPERIMENT_EXTRA_ARGS.get(example_dir, [])
    rc, out, _ = run_subprocess(["bash", "run_experiment.sh", str(binary), *extra_args], cwd=dst, timeout=timeout)
    if rc != 0:
        shutil.rmtree(tmp, ignore_errors=True)
        sys.exit(f"FATAL: run_experiment.sh failed (rc={rc}) for {example_dir}:\n{out}")
    produced = dst / "_regenerated" / produced_name
    if not produced.is_file():
        shutil.rmtree(tmp, ignore_errors=True)
        sys.exit(f"FATAL: _regenerated/{produced_name} was not produced for {example_dir}")
    # Copied (not moved) so the original, freshly-produced file(s) under
    # _regenerated/ remain available for verify_example_semantics' own
    # registry lookup below, unmodified. Companions (e.g. ruh_attribution.csv)
    # are produced into _regenerated/ by the same run_experiment.sh
    # invocation -- copied up to dst's top level too, since plot scripts
    # and this script's own companion-replacement step below both expect
    # them at the example's ordinary, top-level filename.
    shutil.copy(produced, dst / csv_name)
    for c in companions:
        regen_c = dst / "_regenerated" / c
        if not regen_c.is_file():
            shutil.rmtree(tmp, ignore_errors=True)
            sys.exit(f"FATAL: _regenerated/{c} was not produced for {example_dir}")
        shutil.copy(regen_c, dst / c)
    for script, figs in plot_scripts:
        # Every plot script now defaults to writing its figure(s) to its
        # OWN _regenerated/ subdirectory (see docs/EXAMPLE_VERIFICATION.md
        # -- "Protect committed figures from ordinary plotting"), so it is
        # invoked here with EXPLICIT csv_path and out_dir arguments: the
        # scratch copy's own top-level csv_name (produced above) and dst
        # itself (still just this disposable scratch copy, never the real
        # committed src) -- reproducing the pre-existing contract this
        # script's own main()/--confirm step expects (the figure lands at
        # dst/<figure>.png, copied to src/<figure>.png only if --confirm
        # is given).
        #
        # Stale-copy guard: shutil.copytree already copied the COMMITTED
        # figure(s) into dst's top level. Deleted here, immediately before
        # invoking the producer, so a no-op or broken plot script cannot
        # leave that untouched copy behind and have it mistaken for
        # freshly-produced output -- the check just below requires the
        # file to exist again afterward.
        for fig in figs:
            stale = dst / fig
            if stale.is_file():
                stale.unlink()
        rc2, out2, _ = run_subprocess(["python3", script, str(dst / csv_name), str(dst)], cwd=dst, timeout=120)
        if rc2 != 0:
            shutil.rmtree(tmp, ignore_errors=True)
            sys.exit(f"FATAL: {script} failed (rc={rc2}) for {example_dir}:\n{out2}")
        for fig in figs:
            if not (dst / fig).is_file():
                shutil.rmtree(tmp, ignore_errors=True)
                sys.exit(f"FATAL: {script} did not produce {fig} for {example_dir} "
                         f"(deleted before the run specifically to catch a no-op or broken producer)")
    return dst


def run_self_tests() -> bool:
    """Lightweight controls -- no simulator invocation, run with
    --self-test. Each case either must hold (a positive control) or must
    be rejected (a negative control); a case that doesn't behave as
    expected is itself a self-test failure, printed as such."""
    import hashlib
    global REPO

    def sha(p):
        return hashlib.sha256(p.read_bytes()).hexdigest() if p.exists() else None

    all_ok = True

    # 1 & 2: default (no-arg) plotting, AND explicit csv_path plotting
    # with no out_dir override, both preserve the committed figure --
    # exercised directly against a real example's own existing committed
    # CSV/figure (no simulator invocation), in a disposable copy.
    example, script, csv_name, fig = "01-basic-nvme", "plot_results.py", "results.csv", "queue_depth_sweep.png"
    src = REPO / "examples" / example
    with tempfile.TemporaryDirectory(prefix="mqsim-selftest-plot-") as tmp:
        dst = Path(tmp) / example
        shutil.copytree(src, dst)
        before = sha(dst / fig)

        rc, out, _ = run_subprocess(["python3", script], cwd=dst, timeout=60)
        regen_fig = dst / "_regenerated" / fig
        ok = rc == 0 and sha(dst / fig) == before and regen_fig.is_file()
        print(f"  [{'PASS' if ok else 'FAIL'}] {example}/{script}: default (no-arg) plotting preserves the committed figure and writes to _regenerated/" +
              ("" if ok else f" -- rc={rc} committed_unchanged={sha(dst / fig) == before} regen_exists={regen_fig.is_file()}"))
        all_ok = all_ok and ok

        rc2, out2, _ = run_subprocess(["python3", script, str(dst / csv_name)], cwd=dst, timeout=60)
        ok2 = rc2 == 0 and sha(dst / fig) == before
        print(f"  [{'PASS' if ok2 else 'FAIL'}] {example}/{script}: explicit csv_path with no out_dir override still preserves the committed figure" +
              ("" if ok2 else f" -- rc={rc2} committed_unchanged={sha(dst / fig) == before}"))
        all_ok = all_ok and ok2

    # 3: Example 14's plot_results.py accepts the corrected
    # fraction_of_time_in_execution_per_chip column without a KeyError --
    # exercised directly against the real, now-corrected committed
    # channel_utilization_diagnostic.csv.
    ex14 = REPO / "examples" / "14-zlfs-fig1"
    with tempfile.TemporaryDirectory(prefix="mqsim-selftest-ex14plot-") as tmp:
        dst = Path(tmp) / "14-zlfs-fig1"
        shutil.copytree(ex14, dst)
        rc, out, _ = run_subprocess(["python3", "plot_results.py"], cwd=dst, timeout=60)
        ok = rc == 0 and "KeyError" not in out
        print(f"  [{'PASS' if ok else 'FAIL'}] 14-zlfs-fig1/plot_results.py accepts the corrected fraction_of_time_in_execution_per_chip column (no KeyError)" +
              ("" if ok else f" -- rc={rc} out={out[-400:]!r}"))
        all_ok = all_ok and ok

    # 4: regenerate()'s own stale-figure guard rejects a no-op plot
    # script (one that never (re)writes the expected figure) -- exercises
    # the real regenerate() function directly, against a disposable
    # fixture example, never a real one.
    orig_repo = REPO
    with tempfile.TemporaryDirectory(prefix="mqsim-selftest-regen-") as tmp:
        tmp = Path(tmp)
        fixture_root = tmp / "examples"
        fixture = fixture_root / "00-selftest-fixture"
        fixture.mkdir(parents=True)
        (fixture / "results.csv").write_text("a,b\n1,2\n")
        (fixture / "fig.png").write_bytes(b"stale-committed-figure-bytes")
        (fixture / "run_experiment.sh").write_text(
            "#!/usr/bin/env bash\nset -e\nmkdir -p _regenerated\n"
            "printf 'a,b\\n1,2\\n' > _regenerated/results.csv\n")
        (fixture / "run_experiment.sh").chmod(0o755)
        (fixture / "plot_results.py").write_text("#!/usr/bin/env python3\n# no-op: never writes fig.png\n")
        EXAMPLE_ARTIFACTS["00-selftest-fixture"] = ("results.csv", [("plot_results.py", ["fig.png"])], [])
        try:
            REPO = tmp
            raised = False
            try:
                regenerate("00-selftest-fixture", Path("/usr/bin/true"), timeout=30)
            except SystemExit:
                raised = True
            ok = raised
            print(f"  [{'PASS' if ok else 'FAIL'}] regenerate(): a no-op plot script (never rewrites fig.png) is rejected, "
                  "not masked by the stale committed-copy figure" + ("" if ok else " -- regenerate() did not raise"))
            all_ok = all_ok and ok
        finally:
            REPO = orig_repo
            del EXAMPLE_ARTIFACTS["00-selftest-fixture"]

    return all_ok


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("example", nargs="?", choices=sorted(EXAMPLE_ARTIFACTS.keys()))
    ap.add_argument("--binary", default=str(REPO / "MQSim"))
    ap.add_argument("--confirm", action="store_true",
                     help="actually replace the committed files (default: dry run, shows the diff only)")
    ap.add_argument("--self-test", action="store_true",
                     help="run lightweight controls against the plotting/regeneration contract itself; "
                          "no simulator invocation, no EXAMPLE needed")
    args = ap.parse_args(argv)

    if args.self_test:
        print("Running lightweight negative controls (no simulator invocation)...\n")
        ok = run_self_tests()
        print()
        print("SELF-TEST RESULT:", "PASS" if ok else "FAIL")
        return 0 if ok else 1

    if not args.example:
        ap.error("EXAMPLE is required unless --self-test is given")

    binary = Path(args.binary).resolve()
    if not binary.exists():
        print(f"ERROR: binary not found at {binary}. Build it first (`make`).", file=sys.stderr)
        return 2

    example = args.example
    csv_name, plot_scripts, companions = EXAMPLE_ARTIFACTS[example]
    src = REPO / "examples" / example
    committed_csv_text = (src / csv_name).read_text()

    print(f"example: {example}")
    print(f"binary:  {binary}")
    print(f"  sha256: {sha256(binary)}")
    print("regenerating in a scratch directory (committed files untouched so far)...")

    dst = regenerate(example, binary)
    try:
        regenerated_csv_text = (dst / csv_name).read_text()
        mismatches = compare_results_csv_text(committed_csv_text, regenerated_csv_text, example_dir=example)

        print()
        if mismatches:
            print(f"DIFF -- {len(mismatches)} difference(s) from the currently committed {csv_name}:")
            for m in mismatches:
                print(f"  - {m}")
        else:
            print(f"No difference from the currently committed {csv_name} (byte-for-byte, modulo the documented binary_sha256 exception).")

        n_rows = len(_data_lines(regenerated_csv_text)) - 1
        print(f"Regenerated {csv_name}: {n_rows} data row(s).")

        # EXAMPLE_FULL_SEMANTIC_CHECKS, not the default registry -- this
        # script always regenerates with the FULL invocation (see
        # RUN_EXPERIMENT_EXTRA_ARGS above), and for 14-zlfs-fig1
        # specifically the default registry expects the much smaller
        # 6-row smoke dataset, which was never produced here.
        semantic_failure = verify_example_semantics(example, dst, registry=EXAMPLE_FULL_SEMANTIC_CHECKS)
        if semantic_failure is not None:
            print(f"\nFATAL: regenerated data failed its own semantic check: {semantic_failure}")
            print("Refusing to replace the committed reference with data that fails its own semantic check.")
            return 1
        print("Semantic check: PASS (the regenerated data exercises the mechanism this example claims).")

        if not args.confirm:
            print("\nDRY RUN -- no committed file was changed. Re-run with --confirm to replace them.")
            return 0

        print("\n--confirm given -- replacing committed files now:")
        shutil.copy(dst / csv_name, src / csv_name)
        print(f"  replaced {src / csv_name}")
        for c in companions:
            if (dst / c).is_file():
                shutil.copy(dst / c, src / c)
                print(f"  replaced {src / c}")
        for script, figs in plot_scripts:
            for fig in figs:
                shutil.copy(dst / fig, src / fig)
                print(f"  replaced {src / fig}")
        print("\nDone. Review the resulting `git diff` before committing.")
        return 0
    finally:
        shutil.rmtree(dst.parent, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
