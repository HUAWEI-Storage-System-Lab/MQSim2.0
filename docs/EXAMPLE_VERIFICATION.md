# Example verification: what each layer establishes

This page explains the three-layer model behind `make test-examples` and
`make test-examples-reference`, and exactly what each layer does and does
not check. See [`BUILD_AND_TESTING.md`](BUILD_AND_TESTING.md) §5a for the
quick summary and [`examples/EXPERIMENT_METHODOLOGY.md`](../examples/EXPERIMENT_METHODOLOGY.md)
for how an individual example's own `run_experiment.sh` is built.

## Reference-artifact protection: every producer writes to `_regenerated/`

Every example's `run_experiment.sh` (and companion producer script --
`run_matrix*.py`, `diagnose_concurrency.py`, `diagnose_true_concurrency.py`,
`run_single_channel_diagnostic.sh`) writes its freshly-produced data and
figures into a dedicated, gitignored `examples/<NN-name>/_regenerated/`
subdirectory -- **never** to the committed top-level path (`results.csv`,
`ruh_attribution.csv`, etc.), regardless of whether the run succeeds,
fails, or produces data that differs from the committed reference. This
is a structural property of where each producer writes its output, not a
behavioral promise checked after the fact: a successful run, a failed
run, plotting, and every layer of verification below all read or write
exclusively under `_regenerated/` (or the real repository path, for the
one sanctioned exception described below); none of them can touch the
committed reference as a side effect of ordinary execution.

This replaces an earlier design (atomic `mv` of a temp file into the
committed path on success) that protected only against a *partial* write
being left in place -- it did not protect the committed reference from a
*successful* run that simply produced different output, which is exactly
what "the one sanctioned way to replace committed reference data" below
must be the only path for. `_regenerated/` closes that gap structurally:
there is no code path in any producer script that writes to the committed
filename at all, so there is nothing for an ordinary run to accidentally
overwrite.

A consequence worth stating explicitly: `shutil.copytree`-based scratch
copies (used throughout the three layers below) copy the **committed**
reference file into the scratch directory's top level, same as it always
did -- but since no producer script ever writes there, a scratch copy's
top-level file is never mistaken for that invocation's own fresh output.
Every entry point below additionally removes any locally-present,
gitignored `_regenerated/` leftover immediately after copying (defense in
depth against a prior manual run's scratch output being copied in and
mistaken for the current invocation's).

## Why three layers, not one

A script exiting 0 only shows nothing crashed. It does not show that the
experiment it was supposed to run actually produced the specific physical
behavior its own README claims — a config typo, a silently-empty result
field, or a workload that never reaches the condition it was meant to
exercise could all still exit 0 if nothing downstream checks for them.
Three independent layers close that gap, each checking something the
other two do not:

### A. Semantic smoke verification (`make test-examples`)

`tests/build/run_tests.py`'s `verify_example_semantics` re-runs each of
the 12 core examples' own `run_experiment.sh` in an isolated scratch
copy, then reads the `_regenerated/<name>.csv` it just wrote (**never**
the scratch copy's top-level file, which is only ever the committed
reference copied in by `shutil.copytree` -- see "Reference-artifact
protection" above) and checks example-specific properties against that
run's own, freshly-produced content — never against the committed
reference file. Examples of what is checked, per example
(`tests/build/run_tests.py`'s own `EXAMPLE_SEMANTIC_CHECKS` is the
authoritative list for this layer's default, smoke-scale invocation;
`EXAMPLE_FULL_SEMANTIC_CHECKS` is the one Example 14's full-matrix check
uses instead, from layer B):

- Every row's completed request count: generated == serviced > 0 (the
  experiment actually finished, not merely started).
- Expected physical NAND activity where the example's own question
  depends on it — e.g. Example 14 requires `issued_userio_program_tr >
  0` for every WRITE row and `issued_userio_read_tr > 0` for every READ
  row, not just that *some* I/O happened.
- Example 06 (ZNS) requires, independently of what `run_experiment.sh`
  itself already enforces before writing a row at all: `total_zone_resets
  == 3` exactly (this example's own workload cycles one zone through
  fill/reset/refill exactly three times, not merely "at least" once);
  `write_amplification_valid == "true"` for every arm; and, for the ZNS
  arm specifically, `issued_gc_program_tr == 0` and
  `issued_mapping_program_tr == 0` as the mathematically exact proof that
  WAF is exactly 1.000 (the alternative -- trusting the row's own
  integer-truncated `derived_waf_x1000 == 1000` alone -- cannot
  distinguish true unity from a small nonzero GC/mapping volume that
  happens to round down to the same truncated figure). It also requires
  `logical_sectors_written` to match exactly across all three arms (a
  controlled comparison: only the placement/management policy should
  differ between them).
- Example 05 and Example 11 both require non-vacuous GC activity
  (`total_gc_executions > 0`) specifically because each one's own
  placement-attribution analysis is meaningless without it — a run with
  zero GC executions would make every downstream GC-attribution number
  vacuously trivial, not wrong exactly, but uninformative, and this is
  caught explicitly rather than silently plotted.
- Example 03's precondition (`total_gc_executions == 0` in both modes,
  required for its command-count comparison to mean anything) and the
  expected one-shot-vs-ordinary command split by mode.
- Schema completeness: the expected row count and column set are present
  for every example (a truncated or malformed CSV fails here, not later
  in a plotting script), and, where an example's rows have a natural
  configuration identity (e.g. Example 01's `queue_depth`, Example 06's
  `config`), that no identity is duplicated and every expected identity
  is present — not merely that the row *count* matches (see "Comparison
  policy" below for where this is enforced for layer B specifically).
- Example 14 is split into two **completely separate** datasets, never
  conflated: this layer's own default invocation runs `run_experiment.sh`
  with no mode argument ("smoke" -- 6 rows, `_regenerated/results_smoke.csv`,
  checked by `_check_14_zlfs_fig1_smoke`); the full 45-row matrix
  (`_regenerated/results_full.csv`, mode `full`) is checked separately, only
  by layer B and `update_example_reference.py`, via
  `EXAMPLE_FULL_SEMANTIC_CHECKS` and `_check_14_zlfs_fig1`. An earlier
  version of this layer read the committed, 45-row `results.csv` even when
  only a 6-row smoke run had actually happened (the file simply hadn't
  been touched, so the stale committed copy was read and passed) --
  `_regenerated/` makes that specific failure mode structurally
  impossible (the smoke run never produces a 45-row file at all, under
  any filename this checker reads), and it is additionally covered by a
  dedicated negative control (see "Negative controls" below).

What this layer explicitly does **not** check: whether the numbers
match any historical value. A run that completes correctly but produces
different numbers than last time's commit (a genuine behavior change, a
seed drift, a platform difference) passes this layer — that comparison
is layer B's job.

**What is deliberately not required to be positive.** Several fields are
legitimately `0` under some configurations and are only checked for
presence, not positivity: `fragments_queued_for_core` for every uncapped
DPU run (Example 08), `total_gc_executions`/`total_wl_executions` for
Example 12's own fold-back-only regime (asserted `== 0`, which is the
*opposite* of a positivity requirement), and any counter whose example
documents a condition under which it is expected to be zero.

### B. Full reference-result reproduction (`make test-examples-reference`)

`tests/build/verify_example_reference.py` re-runs the same 12 examples
and compares the regenerated `_regenerated/<name>.csv` (read from the
scratch copy's `_regenerated/` subdirectory, never its top-level file)
against the **committed** one, field for field. This is the layer that
would catch a genuine numeric regression, a different compiler producing
different timing behavior, or an accidental edit to a committed
`results.csv` that no longer matches what the current binary actually
produces. For Example 14 specifically, this layer invokes
`run_experiment.sh ... full` (producing `_regenerated/results_full.csv`,
the 45-row matrix) — never the default smoke invocation layer A uses, and
never conflated with it.

This is **not** part of ordinary `make test-examples` — it is slower
(it duplicates every run `make test-examples` already did, plus the
comparison) and is meant to be invoked explicitly, by name, when that
specific question ("does the binary I have right now reproduce every
committed number exactly?") is actually being asked — for example, before
a release, or after a change to simulator source that could plausibly
affect timing. `make test`/`make test-all` do not run it.

### C. Comparison policy — why exact match, not a tolerance

Every example in this repository is a deterministic, fixed-seed
simulation. `examples/EXPERIMENT_METHODOLOGY.md` §5 already documents
this directly: "Two runs of the identical configuration and workload
file, with the identical seed, produce a byte-identical result document
— this has been directly verified." Re-running every one of the 12 core
examples against a freshly-built binary reproduced every row of every
`results.csv` exactly, with the sole exception of a
`binary_sha256` field (a header comment in two examples, a per-row
column in a third) that records which specific binary produced that
row — which legitimately differs between two different, but
behaviorally identical, builds of the same source.

`verify_example_reference.py`'s comparison policy follows directly from
that evidence: **exact match on every field except the documented
binary-hash field(s), plus one documented, Example-14-specific exception
below**. No blanket percentage tolerance is introduced anywhere, because
none has been observed to be needed — introducing one "just in case"
would make a genuine small regression silently pass. If a real,
reproducible source of run-to-run floating-point variation is ever found
in some example, the right fix is to name that specific field and justify
a narrow, documented tolerance for it in this file and in the script —
not to weaken the policy globally.

**The one documented exception: Example 14's `elapsed_wallclock_s`.**
This column records the real wall-clock duration of each MQSim
invocation — OS scheduling/process-launch overhead measured by the
*producer script*, not a value the simulator itself computes
deterministically. Repeated runs of the identical configuration measure
different `elapsed_wallclock_s` values (confirmed directly) while every
other field — every simulated count, byte, and in-simulation timing —
stays byte-identical. Comparing this one field exactly would make the
reference check non-reproducible for a reason that has nothing to do with
correctness, so `compare_results_csv_text`'s
`PER_EXAMPLE_EXCLUDED_COLUMNS` excludes it, by name, for this one example
only; every other field of Example 14, and every field of every other
example, keeps exact comparison.

**Strict parsing, not `zip`-based truncation.** The comparison reads both
files with `csv.reader` and validates that every row has exactly as many
fields as the header before comparing anything — a row with MORE fields
than the header (a malformed or corrupted write) is rejected outright,
never silently truncated to the header's length and compared only on its
first few fields. It additionally rejects a non-finite numeric value
(`inf`/`nan`) in either file, and, where an example has a natural
per-row configuration identity (`EXAMPLE_CONFIG_IDENTITY_COLUMNS`,
mirroring each example's own semantic-check `lbl`), rejects a duplicated
identity within either file — a row count matching the committed file is
not, by itself, proof that the same set of configurations was actually
covered.

## What neither layer does

Neither layer regenerates or replaces a committed `results.csv` or
figure. A mismatch in layer B is reported as a failure for a human to
investigate — never auto-corrected, and never silently accepted. Bulk
regeneration of the reference datasets themselves (should one ever
legitimately be needed, e.g. after a deliberate, reviewed simulator
change) is a separate, explicit, human-decided action, not a side effect
of running either test layer.

## The one sanctioned way to replace committed reference data

`tests/build/update_example_reference.py EXAMPLE --binary PATH` is the
**only** script that is ever allowed to overwrite a committed
`results.csv` or figure, and it only does so when given `--confirm`
explicitly; without it, it regenerates the data in a scratch directory,
prints a full diff against the currently committed file, runs that
example's own semantic check against the regenerated data, and exits
without touching anything under `examples/`. It acts on exactly one
example per invocation — there is no "update everything" mode — so
replacing all 12 core examples' reference data is 12 distinct, logged
operations, never one. It refuses to replace committed data that fails
its own semantic check, regardless of `--confirm`.

## Plotting a regenerated dataset never touches a committed figure

Ordinary, no-argument plotting does **not** write into the committed
example directory, even though it reads the committed CSV by default:
writing "next to" whichever CSV it read would otherwise mean the
default (no-argument) invocation regenerates the figure directly inside
the committed example directory, physically rewriting the committed
reference file on every ordinary run regardless of whether the new bytes
happen to match (byte-identical output is not guaranteed across plotting-library
versions, font availability, or antialiasing behavior). This is the same
bug class "Reference-artifact protection" above describes for CSVs,
closed the same way for figures.

**The fix.** Every one of the 16 plotting scripts in this repository
(every core example's primary script, 04's and 05's second figure, 11's
and 13's RUH-attribution companion file, 13's supplementary
write-volume-mix script, and 14's two diagnostic plotting scripts) now
takes two independent, optional positional arguments:

1. `csv_path` (unchanged in meaning) -- which CSV to plot; defaults to
   the committed one.
2. `out_dir` (NEW) -- where to write the figure(s); defaults to the
   example's own `_regenerated/` subdirectory, **regardless of which CSV
   was given**, including the default (committed) one. There is no
   longer any code path under which ordinary plotting writes into the
   committed example directory.

```
$ python3 plot_results.py                                  # reads committed CSV,  writes _regenerated/<figure>.png
$ python3 plot_results.py _regenerated/results.csv          # reads your own run,   writes _regenerated/<figure>.png
$ python3 plot_results.py _regenerated/results.csv /tmp/out # reads your own run,   writes /tmp/out/<figure>.png
```

Writing to the committed example directory is possible only by passing
that directory explicitly as the second argument -- which only
`tests/build/update_example_reference.py`'s own scratch-directory
workflow does internally (never the real committed directory directly;
see below), and only as part of its own `--confirm` step.

Verified directly, with no simulator invocation, for both the ordinary
default case and the explicit-regenerated-data case (`update_example_reference.py --self-test`,
cases 1-2): the committed figure's own SHA-256 is unchanged by either
invocation, and a `_regenerated/<figure>.png` is produced in both cases.

## Example 06 and Example 14: checks that go beyond "it ran"

Two examples needed a check more specific than "generated == serviced"
or "some physical activity occurred":

- **Example 06 (ZNS)** requires `total_zone_resets == 3` **exactly**, not
  merely `>= 3` — this example's own workload design cycles the same zone
  through fill/reset/refill exactly three times, and a regression that
  produced an extra, unintended reset should be caught, not accepted as
  "still at least as many as before." It further requires
  `write_amplification_valid == "true"` for every arm, and, for the ZNS
  arm's own WAF == 1.000 claim specifically, `issued_gc_program_tr == 0`
  and `issued_mapping_program_tr == 0` as the mathematically exact proof
  of unity — the alternative, trusting the integer-truncated
  `derived_waf_x1000 == 1000` figure alone, cannot distinguish true unity
  from a small nonzero GC/mapping volume that happens to round down to
  the same truncated value. `logical_sectors_written` is also required to
  match exactly across all three arms (conventional-FDP, conventional-non-FDP,
  and zns), both inside `run_experiment.sh` itself (which refuses to write
  a row at all if it diverges) and again, independently, in the semantic
  checker that reads the row afterward.
- **Example 14** has a *separate* suite, `examples/14-zlfs-fig1
  (concurrent-zone access)`, distinct from its main semantic check. The
  main check (on `results_smoke.csv` / `results_full.csv`) can only
  confirm physical NAND activity occurred — it cannot distinguish genuine
  concurrent cross-zone access from the example's own older single-flow
  sequential-zone-traversal mechanism, because both report an identical
  `n_zones_observed` value (confirmed directly: this field reads the same
  for both mechanisms). The separate suite instead runs
  `diagnose_true_concurrency.py` (the genuinely-concurrent-flows
  mechanism) against `_check_14_concurrent_zone_diagnostic`, which
  requires, in order:
  1. **Matrix completeness**: every one of the 12 required
     (workload, topology, n_zones) combinations is present
     (`EXPECTED_CONCURRENT_ZONE_MATRIX`) — an earlier version of this
     check only required *one* (workload, topology) pair to have both an
     n_zones=1 and an n_zones=16 point; a reviewer demonstrated that a
     disposable copy with all but 3 of the 12 rows deleted (including the
     entire topology=b sweep) still passed it.
  2. **Per-row correctness**: `total_requests_completed` equals exactly
     `n_zones x 1024` (each configured flow completes its own fixed
     request count, from `gen_workload_concurrent.py`'s own
     `REQS_PER_ZONE`), `per_flow_queue_depth` equals exactly
     `32 // n_zones` (the configured aggregate queue depth, 32, actually
     split as designed), and bandwidth/lifetime are positive.
  3. Only then, a **bandwidth-scaling check**
     (`MIN_CONCURRENCY_SCALING_RATIO`, read bandwidth at 16 concurrently
     active zones at least 5x the bandwidth at 1 zone) — explicitly
     documented, in the script itself, as a **performance-regression
     signal**, not a direct proof of concurrency correctness: this
     simulator's output schema has no request-level instrumentation (no
     counter of how many individual host requests were simultaneously
     outstanding across distinct zones at any instant), so aggregate
     bandwidth scaling is strong, mechanistically-grounded evidence
     *consistent with* genuine concurrent access, not an independent
     proof of it. Checked for both reads and writes, since the old
     single-flow mechanism's own early-write-acknowledgment behavior can
     make writes alone look falsely flat-then-scaling regardless of real
     concurrency. Confirmed directly that the old single-flow mechanism's
     own `results.csv` data, run through the identical scaling check, is
     correctly rejected (a measured ~1.02x ratio against the required
     5x).

  `channels_engaged` in `concurrent_zone_diagnostic.csv` is the TRUE
  distinct-channel count, derived from each `.FlashChips` element's own
  explicit `ID="@<channel>@<chip>"` identifier
  (`active_channels_and_chips()` in `diagnose_true_concurrency.py`) — an
  earlier version counted every element with nonzero execution time,
  which counts active CHIPS, not distinct channels, and over-reported
  channel engagement by the chips-per-channel factor whenever more than
  one chip sits on a channel (confirmed directly: topology B, 8
  chips/channel, previously reported 32 "channels engaged" against its
  own 16 physical channels). The now-separate `active_flash_chips` column
  reports that chip count, correctly labeled, alongside it.

## Negative controls (`--self-test`)

All three of `tests/build/run_tests.py`, `tests/build/verify_example_reference.py`,
and `tests/build/update_example_reference.py` accept a `--self-test` flag
that runs a set of negative controls with no simulator invocation at all
(fast, no `--binary` needed): deliberately broken inputs fed directly to
the comparison/checker functions (an incomplete concurrent-zone matrix, a
wrong completion count, a surplus CSV field, a non-finite value, a
duplicated configuration identity), each of which MUST be rejected, plus
integration-level controls that run the actual public entry points
(`run_example`, `run_example_14_concurrency`, `run_example_smoke`,
`verify_one`) against a disposable fixture directory with a no-op
producer script that never writes to `_regenerated/` at all — each of
which MUST report FAIL, not a false PASS from comparing the scratch
copy's stale, untouched committed-reference file against itself.
`update_example_reference.py --self-test` additionally covers the
plotting-protection contract described above: default and explicit-CSV
plotting both preserving the committed figure, Example 14's plotting
script accepting the corrected `fraction_of_time_in_execution_per_chip`
column without a `KeyError`, and `regenerate()`'s own stale-figure guard
rejecting a no-op plot script against a disposable fixture. 22 cases
total across the three files. A case that is not rejected is itself a
self-test failure, printed as
such; the overall exit code is nonzero if any case failed.

## Examples 09 and 10 (experimental): checked, but never promoted to core

`make test-examples` (core, 12 examples) and the experimental smoke path
(`make test-experimental`, Examples 09 and 10) are deliberately kept
separate classifications — a failure in 09 or 10 never fails `make test`
or blocks a core release. Within that experimental smoke path, the same
two-layer principle now applies: a clean process exit alone is not
enough.

- **Example 09** runs MQSim directly (the single-command quick-start, not
  the full sweep), so there is no `results.csv` to check — its semantic
  check instead reads the raw result document directly and requires
  `Block_Refs > 0` (the KV cache was actually referenced), `Ops_Pending_At_End
  == 0`, and the two accounting identities the example's own
  `plot_results.py` already asserts (`Ops_Generated ==
  Ops_Submitted + Trim_Requested + Ops_Pending_At_End`;
  `CompleteWrite_Applied + CompleteWrite_Stale == Write_Request_Count`).
- **Example 10** runs its own full `run_experiment.sh` sweep (discovered,
  while adding this check, to take roughly 5 minutes end to end — its
  smoke-test timeout was raised from the previous default of 180s to 600s
  accordingly, a pre-existing latent timeout risk this work surfaced, not
  one it introduced), and reads `_regenerated/results.csv` (never the
  scratch copy's top-level, committed-copy file — see
  "Reference-artifact protection" above). Its check requires
  `gpu_hits + ssd_loads == expert_demands` exactly at every
  cache-capacity point, that the reported `hit_ratio` actually equals
  `gpu_hits / expert_demands`, and that `max_fetch_ns >= mean_fetch_ns`.
