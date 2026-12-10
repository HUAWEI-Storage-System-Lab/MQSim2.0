# Cross-platform RNG portability diagnostic

**This specific hypothesis was later substantially weakened by an actual
paired Linux run** (see `docs/CROSS_PLATFORM_RNG_INVESTIGATION.md`). The
investigation continued with `execution_order_diagnostic.cpp`
(`EXECUTION_ORDER_README.md`, same directory) and
`docs/CROSS_PLATFORM_EXECUTION_ORDER_INVESTIGATION.md` -- read that
follow-up first if you are trying to reproduce or help resolve the
reviewer's reported differences; this page is retained as the original,
now-largely-ruled-out investigation's own record.

`random_portability_diagnostic.cpp` is a standalone, lightweight tool for
the specific question raised by an independent reviewer's Linux execution
of MQSim: does `Utils::CMRRandomGenerator` (`std::mt19937_64` feeding
`std::uniform_real_distribution<double>`, the engine every simulated
random draw in MQSim goes through) produce the same values on Linux
(libstdc++) as on macOS (libc++)?

It is not a pass/fail test — it prints raw values in a form two runs on
different platforms can be `diff`'d directly. It compiles against the
real, unmodified `Utils::CMRRandomGenerator` (not a reimplementation), so
it can never silently drift from what the simulator actually does.

## Running it

```
g++ -std=c++17 -I ../../../src/utils \
  random_portability_diagnostic.cpp ../../../src/utils/CMRRandomGenerator.cpp \
  -o /tmp/random_diag
/tmp/random_diag > my_output.txt
```

Record the compiler and standard-library version alongside the output —
the program does not inspect its own toolchain.

## What it reports, in four independently-comparable sections

- **A.** Raw `std::mt19937_64` outputs (hex), per representative seed —
  isolates the engine itself, with no distribution/conversion involved.
- **B.** `CMRRandomGenerator::NextDouble()`'s actual values, printed both
  as a round-trip-exact decimal (`%.17g`) and as the double's own exact
  64-bit IEEE-754 bit pattern (via `memcpy`, never a `reinterpret_cast`/
  union, so the diagnostic's own printing is itself standard-defined on
  both platforms).
- **C.** An independent reconstruction of the single-engine-draw
  canonical-double formula (`(double)raw / 2^64`), checked bit-for-bit
  against the real `NextDouble()` value for every draw. A match is
  direct, empirical proof of how many engine draws one `NextDouble()`
  call actually consumed on that build, without relying on any assumed
  knowledge of the standard library's internals.
- **D.** `Advance(K)` vs. manual `engine.discard(K)` vs. consuming `K`
  values one at a time via `NextDouble()` — whether all three agree, per
  seed.

Representative seeds: the existing unit test's own set
(`tests/unit/test_random_generator_seed.cpp`: 1, 2, 3, 5, 7, 99, 123, -7),
plus the actual base seeds Examples 05 and 06 configure (321, 6533,
9001), plus a short consecutive run from 321 — the simulator hands out
consecutive seeds in real use (`DeviceParameterSet::Seed++` per device,
`seed++` per generator inside one synthetic flow), so adjacent-seed
behavior here is representative of real usage, not an abstract property.

## Interpreting a diff between two platforms' output

- **Section A differs**: the raw `mt19937_64` engine itself disagrees —
  this would be a standard-library (or, in principle, a 32-vs-64-bit
  `size_t`/word-size) engine-implementation difference, upstream of
  anything `CMRRandomGenerator` or MQSim does. Not expected: `mt19937_64`
  is a textbook algorithm the standard pins exactly (seed-to-state
  mapping and generation formula are both normative), but confirm here
  rather than assume.
- **Section A matches, Section B differs**: the engine agrees but the
  canonical-double conversion (`std::uniform_real_distribution<double>`'s
  own algorithm) disagrees between libc++ and libstdc++ — this is the
  reviewer's own hypothesis, and this is where to look next (see
  `docs/CROSS_PLATFORM_RNG_INVESTIGATION.md` for the
  macOS-side source analysis of exactly what libc++ does here).
- **Section C says "DOES NOT MATCH" on one platform**: that platform's
  `uniform_real_distribution<double>` over `mt19937_64` consumes a
  different number of draws per value than the single-draw formula
  predicts (i.e., not `k=1`) — a distinct failure mode from a same-k,
  different-formula divergence, and it would also make the existing
  `tests/unit/test_random_generator_seed.cpp`'s own
  "this library's uniform_real_distribution<double> consumes one engine
  draw per value" assertion fail on that platform, which is worth
  checking too.
- **Section D differs**: `Advance`/`discard`/consume-by-value disagree
  with each other on a given platform — same underlying question as
  Section C, from the angle MQSim's own preconditioning/seek-ahead logic
  actually uses.

## Baseline

`random_portability_diagnostic.macos_baseline.txt` is this tool's actual
output from this repository's own reference macOS build (Apple clang
15.0.0, libc++ 17.0.6, arm64 — see the file's own header). Run the same
compile command on Linux and `diff` the two files directly.
