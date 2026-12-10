# MQSim 2.0 User Guide

The single entry point for building, running, and configuring MQSim 2.0 and
interpreting its output. Everything below is verified against this
repository's own code and test suites, not assumed from design intent. If
something here conflicts with a narrower feature guide (linked from
`docs/FEATURES.md`) or with `docs/SUPPORT_AND_LIMITATIONS.md`, the
narrower document is the more current/authoritative one for that specific
configuration.

## 1. What MQSim 2.0 is

MQSim 2.0 is a discrete-event C++17 simulator of a modern NVMe/SATA SSD: host
interface, data cache, FTL (address mapping, GC/wear-leveling, flash block
management, transaction scheduling), and the NAND backend (channels, dies,
planes, ONFI timing). It also models enclosure/offload topologies built from
that device model — Split-FTL/HostFTL-DeviceFTL, a DPU compute-contention
model, and JBOF multi-backend-SSD arrays — and two AI-storage workload
domains (KV and MoE) on top of the same backend.

It is a research simulator, not a certified or hardware-validated storage
product. Read §9 (limitations) before drawing conclusions from any run.

**Licensing**: MIT License, see `LICENSE` at the repository root. The
original MQSim's copyright notice is preserved alongside the new
material added since. The vendored `rapidxml` library is separately
licensed by its own author; see `src/utils/rapidxml/license.txt`.

## 2. Differences from MQSim 1.0

MQSim 1.0 (FAST 2018) modeled a single-queue/multi-queue NVMe or SATA SSD
with page-level or hybrid address mapping, a shared or partitioned DRAM data
cache, and GC/wear-leveling over conventional (SLC/MLC) NAND. MQSim 2.0 adds,
on top of that same core engine:

- **Zoned Namespaces (ZNS)** and **Flexible Data Placement (FDP)** host
  interfaces.
- **ONFI 5.0/6.0 NV-LPDDR4 timing**, Conventional and SCA (Smart Command
  Addressing), alongside the legacy NVDDR2 timing path (unchanged).
- **TLC/QLC one-shot (full-sequence) programming**, collapsing the native
  multi-pass program sequence into one operation per wordline group.
- **pSLC (pseudo-SLC)**, a reserved fast-mode block pool with background
  fold-back reclamation, including FDP-aware integration.
- **Split-FTL / HostFTL-DeviceFTL**, a DPU finite-core compute-contention
  model, and **JBOF** (multi-backend-SSD) enclosures reachable over an
  NVMe-oF-style transport abstraction.
- **KV and MoE AI-workload generators** and backend models.
  **Experimental** — This capability is part of ongoing AI-workload
  modeling research and remains under active development. Its
  validation is incomplete, and its modeling assumptions and interfaces
  may evolve. It is not part of the formally qualified core feature set
  of MQSim 2.0.
- A large internal C++17 modernization (directory/namespace organization,
  ownership idioms, circular-dependency removal) described in
  `docs/ARCHITECTURE.md`.

`DataCacheManagerFlashAdvanced` and `AddressMappingUnitHybrid`, both present
in MQSim 1.0, are carried forward in source but are **decommissioned /
incomplete** respectively in MQSim 2.0 — see `docs/ARCHITECTURE.md`.
New work should not extend either.

## 3. Supported functionality

See `docs/FEATURES.md` for the feature-by-feature detail (config
parameters, supported configurations, explicitly unsupported combinations,
model assumptions, relevant statistics, runnable examples) and
`docs/SUPPORT_AND_LIMITATIONS.md` for the exact tested configuration matrix
this release's qualification evidence covers. **Do not infer support for an
untested configuration point** (an occupancy level, a GC policy, a feature
combination) from a nearby tested one — both documents are explicit about
where the tested envelope ends.

## 4. System requirements

- **OS**: developed for macOS and Linux. This release's core regression
  qualification has so far been completed on macOS only; Linux
  qualification, including the sanitizer builds described in
  `docs/BUILD_AND_TESTING.md`, is expected to work on the same
  infrastructure but has not yet been run and confirmed there — see
  `docs/SUPPORT_AND_LIMITATIONS.md` for the current status. A Windows
  build via `MQSim.sln`/`MQSim.vcxproj` (Visual Studio 2017+) is also
  provided but is not part of this release's own regression
  qualification.
- **Compiler**: a C++17 compiler. The project is built and qualified with
  `g++` (`-std=c++17 -Wall -Wextra -Wpedantic`); any compiler with
  conformant C++17 support should work.
- **Build tool**: GNU Make (the top-level `Makefile`; no CMake/Bazel/etc.
  build is provided).
- **Python 3**: only needed to run the `tests/` suites, not to build or run
  the simulator itself.

## 5. Dependencies

None external. The only third-party code is `src/utils/rapidxml`, a
header-only XML parser vendored directly into the source tree — nothing to
separately install or link. `kvgen`/`kvgen/moe` (the KV/MoE workload
generators) are first-party code included directly in this tree. There
is no package manager, no submodule, and no network access required to
build.

## 6. Build instructions

```
$ make                 # builds ./MQSim
$ make clean           # removes build/ and the MQSim binary
$ make stale-check     # verifies build artifacts match current sources (no rebuild)
```

`make` is also parallel-build-safe (`make -j4`, etc.) — object-directory
creation is correctly ordered ahead of compilation under `-j`
(`tests/build/test_build_directory_ordering.py`).

On Windows: open `MQSim.sln` in Visual Studio 2017 or later, set the
Solution Configuration to **Release**, and build.

## 7. Quickstart

```
$ make
$ ./MQSim -i ssdconfig.xml -w workload.xml
```

Both arguments are **required** and positional-by-flag — running with any
other argument count prints a usage line and exits 1; there is no
`--version`/`--help` flag beyond that usage line (the `VERSION` file is a
release-process artifact, not surfaced by the binary itself). If either XML
file does not already exist, MQSim writes out a sample file at that path
instead of running, so you can inspect/edit a real starting point rather
than writing one from scratch — this is MQSim 1.0's original behavior,
unchanged.

A successful run prints, per I/O flow, a line of the shape:

```
Flow Host.IO_Flow.Synth.No_0 - total requests generated: 1000000 total requests serviced:1000000
```

and writes a result document next to the workload file, named
`<workload_file_stem>_scenario_<N>.xml` (one per `<IO_Scenario>` in the
workload file). **Run example configurations from a scratch/output
directory, not the repository root** — several example workload files in
this repository's own root (`workload.xml`, `ssdconfig.xml`, etc.) are
tracked example fixtures, and running them in place writes their
`_scenario_1.xml` result next to them, which then shows up as an unintended
working-tree change.

For a curated, verified set of runnable configurations across every major
feature, see the [examples showcase](../examples/README.md).

## 8. Configuration and workload reference, and output interpretation

**`docs/CONFIGURATION_REFERENCE.md`** is the complete, source-derived
specification of every input XML parameter (exact name, parent element,
type, unit, default, accepted values, validation, dependencies, and
support/qualification status), and **`docs/OUTPUT_REFERENCE.md`** is the
equivalent for the result-document schema — including the one
non-obvious structural detail both documents call out explicitly: some
reporters write a named value as a genuine XML *attribute*
(`<Tag Name="value"/>`) while others write it as a *child element*
(`<Tag><Name>value</Name></Tag>`), and the two require different
XPath/parsing code. This repository's `README.md` also retains its own
original MQSim 1.0 parameter/output list, still accurate for what it
covers but less complete than the two reference documents above. For
parameters specific to one feature (ZNS, FDP, pSLC, ONFI 5/6, DPU/
Split-FTL, KV/MoE), see also the per-feature sections in
`docs/FEATURES.md` and each feature's own dedicated guide where one
exists (e.g. `docs/feature-guides/ONFI.md`).

Every result document also carries a `Physical_Configuration_Provenance`
element (and, where relevant, a feature-specific provenance element such as
`pSLC_Configuration_Provenance`) recording the exact resolved physical
configuration a run used — read this before comparing two runs' statistics,
since it is the authoritative record of what was actually simulated.

See `examples/` for fourteen complete, verified-runnable configurations
— one per major feature area, plus four research-inspired case studies —
each with the exact command and the actual output it produces.

## 9. Known limitations

A new user should read this before relying on a GC-heavy, high-occupancy,
or multi-feature run. Full detail, evidence, and workarounds:
`docs/SUPPORT_AND_LIMITATIONS.md`. In summary:

- ZNS and pSLC together are **unsupported** (not validated in combination).
- FDP and pSLC together are supported **only** in the FDP-aware pSLC
  integration's own tested envelope (initial per-RUH isolation); broader
  combinations are unsupported — see `docs/feature-guides/PSLC.md`.
- FDP support covers a **single Reclaim Group/Reclaim Unit Handle set per
  device** in this release's tested scope, not an exhaustive multi-RG
  matrix.
- `pSLC_Idle_Fold_Enabled` is **parsed but has no effect** — only
  occupancy-crossing-the-high-watermark triggers pSLC reclamation today;
  there is no idle-time background fold-back mechanism yet.
- The pSLC pool is a **fixed physical partition** sized at configuration
  time, not dynamically resized at runtime.
- FDP's elastic Reclaim Unit Handle ownership changes **which** physical
  blocks back a RUH, not the device's maximum logical address space.
- pSLC-mode writes **bypass** native one-shot (full-sequence) program
  assembly entirely (pSLC is single-bit-per-cell, so there is no multi-pass
  sequence to collapse); only native-mode writes that fold back out of pSLC
  use native one-shot programming semantics where enabled.
- `Data_Cache_Capacity=0` is now **conditionally valid**: accepted when
  every stream's `Device_Level_Data_Caching_Mode=TURNED_OFF`, rejected
  with a named diagnostic if any stream is `WRITE_CACHE` and the
  resulting cache (or, under `EQUAL_PARTITIONING`, any one stream's
  share of it) would have zero usable pages. Previously, a zero/near-zero
  capacity with an active `WRITE_CACHE` stream deadlocked the entire
  device at the host-interface fetch gate, not only the unused cache.
  DRAM timing fields (`Data_Cache_DRAM_Row_Size`, `..._Data_Rate`,
  `..._Data_Busrt_Size`) and the dirty-writeback watermarks
  (`..._High_Watermark`/`..._Low_Watermark`) are likewise now validated
  at parse time instead of being able to silently produce a
  divide-by-zero, an undefined floating-point-to-integer cast, or an
  incoherent writeback hysteresis band. See
  `docs/CONFIGURATION_REFERENCE.md`'s "Data cache" section for the exact
  rules.
- A `WRITE_CACHE` stream's deallocate (TRIM) of an LPA whose only
  resident copy is a dirty, not-yet-destaged cache entry is **observed
  to be a silent no-op** at the cache level: a read before eviction
  returns the stale cached data unchanged, and that data is later
  physically written back exactly as if the deallocate had never been
  issued. `TURNED_OFF` streams are unaffected. See
  `docs/SUPPORT_AND_LIMITATIONS.md` item 12 for the measured
  reproduction and its exact scope.
- All six `GC_Block_Selection_Policy` values (`RGA`, `GREEDY`, `RANDOM`,
  `RANDOM_P`, `RANDOM_PP`, `FIFO`) remain **selectable** — this is a
  deliberate release decision, not an oversight. Only `RGA` has
  comparative correctness/liveness/performance qualification in this
  release; the other five are accepted and implemented but their
  deeper qualification is explicitly deferred — see
  `docs/SUPPORT_AND_LIMITATIONS.md`.
- `Address_Mapping=HYBRID` is **rejected** with a clear diagnostic
  (`AddressMappingUnitHybrid` is incomplete) — only `PAGE_LEVEL` is
  supported.
- `Caching_Mechanism=ADVANCED` (`DataCacheManagerFlashAdvanced`) is
  **retired** and now rejected with a clear diagnostic; `SIMPLE` is the
  only supported mechanism and is now also the default an *omitted*
  `Caching_Mechanism` element resolves to. **Compatibility note**: a
  configuration that previously omitted `Caching_Mechanism` entirely,
  relying on the old implicit `ADVANCED` default, now runs with
  `SIMPLE` instead — state `Caching_Mechanism` explicitly if you need
  to be certain which mechanism a configuration selects.

## 10. Running the test suites

```
$ make -k -C tests/unit check-linked       # fast, compile-only + linked unit tests
$ python3 tests/nvme/run_tests.py
$ python3 tests/zns/run_tests.py
$ python3 tests/storage/test_fdp_preconditioning.py
$ python3 tests/storage/test_jbof_splitftl_parity.py
$ python3 tests/kv/run_tests.py
$ python3 tests/moe/run_tests.py
$ make stale-check
```

Each `tests/<area>/` directory under `tests/build`, `tests/storage`,
`tests/nvme`, `tests/zns`, `tests/kv`, `tests/moe`, and `tests/unit` is
independently runnable; there is no single top-level "run everything"
script, by design (regression sets are large and feature-scoped). A
handful of tests have known,
root-caused, non-blocking failures; see `docs/SUPPORT_AND_LIMITATIONS.md`
before treating any single red result as a new regression.

## 11. Troubleshooting

- **"Wrong input parameters!"** — MQSim requires exactly two arguments,
  `-i <config-file>` and `-w <workload-file>`; it does not matter which
  one you pass first, but both must be present or the run refuses to
  start. See §7.
- **A run exits non-zero with `ERROR: Simulation reached a quiescent
  state ...`** — this is MQSim correctly detecting that it cannot make
  further progress with outstanding unresolved requests (a genuine
  liveness limit under some GC configurations, not a silent failure); see
  `docs/SUPPORT_AND_LIMITATIONS.md`.
- **A workload/config XML you pointed at doesn't exist** — MQSim writes a
  sample file at that path instead of running; re-run once you've reviewed
  or edited it.
- **An example run left a modified/untracked `*_scenario_1.xml` file in
  your working tree** — that is the result document; run examples from a
  scratch directory to avoid this (see §7).
- **Build fails after switching branches/checkouts** — run `make clean`
  then `make`; `make stale-check` will tell you if the existing `build/`
  tree is already inconsistent with current sources without rebuilding.

## 12. Release notes

See `CHANGELOG.md` for what changed in this
stable release (including relative to `2.0.0-beta.1`) and the current
licensing status.

## 13. For contributors

If you are modifying MQSim 2.0 itself rather than just configuring and
running it: read `docs/ARCHITECTURE.md` (the as-built architecture) and
`CONTRIBUTING.md` (naming/style conventions, including the C++17
modernization patterns, plus component boundaries, event-ownership, and
transaction-lifetime rules). Add
new tests under the `tests/` subdirectory matching the feature area you
touched (see §10) and new feature documentation under `docs/FEATURES.md`
plus a dedicated guide if the feature is substantial, following the
pattern of `docs/feature-guides/`.
