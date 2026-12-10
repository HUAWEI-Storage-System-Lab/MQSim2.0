#!/usr/bin/env python3
"""Full reference-result reproduction for the 12 core examples
(`make test-examples-reference`). See docs/EXAMPLE_VERIFICATION.md for the
three-layer verification model this completes:

  A. Semantic smoke verification -- tests/build/run_tests.py's own
     `verify_example_semantics` (`make test-examples`): the experiment
     actually happened (non-vacuous completion, the specific physical/GC
     activity each example claims). Does not check numeric agreement
     against any historical value.
  B. Full reference-result reproduction (this script): re-runs each
     example's own run_experiment.sh from a clean scratch copy and
     confirms the resulting results.csv is field-for-field IDENTICAL to
     the committed one, not merely "close."
  C. Comparison against reference numerical values: this script also
     reports exactly which fields it ignored (binary-hash fields) and why,
     so a human reviewing a failure can tell a genuine regression from an
     expected hash difference.

COMPARISON POLICY. Every example in this repository is a deterministic,
fixed-seed simulation (EXPERIMENT_METHODOLOGY.md SS5: "Two runs of the
identical configuration and workload file, with the identical seed,
produce a byte-identical result document -- this has been directly
verified"). Empirically, re-running every one of the 12 core examples
against a freshly rebuilt binary during this round reproduced every row of
every results.csv exactly, with the sole exception of a `binary_sha256`
field (a header comment in 2 examples, a per-row column in a 3rd)
recording the specific binary that produced it -- which legitimately
differs between two different (but behaviorally identical) builds of the
same source. The policy below is therefore EXACT match on every other
field: no percentage tolerance is introduced anywhere, because none has
yet been observed to be needed. If a genuine source of run-to-run
floating-point variation is ever found, this policy should change to name
that field and justify a specific, narrow tolerance for it -- not acquire
a blanket one.

Does not regenerate or overwrite any committed results.csv; a mismatch is
reported, never silently accepted or auto-corrected. Regenerating the
committed reference datasets themselves is explicitly out of scope for
this script (see docs/EXAMPLE_VERIFICATION.md).

USAGE
    python3 tests/build/verify_example_reference.py [--binary PATH] [EXAMPLE ...]

    No EXAMPLE arguments: checks all 12 core examples.
    One or more EXAMPLE arguments (e.g. 06-zns): checks only those.

EXIT STATUS. 0 if every checked example's regenerated results.csv matches
its committed one exactly (modulo the ignored binary-hash fields); nonzero
otherwise, with every mismatch printed, never just the first one.
"""
from __future__ import annotations

import argparse
import csv
import io
import math
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(Path(__file__).parent))
from run_tests import EXAMPLE_FULL_SEMANTIC_CHECKS, sha256, run_subprocess  # noqa: E402

# Fields/lines that legitimately differ between two behaviorally-identical
# builds of the same source and are therefore excluded from the exact-match
# comparison. Everything else must match exactly.
BINARY_HASH_COMMENT_RE = re.compile(r"^#\s*binary_sha256=", re.IGNORECASE)
METADATA_COLUMN_NAMES = {"binary_sha256"}

# Example 14's own measured wall-clock duration of each MQSim invocation
# (elapsed_wallclock_s) is real OS scheduling/contention time on a shared
# machine, not a property of the simulator's deterministic computation --
# EXPERIMENT_METHODOLOGY.md SS5's byte-identical-reproduction guarantee is
# about the simulator's OWN computation (every simulated count, byte, and
# in-simulation timing), not wall-clock measurement overhead. Confirmed
# directly: repeated runs of the identical configuration measured
# different elapsed_wallclock_s values while every OTHER field stayed
# byte-identical. Comparing this ONE field exactly would make the
# reference check non-reproducible for a reason that has nothing to do
# with correctness, so it alone is excluded, for this ONE example only;
# every other field of Example 14 (and every field of every other
# example) keeps exact comparison.
PER_EXAMPLE_EXCLUDED_COLUMNS = {
    "14-zlfs-fig1": {"elapsed_wallclock_s"},
}

# The column(s) that together uniquely identify a row's own configuration,
# per example -- mirrors the `lbl` identity each example's own
# tests/build/run_tests.py semantic checker already uses to label a row in
# its own failure messages. Used to reject a dataset with a duplicated
# configuration (the same configuration's result silently overwriting, or
# masking the absence of, another's).
EXAMPLE_CONFIG_IDENTITY_COLUMNS = {
    "01-basic-nvme": ("queue_depth",),
    "02-nand-technologies": ("technology", "study"),
    "03-one-shot-programming": ("mode",),
    "04-pslc": ("config", "workload"),
    "05-fdp": ("placement",),
    "06-zns": ("config",),
    "07-onfi": ("geometry", "mode", "queue_depth"),
    "08-splitftl-jbof": ("backends", "dpu"),
    "11-warp-fig5": ("condition_label", "M"),
    "12-pslc-conventional": ("write_volume_requests", "seed"),
    "13-warp-fig4": ("capacity_split_seq", "condition", "total_requests", "seed_idx"),
    "14-zlfs-fig1": ("run_id",),
}


def _data_lines(text: str) -> list[str]:
    return [ln for ln in text.splitlines() if ln.strip() and not ln.startswith("#")]


def _parse_csv_rows(text: str) -> tuple[list[str], list[list[str]]]:
    """Strict CSV parse of the data portion (leading '#'-prefixed comment
    lines already excluded): returns (header, data_rows). Every data row
    is validated to have EXACTLY len(header) fields -- a row with too few
    OR TOO MANY fields is a hard error, never silently truncated/padded.

    This replaces an earlier implementation that zipped header and row
    together (`zip(header, row)`): zip silently stops at the SHORTER of
    its two arguments, so a row with MORE fields than the header -- a
    malformed or corrupted write -- was never even inspected for its
    surplus fields and could pass as an exact match. Confirmed directly
    (see run_self_tests' "surplus field" case): a regenerated row with one
    extra trailing field, otherwise identical, previously compared equal
    to the committed row."""
    reader = list(csv.reader(io.StringIO("\n".join(_data_lines(text)))))
    if not reader:
        raise ValueError("no data (not even a header row) -- an empty dataset is not valid evidence")
    header, rows = reader[0], reader[1:]
    if not rows:
        raise ValueError("header present but zero data rows -- an empty dataset is not valid evidence")
    for i, row in enumerate(rows, start=2):
        if len(row) != len(header):
            raise ValueError(f"row {i} has {len(row)} field(s), expected {len(header)} (header={header}, row={row})")
    return header, rows


def _is_nonfinite(value: str) -> bool:
    try:
        f = float(value)
    except ValueError:
        return False
    return math.isnan(f) or math.isinf(f)


def compare_results_csv_text(c_text: str, r_text: str, example_dir: str | None = None) -> list[str]:
    """Returns a list of human-readable mismatch descriptions; empty means
    an exact match (modulo the documented metadata-column exclusions).
    Pure function of the two files' text content -- no file I/O -- so it
    can be exercised directly by lightweight negative controls (see
    --self-test) without running the simulator at all.

    `example_dir` selects this example's own configuration-identity
    columns (for duplicate-identity detection) and any per-example
    excluded column (currently only Example 14's elapsed_wallclock_s);
    omit it (None) to compare with no example-specific knowledge, which
    --self-test's generic fixtures do."""
    mismatches = []
    excluded = set(METADATA_COLUMN_NAMES) | PER_EXAMPLE_EXCLUDED_COLUMNS.get(example_dir, set())
    identity_cols = EXAMPLE_CONFIG_IDENTITY_COLUMNS.get(example_dir)

    c_comments = [ln for ln in c_text.splitlines() if ln.startswith("#") and not BINARY_HASH_COMMENT_RE.match(ln)]
    r_comments = [ln for ln in r_text.splitlines() if ln.startswith("#") and not BINARY_HASH_COMMENT_RE.match(ln)]
    if c_comments != r_comments:
        mismatches.append(f"non-binary-hash comment lines differ: committed={c_comments!r} regenerated={r_comments!r}")

    try:
        c_header, c_rows = _parse_csv_rows(c_text)
    except ValueError as e:
        mismatches.append(f"committed data is malformed: {e}")
        return mismatches
    try:
        r_header, r_rows = _parse_csv_rows(r_text)
    except ValueError as e:
        mismatches.append(f"regenerated data is malformed: {e}")
        return mismatches

    if c_header != r_header:
        mismatches.append(f"header differs: committed={c_header!r} regenerated={r_header!r}")
        return mismatches
    if len(c_rows) != len(r_rows):
        mismatches.append(f"row count differs: committed={len(c_rows)} regenerated={len(r_rows)}")
        return mismatches

    excluded_idx = {i for i, h in enumerate(c_header) if h.strip().lower() in excluded}

    if identity_cols is not None:
        missing = [c for c in identity_cols if c not in c_header]
        if missing:
            mismatches.append(f"configuration identity column(s) {missing} not present in header {c_header}")
            return mismatches
        idx = [c_header.index(c) for c in identity_cols]
        for label, rows in (("committed", c_rows), ("regenerated", r_rows)):
            seen = set()
            for row in rows:
                key = tuple(row[i] for i in idx)
                if key in seen:
                    mismatches.append(f"{label} data has a duplicate configuration identity {dict(zip(identity_cols, key))}")
                seen.add(key)

    for i, (c_row, r_row) in enumerate(zip(c_rows, r_rows), start=2):
        for col_idx, h in enumerate(c_header):
            cv, rv = c_row[col_idx], r_row[col_idx]
            for which, v in (("committed", cv), ("regenerated", rv)):
                if _is_nonfinite(v):
                    mismatches.append(f"row {i} column '{h}' ({which}) is a non-finite numeric value: {v!r}")
            if col_idx in excluded_idx:
                continue
            if cv != rv:
                mismatches.append(f"row {i} column '{h}' differs: committed={cv!r} regenerated={rv!r}")
    return mismatches


# Example 14's own run_experiment.sh deliberately NEVER writes to the
# committed results.csv (it requires an explicit "full" mode argument and
# writes _regenerated/results_full.csv instead -- see that script's own
# header comment and docs/EXAMPLE_VERIFICATION.md). Every other example's
# run_experiment.sh writes _regenerated/results.csv directly with just the
# binary argument. Without this override, the generic invocation below
# silently runs Example 14 in its default "smoke" mode, which never
# produces results_full.csv at all -- this is a correctly reported FAIL
# unless handled explicitly, which this does.
RUN_EXPERIMENT_EXTRA_ARGS = {"14-zlfs-fig1": ["full"]}
RUN_EXPERIMENT_OUTPUT_OVERRIDE = {"14-zlfs-fig1": "results_full.csv"}


def verify_one(example_dir: str, binary: Path, timeout: int = 900) -> tuple[bool, str]:
    csv_name = "results.csv"  # the committed reference filename is always this, for every example
    src = REPO / "examples" / example_dir
    committed = src / csv_name
    if not committed.is_file():
        return False, f"no committed {csv_name} to compare against"
    # Read the committed reference BEFORE doing anything else, from its own
    # repository path -- never from a copy -- so what this function compares
    # against cannot itself be something this run just wrote.
    committed_text = committed.read_text()
    produced_name = RUN_EXPERIMENT_OUTPUT_OVERRIDE.get(example_dir, csv_name)
    extra_args = RUN_EXPERIMENT_EXTRA_ARGS.get(example_dir, [])
    with tempfile.TemporaryDirectory(prefix=f"mqsim-ref-{example_dir}-") as tmp:
        dst = Path(tmp) / example_dir
        shutil.copytree(src, dst)
        # Defense in depth: a locally-present, gitignored _regenerated/
        # leftover from a prior manual run must never be copied in and
        # mistaken for THIS invocation's own fresh output -- every producer
        # now writes exclusively under _regenerated/ (never to the
        # top-level committed path), so this directory should not exist
        # pre-run at all; removing it here guards against the one case
        # where it locally does.
        shutil.rmtree(dst / "_regenerated", ignore_errors=True)
        rc, out, _ = run_subprocess(["bash", "run_experiment.sh", str(binary), *extra_args], cwd=dst, timeout=timeout)
        if rc != 0:
            return False, f"run_experiment.sh failed (rc={rc}): {out.strip().splitlines()[-1] if out.strip() else ''}"
        regenerated = dst / "_regenerated" / produced_name
        if not regenerated.is_file():
            return False, f"_regenerated/{produced_name} was not produced"
        mismatches = compare_results_csv_text(committed_text, regenerated.read_text(), example_dir=example_dir)
        if mismatches:
            return False, "; ".join(mismatches)
        n_rows = len(_data_lines(regenerated.read_text())) - 1
        return True, f"{n_rows} rows matched exactly"


def print_manifest(targets: list):
    """Prints exactly what each target example's reference comparison will
    run against, before running anything -- the committed row count and
    the identifying value of every row, so a human (or a diff against this
    output) can confirm the comparison covers the configurations it
    claims to, not just a row count."""
    for ex in targets:
        src = REPO / "examples" / ex
        committed = src / "results.csv"
        lines = _data_lines(committed.read_text())
        header = lines[0].split(",")
        rows = lines[1:]
        print(f"  {ex}: results.csv, {len(rows)} committed data row(s), columns={header}")
        for row in rows:
            print(f"      {row}")


def run_self_tests() -> bool:
    """Lightweight negative controls for compare_results_csv_text and the
    stale-pre-copy bug class -- no simulator invocation, pure/fast, run
    with `--self-test`. Each case is a deliberately broken input the
    comparison MUST reject; a case that is not rejected is itself a test
    failure, printed as such."""
    cases = []

    base = "a,b,c\n1,2,3\n4,5,6\n"

    # 1. Identical input must match exactly.
    cases.append(("identical input matches", base, base, True))

    # 2. Negative control: change one expected numerical value.
    changed_value = "a,b,c\n1,2,3\n4,5,7\n"
    cases.append(("changed numerical value is caught", base, changed_value, False))

    # 3. Negative control: malformed output (wrong column count on a row).
    malformed = "a,b,c\n1,2,3\n4,5\n"
    cases.append(("malformed row (wrong column count) is caught", base, malformed, False))

    # 4. Negative control: incomplete request execution (missing row/s).
    incomplete = "a,b,c\n1,2,3\n"
    cases.append(("missing row (incomplete execution) is caught", base, incomplete, False))

    # 5. Negative control: missing mandatory metric (an empty field where
    #    the committed reference has a real value).
    missing_metric = "a,b,c\n1,2,3\n4,,6\n"
    cases.append(("empty field (missing metric) is caught", base, missing_metric, False))

    # 6. The binary_sha256 exception must still be honored -- a changed
    #    hash comment alone must NOT be reported as a mismatch.
    c_with_hash = "# binary_sha256=aaaa\na,b,c\n1,2,3\n"
    r_with_hash = "# binary_sha256=bbbb\na,b,c\n1,2,3\n"
    cases.append(("differing binary_sha256 comment is ignored", c_with_hash, r_with_hash, True))

    # 7. The binary_sha256 exception must not mask a REAL data mismatch
    #    that happens to co-occur with a hash difference.
    r_with_hash_and_bad_data = "# binary_sha256=bbbb\na,b,c\n1,2,9\n"
    cases.append(("real mismatch alongside a hash difference is still caught", c_with_hash, r_with_hash_and_bad_data, False))

    # 8. Negative control: a SURPLUS field on a regenerated row -- the
    #    exact zip(header, row)-truncation bug class this comparison
    #    function was rewritten to close (see _parse_csv_rows' own
    #    docstring). The old implementation silently ignored the extra
    #    field via zip and reported this as an exact match.
    surplus_field = "a,b,c\n1,2,3\n4,5,6,EXTRA\n"
    cases.append(("surplus field on a row (zip-truncation bug class) is caught", base, surplus_field, False))

    # 9. Negative control: a non-finite numeric value (inf/nan) must be
    #    rejected even if, bizarrely, both sides happen to agree on it.
    nonfinite_both = "a,b,c\n1,2,3\nnan,5,6\n"
    cases.append(("non-finite value (nan) is caught even when both sides agree", base, nonfinite_both, False))

    # 10. Negative control: a duplicate configuration identity (two rows
    #     with the same queue_depth for Example 01) must be rejected, even
    #     though row count and field-for-field equality both look fine.
    dup_identity_committed = "queue_depth,x\n1,10\n1,20\n"
    cases.append(("duplicate configuration identity is caught (01-basic-nvme fixture)",
                  dup_identity_committed, dup_identity_committed, False, "01-basic-nvme"))

    all_ok = True
    for case in cases:
        name, c_text, r_text, expect_match = case[:4]
        example_dir = case[4] if len(case) > 4 else None
        mismatches = compare_results_csv_text(c_text, r_text, example_dir=example_dir)
        got_match = not mismatches
        ok = got_match == expect_match
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}" + ("" if ok else f" -- expected match={expect_match}, got mismatches={mismatches}"))
        all_ok = all_ok and ok

    # 11. The stale-pre-copy bug class: a no-op run_experiment.sh (never
    #     writes to _regenerated/ at all) must make verify_one FAIL, not
    #     silently PASS by comparing the committed file against itself.
    #     Exercises the actual public verify_one() function directly,
    #     against a disposable fixture example, never a real one.
    with tempfile.TemporaryDirectory(prefix="mqsim-selftest-noop-") as tmp:
        tmp = Path(tmp)
        fixture_root = tmp / "examples"
        fixture = fixture_root / "00-selftest-fixture"
        fixture.mkdir(parents=True)
        (fixture / "results.csv").write_text(base)
        (fixture / "run_experiment.sh").write_text("#!/usr/bin/env bash\nexit 0\n")
        (fixture / "run_experiment.sh").chmod(0o755)
        global REPO
        orig_repo = REPO
        try:
            REPO = tmp  # verify_one() resolves REPO/"examples"/example_dir -- this module-global, not run_tests'
            ok, detail = verify_one("00-selftest-fixture", Path("/usr/bin/true"), timeout=30)
            ok = not ok  # verify_one() itself must report failure
            print(f"  [{'PASS' if ok else 'FAIL'}] verify_one(): a no-op run_experiment.sh (never writes _regenerated/) is caught, "
                  "not masked by comparing the committed file against itself" +
                  ("" if ok else f" -- verify_one() incorrectly reported success: {detail!r}"))
            all_ok = all_ok and ok
        finally:
            REPO = orig_repo

    return all_ok


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--binary", default=str(REPO / "MQSim"))
    ap.add_argument("--self-test", action="store_true",
                     help="run lightweight negative controls against the comparison logic itself; no simulator invocation")
    ap.add_argument("examples", nargs="*")
    args = ap.parse_args(argv)

    if args.self_test:
        print("Running lightweight negative controls (no simulator invocation)...\n")
        ok = run_self_tests()
        print()
        print("SELF-TEST RESULT:", "PASS" if ok else "FAIL")
        return 0 if ok else 1

    binary = Path(args.binary).resolve()
    if not binary.exists():
        print(f"ERROR: binary not found at {binary}. Build it first (`make`).", file=sys.stderr)
        return 2

    targets = args.examples or list(EXAMPLE_FULL_SEMANTIC_CHECKS.keys())
    unknown = [e for e in targets if e not in EXAMPLE_FULL_SEMANTIC_CHECKS]
    if unknown:
        print(f"ERROR: unknown example(s): {unknown}", file=sys.stderr)
        return 2

    print(f"binary: {binary}")
    print(f"  sha256: {sha256(binary)}")
    print(f"checking {len(targets)} example(s) for exact reference reproduction...\n")
    print("Manifest -- exactly what each target compares against (committed, before any run):")
    print_manifest(targets)
    print()

    any_fail = False
    for ex in targets:
        # Example 14's "full" mode (45 configurations, required to verify
        # against its own committed results.csv -- see
        # RUN_EXPERIMENT_EXTRA_ARGS above) has measured anywhere from ~8
        # to ~40+ minutes depending on concurrent machine load -- real
        # variance from system contention, not a hang (each individual
        # MQSim invocation still completes; confirmed by watching
        # progress directly during a timeout). 3600s gives real headroom
        # on an otherwise-idle machine; it can still time out under heavy
        # concurrent load, in which case re-run this one example alone.
        # Every other example's own default 900s has been comfortably
        # sufficient.
        ex_timeout = 3600 if ex == "14-zlfs-fig1" else 900
        ok, detail = verify_one(ex, binary, timeout=ex_timeout)
        mark = "PASS" if ok else "FAIL"
        print(f"  [{mark}] {ex}" + (f"  -- {detail}" if detail else ""))
        if not ok:
            any_fail = True

    print()
    print("RESULT:", "PASS" if not any_fail else "FAIL")
    return 1 if any_fail else 0


if __name__ == "__main__":
    sys.exit(main())
