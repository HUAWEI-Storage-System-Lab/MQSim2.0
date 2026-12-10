# Build and testing guide

This is the complete reference for building MQSim 2.0 and running its
public test suites. For a one-paragraph quick-start, see the
[README](../README.md#5-build-instructions).

## 1. Requirements

- **Compiler**: a C++17 compiler. Built and qualified with `g++`
  (`-std=c++17 -Wall -Wextra -Wpedantic`) on macOS (Apple clang) and
  Linux (GCC). A Windows build via `MQSim.sln` is also provided but is
  not part of this release's regression qualification.
- **Build tool**: GNU Make. No CMake, no Bazel, no package manager.
- **Python 3**: required only to run `tests/` suites, not to build or run
  the simulator itself. No third-party Python packages — every test
  script uses only the standard library.
- **No network access required** to build or run the core suites.
  `src/utils/rapidxml` and `kvgen`/`kvgen/moe` are vendored/first-party
  source already in the tree.

## 2. Supported and qualified platforms

| Platform | Build | Core regression | Sanitizer qualification |
|---|---|---|---|
| macOS (Apple clang, arm64) | yes | yes, qualified | **not performed** — this platform's ASan runtime fails to initialize regardless of configuration (a toolchain-level check-failure abort in its own malloc interceptor), a known limitation of this toolchain rather than an MQSim defect; `make test-sanitize` refuses to run on this platform and reports why |
| Linux (arm64, GCC) | yes | yes, qualified | **completed** — ASan, UBSan, and LeakSanitizer qualified against a positive control (confirming the sanitizer runtime genuinely detects deliberate violations in this environment before any "clean" result is trusted) plus a bounded matrix covering conventional NVMe, address-mapping/cache, dirty write-cache, TRIM, NAND program/erase, multi-plane one-shot programming, GC/WL, and ZNS; see §7 |
| Linux (x86-64) | supported by this infrastructure | not independently qualified | **not independently qualified** — no x86-64 execution environment was available during this release's qualification; an availability gap, not a known incompatibility |
| Windows (`MQSim.sln`) | yes | not part of this release's regression qualification | not applicable |

Sanitizer execution is optional for ordinary users — it is not required to
build or run MQSim, and `make test` does not depend on it. A clean
sanitizer run establishes the absence of the specific defect classes
exercised by the matrix above, within the coverage actually run; it does
not establish universal memory safety or an exhaustive absence of every
possible uninitialized-memory defect.

## 3. Building

```bash
make                 # builds ./MQSim (the production simulator)
make clean            # removes build/ and ./MQSim -- never touches source
make help             # lists every public target with a one-line description
make stale-check      # read-only: verifies the current build tree is not stale
```

`make` is parallel-build-safe (`make -j4`, etc. — this affects only the
production build's own object-file compilation; see §6 for why it has no
effect on any `test-*` target).

## 4. Running the simulator directly

```bash
make
./MQSim -i ssdconfig.xml -w workload.xml
```

See the [README quickstart](../README.md#6-quickstart) for the full
explanation of arguments and output.

## 5. Public test targets

Every target below prints the exact simulator binary path and its
SHA-256 before running anything, and uses **only** that binary for every
suite in the run.

| Target | Runs | Scope | Typical cost |
|---|---|---|---|
| `make test` | unit + NVMe + ZNS + core storage | **CORE, must pass for release** | ~35-70 min |
| `make test-unit` | `tests/unit` (113 targets) | core | ~15-30 min |
| `make test-nvme` | `tests/nvme/run_tests.py` (10 cases) | core | ~1-2 min |
| `make test-zns` | `tests/zns/run_tests.py` (25 cases) | core | seconds |
| `make test-storage` | 58 `tests/storage/*.py` scripts | core | ~15-30 min |
| `make test-examples` | the 12 qualified core research examples, each one's own semantics (see §5a) | core | ~5-10 min |
| `make test-examples-reference` | **explicit only** — re-runs the same 12 examples and requires an exact field-for-field match against each one's committed `results.csv` | core, not run by `make test`/`test-all` | ~5-10 min |
| `make test-experimental` | KV + MoE qualification + their harness meta-tests | **EXPERIMENTAL — known outstanding failures, see §8** | ~2-6 hours |
| `make test-all` | `test` + `test-examples` + `test-experimental` | everything | hours; **may legitimately fail** on known experimental issues (see §8) -- the historical core findings in §9 are already resolved and do not recur |
| `make test-sanitize` | bounded ASan/UBSan/LSan matrix | **Linux only** — non-zero diagnostic on any other platform | varies |

`tests/build/test_inventory.json` is the machine-readable source of
truth behind every one of these targets — the exact script list, binary
flag, and classification for each. `tests/build/run_tests.py` is the
dispatcher that reads it; the Makefile targets are thin wrappers over it.

### 5a. Example verification has two layers

A clean exit from an example's own `run_experiment.sh` is necessary but
not sufficient to show the intended experiment actually happened — a
script could in principle exit 0 having written an empty or malformed
`results.csv` if one of its own internal checks had a gap. `make
test-examples` therefore checks two things for each of the 12 core
examples, not one:

1. **Process termination** — `run_experiment.sh` exits 0.
2. **Semantic verification** — `tests/build/run_tests.py`'s own
   `verify_example_semantics` then reads the `_regenerated/results.csv`
   (or `_regenerated/results_smoke.csv` for Example 14) that run just
   produced — never the committed, top-level file of the same name sitting
   next to it, which that run never touches at all (see
   [`EXAMPLE_VERIFICATION.md`](EXAMPLE_VERIFICATION.md)'s
   "Reference-artifact protection") — and checks example-specific
   properties: completed request
   counts, expected physical NAND activity, valid WAF denominators,
   post-reset programming (Example 06), measured concurrent zone access
   (Example 14), and so on — not merely that the file is non-empty. A
   run that exits 0 but fails this layer is reported `FAIL`, with the
   specific property that didn't hold named in the detail string.

Neither layer compares against the *committed* `results.csv`'s numeric
values — only that the configuration and workload actually run exercise
the documented mechanism. That numeric comparison is `make
test-examples-reference`'s own job (see
[`EXAMPLE_VERIFICATION.md`](EXAMPLE_VERIFICATION.md) for the full
three-layer model and why reference verification is a separate, explicit
target rather than bundled into ordinary `make test-examples`).

### Binary selection and provenance

Every `test-*` target depends on `MQSim` in the Makefile, so it is built
(or confirmed current — Make's own dependency tracking, no unnecessary
rebuild) before any test runs, and that exact binary — never a historical
one found in some other directory — is what every suite in that run
uses. Override the binary explicitly if needed:

```bash
python3 tests/build/run_tests.py --category storage --binary /path/to/other/MQSim
```

### Timeouts

Each suite in `tests/build/run_tests.py` has its own per-suite timeout
(generous defaults tuned against this project's own suites — e.g. 3600s
for the unit suite; this is a leftover, now very generous budget from
before the reusable build-object cache was added — a clean `make check`
there, 119/119 tests built and executed, measures roughly two minutes on
a representative host today, not the 1665–1811s it used to). A suite that
exceeds its timeout is reported `BLOCKED`, not silently dropped, and the
**entire process group** it spawned is terminated — including any
simulator child process it launched, at any nesting depth (see the next
section) — so a timeout never leaves an orphaned `./MQSim` running. This
was a real defect found and fixed during this infrastructure's own
development; `tests/build/test_timeout_orchestration.py` verifies it
directly with disposable, near-instant fixtures (never a real simulator
experiment) and is itself part of the experimental-harness test set.

### Writing a new test script that invokes the simulator

**Use `tests/common/live_exec.py`, not a bare `subprocess.run(...)`.**
Every test script that runs `./MQSim` as a child process should go
through this module rather than reimplementing subprocess handling —
that used to mean a silent, fully-buffered child with no progress output
until it exited (or hung), and a timeout that could orphan the simulator
process (both were real, independently-rediscovered defects before this
module existed).

Two entry points, depending on what you need back:

- **`run_live_compat(argv, cwd=..., timeout=...)`** — the drop-in choice
  for the common case ("run MQSim with these arguments in this scratch
  directory, read back its exit code and combined stdout/stderr"): it
  returns an object with `.returncode`/`.stdout`/`.stderr`, exactly what a
  plain `subprocess.run(..., capture_output=True, text=True)` call
  returned, and raises `subprocess.TimeoutExpired` on a timeout, so an
  existing `except subprocess.TimeoutExpired:` keeps working unchanged.
  Every one of `tests/storage/`'s and `tests/zns/`'s own simulator-invoking
  scripts uses this. Host I/O and simulated-event telemetry (see
  `docs/OUTPUT_REFERENCE.md` or `SimulatorTelemetry.h`'s own comment) is
  wired on **by default** — every heartbeat this produces, including from
  a script run directly by hand, shows live host-request-submitted/
  completed and simulated-event counts whenever the simulator reports
  them; pass `telemetry=False` to suppress it for a call site that
  manages `MQSIM_TELEMETRY_FILE` itself.
- **`run_live(argv, ...)`** — the lower-level primitive, for anything that
  is not this exact shape (a non-MQSim child, a case needing
  `env=`/`forward=`/a custom `label`, or explicit `telemetry_file=`
  control). Returns a structured `ExecutionResult`; never raises on a
  timeout or nonzero exit.

Both give you, automatically, for free: an immediate `[start]`/`[running]`
line (so a script run directly, not just through the top-level runner,
reports progress right away), a periodic `[heartbeat]` (default every 10s,
including the most recent line of output and, when available, live
simulator telemetry), full on-disk logs beside your scratch config/
workload files, and process-group-and-descendant cleanup on timeout or
Ctrl+C that reaches every nested child regardless of how many levels deep
it is (the three-level chain `run_tests.py → your script → MQSim` is
exactly what this was built and tested against).

**When NOT to use it**: a short, bounded helper command — checking a Git
revision, a compiler's `--version`, reading one small file's metadata — can
stay a plain `subprocess.run(...)`. The dividing line is not "every
subprocess call," it is "does a human or a nested runner's own log need to
see progress before this exits" — a command that always finishes in a
fraction of a second does not. `tests/build/test_no_bare_subprocess.py`
enforces this distinction for `tests/storage/`, `tests/zns/`, and
`tests/build/` (the three directories with simulator-invoking scripts):
it fails if a NEW script in those directories calls `subprocess.run(` or
`subprocess.Popen(` directly on an argument list that looks like it
invokes the simulator binary, and documents the short, bounded exceptions
that are allowed to remain synchronous.

### Resource and parallelism controls

**None of the `test-*` targets launch concurrent work of their own.**
`tests/build/run_tests.py` dispatches every suite one at a time, in a
plain sequential loop — there is no thread pool, no multiprocessing, no
background job. Consequently `-j1`/`-j4`/`-j8` etc. passed to `make` have
**no effect whatsoever** on any `test-*` target's own execution — there
is exactly one recipe line per target, and GNU Make's `-j` only
parallelizes *between* independent targets/prerequisites, never within
one recipe's own shell invocation. (`-j` *does* affect the ordinary
production build, `make`/`make all`, in the normal way — parallel object
compilation — since that target legitimately has many independent
prerequisites.)

**Low-memory execution**: if the host is memory-constrained, no special
flag is needed or provided beyond ordinary `make -j1 test-unit` (which
behaves identically to plain `make test-unit`, per the above) — the
dispatcher is already maximally serialized. What *can* vary with host
load is simply how long a suite takes before completing or hitting its
own timeout; a very memory-constrained host may need `tests/build/run_tests.py`
invoked directly with a larger `--timeout`-equivalent (currently a
code-level constant per suite, not a CLI flag) if a suite's own default
proves too tight under sustained load. No additional parallelism-limiting
switch was introduced because none was needed: there was nothing to limit.

## 6. Core versus experimental

**Core** = the mandatory release-qualification surface: `tests/unit`,
NVMe, ZNS, and the 58 core `tests/storage/*.py` scripts (deliberately
broader than the historical "588-assertion DPU/JBOF/SplitFTL" aggregate —
that is one named subcategory within the full core storage inventory, not
the complete list), plus the 12 core research examples. A failure here is
a real failure of `make test` / `make test-storage` / etc.

**Experimental** = KV-cache and MoE workload modeling (`tests/kv/`,
`tests/moe/`, the one `tests/storage/test_t9c_kv_session_semantics.py`
script, and the two `09-kv-cache`/`10-moe` examples) — excluded from
mandatory core release qualification by explicit maintainer decision,
because the associated research and modeling framework remain under
active development. Classification is by **actual dependency on the KV/MoE
framework**, not by directory name: several `tests/storage/*.py` scripts
use a KvGen or MoE flow only as a convenient vehicle to exercise genuinely
shared/core infrastructure (e.g. `test_p6_statistics_provenance.py`
tests shared `HostInterface`/`IOFlowBase` statistics fields), and those
remain classified **core** — see `tests/build/test_inventory.json`'s own
comments for the specific reasoning per file.

Experimental features, tests and examples are **retained in full**, never
removed, and always run when their target is invoked — `make
test-experimental` reports real failures and skips honestly; it does not
silently convert a known failure into a passing result, and experimental
status never hides a defect that turns out to affect shared core
infrastructure (if it did, that finding would be reported against the
**core** component it actually touches, not filed away as "experimental").

## 7. Sanitizer builds

`make test-sanitize` builds a **separate, isolated** instrumented binary
under `build-sanitize/` — it never touches `build/` or `./MQSim`. On
Linux it compiles with `-fsanitize=address,undefined`, first runs a
disposable positive-control program with a deliberate heap-buffer-overflow
and signed-integer-overflow to **confirm the sanitizer runtime actually
detects its own intended error classes in that environment** before
trusting any downstream "clean" result, then runs a bounded matrix
(cases A-G) against existing fixtures — never an exhaustive Cartesian
product.

**On any non-Linux host, `make test-sanitize` does not attempt a build at
all.** It prints a clear diagnostic naming the actual platform and exits
non-zero. This is deliberate: macOS's ASan runtime fails to initialize on
this platform regardless of configuration, so a macOS sanitizer run would
not be a substitute measurement for Linux qualification — it would simply
not run. **Linux sanitizer qualification has been completed** for the
matrix described above — see `docs/SUPPORT_AND_LIMITATIONS.md` for the
qualification outcome and the one defect it found and fixed.

## 8. Known experimental KV/MoE failures

`make test-experimental` (and therefore `make test-all`) currently fails,
honestly and expectedly, for reasons already fully investigated and
accepted — not new defects, and not fixed by this infrastructure:

- **Stale frozen characterization baselines.** The accepted configured-seed-
  isolation fix changed what `Physical_Configuration_Provenance`'s digest
  records (the literal configured seed, not a post-consumption residual) —
  an intentional, accepted, documented consequence. Every KV/MoE test or
  meta-test that hardcodes an older digest value now fails on that one
  comparison. See `docs/SUPPORT_AND_LIMITATIONS.md` item 2 for the full
  detail.
- **A genuine, pre-existing KvGen prefix-restoration finding**
  (`KvGen B/C/E: a reused prefix produces restore reads`, reporting
  `reads=0`) — confirmed real and confirmed to predate the configured-seed
  fix, not caused by it. Not repaired; a dedicated follow-up is
  recommended. See `docs/SUPPORT_AND_LIMITATIONS.md` item 3 for the full
  detail.

None of this blocks the **core** release: `make test` never runs any of
these suites.

## 9. Resolved core findings (historical; all four now pass)

Four core-storage scripts were found failing during this infrastructure's
own verification and have since been investigated and resolved —
`make test`, `make test-storage` and `make test-all` all pass cleanly on
the current codebase; this section is kept as the historical record, not
a current caveat.

- **`test_p5_preconditioning_correctness.py`** (**core**: shared
  FTL preconditioning/CMT-sharing logic, not KV/MoE-specific) left real
  requests permanently incomplete at moderate-to-high device occupancy
  (an explicit simulator `ERROR:` after 564/9360 requests never reached a
  terminal state — confirmed not a timeout artifact, reproduced completing
  naturally in ~300s with that real error). Root cause established: the
  experimental KV generator never issues real TRIM commands and its
  allocator's address-reuse is reserve-gated, so this specific replay
  genuinely never creates any reclaimable garbage — confirmed directly via
  the FTL's own per-block invalid-page census (zero anywhere), and
  decisively via a one-factor control (raising only `Overprovisioning_Ratio`
  fixes the identical configuration with zero other change). Not a
  GC/CMT/mapping/scheduling defect. The test fixture's own
  `Overprovisioning_Ratio` for the affected cases was corrected (occupancy
  semantics, CMT-sharing, mapping and workload size all unchanged); both
  originally-failing cases now complete 9360/9360.
- **`test_t9d_execution_provenance.py`** compared against a stale,
  deferred KV/MoE baseline digest value (an already-accepted
  provenance-digest-value change, §8). Corrected to rely on the shared
  execution-record helper's own semantic check (a non-empty digest binds
  the result to its run) instead of a literal value sourced from a
  deferred experimental baseline file — neither baseline file was
  modified, and the file's dedicated digest-mismatch negative control is
  unaffected.
- **`test_p6_terminal_state_enforcement.py`** expected
  `Caching_Mechanism=ADVANCED` to run; that mechanism has since been
  deliberately retired from supported configurations (see
  `docs/CONFIGURATION_REFERENCE.md`). The case's expectation was corrected
  to verify the retirement is explicitly and correctly refused, preserving
  its original negative-control role.
- **`test_q12_one_shot_program_commands.py`** compared live
  single-/multiplane one-shot command counters against a pinned,
  uncommitted "scratch census" from an earlier revision. Two separate
  checks confirmed this was a stale historical expectation rather than
  an accounting or execution defect: reading the source showed that the
  single-/multiplane split is decided by a property of transaction
  scheduling, not by a fixed constant, so it is expected to shift as
  scheduling-adjacent code changes; and re-running the test showed the
  new counter values are deterministic and reproducible, with every
  underlying counting and completion invariant still holding. The
  census was re-pinned to these current, verified values.

Full investigation and before/after evidence are retained in this
project's internal records, not part of this public distribution.

## 10. Output locations

- Test suites write their own scratch output under a fresh temp
  directory per run (never into the repository) — `tests/build/run_tests.py`'s
  `run_example`/`run_example_smoke` helpers explicitly copy each example
  into an isolated temp copy first, so running `make test-examples` never
  modifies a committed `results.csv`/`.png` in `examples/`.
- `tests/build/run_tests.py --json <path>` writes a machine-readable
  summary (suite name, classification, status, duration) alongside the
  human-readable console output.
- Sanitizer artifacts: `build-sanitize/` (git-ignored; never committed).

### 10a. Memory requirements

Peak memory scales with device geometry (the page-level address-mapping
table's own size), not with every example uniformly. Measured directly
on this project's macOS development machine (`/usr/bin/time -l`, maximum
resident set size, heaviest configuration in each example's own sweep):

| Example | Heaviest configuration measured | Peak RSS |
|---|---|---:|
| 01-basic-nvme | QD=1024, 150,000 requests | ~2.9 GiB |
| 02-nand-technologies | QLC, cached workload | ~3.4 GiB |
| 03-one-shot-programming | one-shot=off | ~3.4 GiB |
| 07-onfi | 4 LUN/channel, SCA, QD=32 | ~3.5 GiB |
| 10-moe | `Gpu_Cache_Experts=1664` | ~3.4 GiB |
| 06-zns | zns config (small geometry) | ~47 MiB |
| 12-pslc-conventional | largest write-volume point | ~17 MiB |

Examples 01, 02, 03, 07, and 10 were independently reported to fail in a
reviewer's ~3.9GB Linux VM; these measurements are consistent with that
report — each of the five sits close enough to that ceiling that normal
OS and process overhead on top of it plausibly exhausts a ~3.9GB budget,
while examples with small toy geometries (06, 12, and most others) use
orders of magnitude less. **These are macOS measurements; no Linux
environment was available to confirm the same figures there** — do not
treat them as verified Linux numbers, only as a
same-order-of-magnitude estimate pending an actual Linux measurement.
None of these five examples' own research configurations were reduced to
fit a smaller VM — their geometries are the ones each example's own
README documents and justifies; a memory-constrained environment should
either provision more memory or accept that these five examples cannot
run there, not receive a silently weakened experiment.

## 11. Interpreting failures and skips

- **PASS** — the suite's own exit code was 0, and, for `make
  test-examples` specifically, its semantic check also passed (see §5a).
- **FAIL** — a non-zero exit code; the suite's own output (last line, or
  more via its own `--verbose`-style flags where it has one) names what
  failed.
- **SKIP** — reported by a suite internally (e.g. a missing optional
  dependency it documents) — visible in that suite's own output, not
  swallowed by the dispatcher.
- **BLOCKED** — the dispatcher's own timeout fired, or a declared
  dependency (e.g. a missing fixture file) was absent; never conflated
  with PASS.

A missing mandatory dependency is always `BLOCKED` or a non-zero exit, never
silently reported as a pass.
