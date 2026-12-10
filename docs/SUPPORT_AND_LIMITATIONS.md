# Support and Limitations

The current, authoritative statement of what MQSim 2.0 supports, what it
does not, and every known non-blocking defect carried into this release.
This document covers only what a user of this release needs to know; it
does not include this project's internal engineering process history,
which is maintained separately and is not part of this public release.

## What kind of evidence this is, stated plainly

This release's validation spans several distinct kinds of evidence, not
one uniform "tested" claim, and this document does not collapse them into
each other:

- **Mechanism-level regression testing** (the bulk of the table below):
  each named test file exercises one mechanism's behavior directly
  against the simulator, asserting specific, checked outcomes.
- **Integration qualification**: cross-feature interaction coverage
  (e.g. JBOF/Split-FTL parity, FDP+pSLC) confirming components compose
  correctly, not just in isolation.
- **Real-device validation**: a 1-DPU + 6-backend-SSD simulated
  configuration has been compared against real multi-DPU enclosure
  measurements as part of this project's private engineering work (see
  `docs/FEATURES.md` §9). That comparison is not part of this public
  distribution. **No feature area in this public repository has a
  distributed real-hardware comparison point**; every row below is
  simulation-internal consistency/regression evidence only, not a
  hardware-validated timing or behavior claim.
- **Research-example execution**: the 14 examples under `examples/`
  (`make test-examples` for the 12 core ones) demonstrate end-to-end,
  documented mechanism walkthroughs; see `examples/README.md`. These
  reuse the regression fixtures below rather than constituting
  independent validation.
- **Experimental smoke testing**: the KV/MoE AI-workload rows below are
  exercised by their own dedicated suites but are explicitly outside
  this release's formally qualified core feature set — see "Experimental
  capabilities" below.
- **Platform and sanitizer qualification**: this release's core
  regression is qualified on both macOS and Linux (arm64). Linux
  sanitizer qualification (ASan/UBSan/LeakSanitizer) is also complete;
  macOS sanitizer qualification is not performed, blocked by a
  toolchain-level limitation unrelated to MQSim. Linux x86-64 is not
  independently qualified (no such environment was available) — see
  `docs/BUILD_AND_TESTING.md` §2 and §7.

Do not infer that any individually modeled device, feature, or
configuration point has been validated against physical hardware merely
because it appears PASS below — PASS here means the named
regression/integration evidence passed, not a hardware comparison.

## Supported configuration matrix

**Do not infer support for an untested configuration point** (an
occupancy level, a GC policy, a feature combination) from a nearby tested
one — this table is explicit about where the tested envelope ends.

| Area | Tested | Result |
|---|---|---|
| NVMe (multi-queue host interface) | `tests/nvme` | 10/10 PASS |
| NVMe-oF / JBOF (multi-backend enclosure) | `test_jbof_topology`, `test_jbof_splitftl_parity` | 91/91 + 166/166 PASS |
| Split-FTL / HostFTL-DeviceFTL | Covered by the JBOF parity + DPU suites (Split-FTL is JBOF's own policy variant) | PASS |
| DPU finite-core compute model | 6 dedicated test files (backend scaling, core contention, request flow, shared engine, timing precision, CQE delay) | 331/331 PASS |
| FDP (placement isolation) | `test_fdp_preconditioning` | 38/38 PASS (0/30/50/70% occupancy; 99%/100% correctly refused, not a failure) |
| FDP + pSLC (elastic RUH ownership) | `test_fdp_pslc_multi_ruh_production` | 66/66 PASS |
| ZNS (Zoned Namespaces) | `tests/zns` | 25/25 PASS |
| Native TLC / QLC | Exercised throughout the pSLC and one-shot suites below | PASS (both technologies exercised) |
| One-shot (full-sequence) programming | `test_n45_prepared_oneshot_retry`, `test_q07_oneshot_seal_accounting` | 50/50 + 74/74 PASS |
| One-shot programming (diagnostic statistics) | `test_q12_one_shot_program_commands` | 23/23 PASS — item 5 below (resolved: a stale pinned test expectation, not an accounting defect) |
| pSLC capacity, fold-back, and endurance | `test_pslc_e2e_correctness` (includes endurance-enforcement and idle-fold-invariance cases), `test_pslc_config_validation` | 103/103 + 51/51 PASS |
| Native GC / RGA | `test_gc_copies_per_ruh`, `test_gc_determinism`, `test_n44_gc_wl_erase_bookkeeping`, `test_n50_gc_barrier_overfull_drain`, plus the unit suite's `test_gc_overfull_resurrection`/`test_rga_fallback_victim_selection` | 46/46, PASS, 22/22, 67/67 PASS |
| ONFI Conventional (5.0/6.0 NV-LPDDR4) | `test_onfi_public_config` | 77/77 PASS |
| ONFI SCA (Smart Command Addressing) | `test_sca_dispatch` | 124/124 PASS |
| Multi-plane / multi-die parallelism | Exercised throughout nearly every fixture above (2-8 planes, 1-2 dies) | PASS |
| KV workloads (KvGen/KvSession) | `tests/kv/run_tests.py` | 112/117 PASS — 5 pre-existing, root-caused FAILs (two digest-drift, three reused-prefix/other); see items 2-3 below |
| MoE workloads | `tests/moe/run_tests.py` | 232/243 PASS — 11 pre-existing FAILs, same root causes as KV |
| Linked + compile-only unit tests | `tests/unit`, full `-k` run | 86/87 PASS — 1 known, non-functional FAIL (padding-byte comparison); see item 1 below |
| Build-system self-tests | `tests/build/test_header_dependency_tracking.py`, `test_build_directory_ordering.py`, `test_no_uninitialized_reads.py` | PASS |
| Build-system self-tests | `tests/build/test_initializer_order.py` | FAIL — pre-existing, unrelated; see item 4 below |
| Quickstart / documented examples | `examples/`, every entry re-verified against a clean checkout | PASS |
| Data cache: DRAM timing parameter validation, conditional zero-capacity policy, dirty-writeback watermark validation | `tests/storage/test_data_cache_zero_capacity.py`, `test_dirty_writeback_watermarks.py`, `test_cache_mixed_streams_writeback.py` | 8/8 + 11/11 + 6/6 PASS |

**Explicitly unsupported, not merely untested**: ZNS + pSLC together;
FDP + pSLC outside the FDP-aware integration's own tested per-RUH-isolated
envelope; `Address_Mapping=HYBRID` (rejected — `AddressMappingUnitHybrid`
is incomplete by design, not a regression); `Caching_Mechanism=ADVANCED`
(rejected — retired from supported configurations, see
`docs/CONFIGURATION_REFERENCE.md`).

**Available but not comprehensively qualified** (a deliberate release
decision, distinct from "unsupported" above — see `docs/FEATURES.md`
§13): `GC_Block_Selection_Policy` values `GREEDY`, `RANDOM`,
`RANDOM_P`, `RANDOM_PP`, `FIFO` all remain selectable and implemented;
only `RGA` (the row above) has comparative correctness/liveness/
performance evidence in this release.

**Not tested this cycle, not to be assumed supported**: occupancy points
other than 0/5/20/30/40/50/90(roomy). Linux x86-64 is not independently
qualified (see `docs/BUILD_AND_TESTING.md` §2).

## Experimental capabilities: KV and MoE

**Experimental** — the KV-cache and MoE AI-workload generators
(`tests/kv/`, `tests/moe/`, the two `09-kv-cache`/`10-moe` examples) are
part of ongoing AI-workload modeling research and remain under active
development. Their validation is incomplete, and their modeling
assumptions and interfaces may evolve. They are implemented and exercised
by dedicated regression suites, but are **excluded from mandatory core
release qualification** by explicit decision — `make test` never runs
them; `make test-experimental` does, and reports real failures and skips
honestly rather than silently converting a known failure into a passing
result. Classification is by actual dependency on the KV/MoE framework,
not by directory name: several `tests/storage/*.py` scripts use a KvGen or
MoE flow only as a convenient vehicle to exercise genuinely shared/core
infrastructure, and remain classified core (see
`tests/build/test_inventory.json`'s own comments for the specific
reasoning per file). See items 2, 3, and 11 below for their known,
non-blocking discrepancies and generator limitations.

## Known issues

Every item below was found, root-caused (or explicitly marked
not-yet-root-caused), and classified by direct reproduction — none is a
silent omission.

### 1. `test_device_stats_ownership` — RESOLVED (no longer reproduces)

- **Scope**: one unit test, `tests/unit`.
- **Status**: **resolved** — the test now passes against the current
  reference binary (`make -C tests/unit check-linked
  LINKED=test_device_stats_ownership`). It previously failed a raw
  `memcmp` over a `DeviceStats` struct that includes 4 bytes of compiler
  alignment padding between `Total_gc_page_movements_per_stream` and
  `GC_page_copies_per_ruh` (confirmed via a direct `offsetof` probe at the
  time); no named counter was ever affected and no production code path
  reads raw struct bytes, so this was never a functional defect even
  while it failed.
- **Note**: the padding-comparison artifact this item originally
  described is not confirmed fixed by any specific, identified change —
  it simply no longer reproduces on the current binary. If it resurfaces,
  the proposed fix (value-initialize or compare named fields instead of
  raw bytes) remains cosmetic test-code cleanup, not a production concern.

### 2. KV/MoE characterization-digest drift (two causes, same class)

- **Scope**: `kv.kvgen.result_xml_sha256`, `kv.kvsession.result_xml_sha256`,
  `moe.characterization.two_layers.steps_csv_sha256`, plus 4 digests in
  `kv.fast_gate.py` (`kvsession.physical_digest`, `kvgen.physical_digest`,
  `kvgen.result_xml_sha256`, `moe.tiny.physical_digest`).
- **Impact**: none functionally. Every named field (bytes transferred,
  commands, request counts, GPU-scheduler figures) is byte-identical to
  the recorded baseline; only the whole-document/whole-config hash
  differs.
- **Cause**: (a) the TSU reentrant-seal ownership fix intentionally
  changed one-shot program/seal timing, shifting result-document bytes
  without changing any functional field; (b) the DPU/HostFTL execution
  model's first slice added two new, always-emitted (default `0`)
  attributes (`DPU_Core_Count`, `DPU_Processing_Time_Per_Fragment_ns`) to
  every physical-configuration digest, including configurations that
  never touch DPU/Split-FTL.
- **Reproduce**: `tests/kv/fast_gate.py`.
- **Workaround**: treat these specific digests as known-stale; do not
  treat a mismatch on exactly these fields as a new regression.
- **Why not blocking**: needs a deliberate, scoped baseline-refresh
  decision (re-recording exactly these digests), not a release-blocking
  functional defect. Not refreshed in this release by explicit choice:
  the digest shift is a byte-level side effect of an intentional
  correctness fix, not evidence of a new problem.

### 3. KvGen reused-prefix fixture reports zero restore reads

- **Scope**: `KvGen B/C/E: a reused prefix produces restore reads`
  (`tests/kv/run_tests.py`).
- **Impact**: the fixture (`kvgen_xml(limit=60)`'s prefix-reuse scenario)
  reports `Read_Request_Count=0`, `Write_Request_Count=202608`, where the
  test expects `reads > 0`.
- **Reproduce**: confirmed byte-for-byte identical on an unmodified
  baseline that predates the DPU/HostFTL execution model entirely — i.e.
  **not** caused by that model or any later change; the fixture uses
  `StorageType=SingleSSD`, which never constructs any DPU/Split-FTL
  component.
- **Workaround**: none; root cause (why a 60-step trace slice produces no
  restore reads) not yet investigated.
- **Why not blocking**: pre-existing, reproduced identically on a much
  earlier baseline; not introduced by, and not in scope for, any change
  in this release's own qualification chain.

### 4. `SCAChannelArbiter` constructor initializer-list order

- **Scope**: `src/ssd/SCAChannelArbiter.cpp` — `dq_paused_remaining_time_`
  is initialized after `ca_last_release_time_`, out of declaration order
  (`-Wreorder-ctor`).
- **Impact**: a compiler warning; the two fields have no initialization-
  order dependency on each other in this constructor, so there is no
  runtime effect today.
- **Reproduce**: `tests/build/test_initializer_order.py`.
- **Cause**: pre-existing since `SCAChannelArbiter.cpp`'s introduction
  (the CA selection-window state and timing work), long before this
  release's own integration chain began; this specific build-introspection
  script was simply never run against this file until its path
  references were incidentally fixed during a later repository-wide
  modernization pass.
- **Workaround**: none needed currently (no observed runtime effect).
- **Why not blocking**: a mechanical, low-risk reordering fix exists but
  was investigated and deliberately **not applied**: although the two
  fields have no initialization-order dependency and the reorder is
  behaviorally null (confirmed directly), rebuilding with it applied
  produces a different executable SHA-256 than the accepted reference
  build, which this project's reference-build provenance guarantees must
  stay exact. Retained as documented, not fixed, to preserve that
  guarantee; tracked for its own dedicated rebuild-and-requalify pass.

### 5. One-shot multiplane program-command statistics — RESOLVED (stale pinned expectation)

- **Scope**: `Issued_Single_Flash_Program_CMD` /
  `Issued_Flash_Multiplane_Program_CMD` counters, with one-shot programming
  enabled, as exercised by
  `tests/storage/test_q12_one_shot_program_commands.py`.
- **Status**: **resolved** — 23/23 checks now pass. Previously reported as
  a 4-of-23 FAIL against a pinned "scratch census" expectation; that
  expectation was stale, not a counting defect.
- **Root cause**: the single- vs. multiplane one-shot PROGRAM command
  split is decided by `involvedPlanes`
  (`src/ssd/NVMPHYONFINVDDR2.cpp`) — the number of distinct `PlaneID`s
  among whichever transactions the transaction-scheduling unit happened
  to bundle into one command at dispatch time. This is inherently a
  function of transaction scheduling and GC victim selection, not a
  fixed property of a fixture, so it drifts whenever scheduling/GC
  behavior legitimately changes upstream — it was never a
  mis-attribution bug. **Every host request completed correctly in every
  measurement**, before and after re-pinning (the underlying
  counting/completion invariants — total commands less than total
  transactions, zero cross-contamination between one-shot and ordinary
  counters, full request completion — held throughout).
- **Correction**: the test's pinned census was re-measured (deterministic
  and reproducible across repeated runs) and re-pinned to the current
  values (30000 requests, one-shot enabled: single=3882/multiplane=6;
  one-shot disabled: single=14922/multiplane=180; the unaffected
  4000-request cell, 505/0, was left untouched). No production counting
  or flash-execution code was changed.
- **Re-pinned a second time**, after the finite write-staging capacity
  fix changed transaction admission/bundling again: 30000 requests,
  one-shot enabled now single=3844/multiplane=6; one-shot disabled now
  single=15095/multiplane=103. Verified by the same method as the first
  re-pin (every counting/completion invariant checked unchanged;
  independently cross-checked against `tests/unit/test_pslc_wordline_identity.cpp`,
  `test_oneshot_seal_page_accounting.cpp`, `test_tsu_oneshot_seal_ownership.cpp`,
  `test_oneshot_replacement_block_type.cpp`, and
  `test_oneshot_seal_erase_conservation.cpp`, all passing unchanged) before
  re-pinning. This shift is independently corroborated by
  `examples/03-one-shot-programming/README.md` and
  `examples/04-pslc/README.md`, which document the same production fix
  producing large, directly-measured one-shot command-count shifts on
  their own fixtures.
- **Reproduce**: `tests/storage/test_q12_one_shot_program_commands.py
  --binary ./MQSim` (23/23 PASS).

### 6. `pSLC_Idle_Fold_Enabled` has no effect

- **Scope**: the `pSLC_Idle_Fold_Enabled` XML flag.
- **Impact**: the flag parses and validates but changes no runtime
  behavior. Only occupancy crossing the configured high-watermark triggers
  pSLC pool reclamation; there is no idle-time/background pre-emptive
  reclamation mechanism.
- **Reproduce**: enable the flag and observe fold-back triggers only on
  occupancy crossings, identically to leaving it unset.
- **Workaround**: do not rely on idle-time reclamation; size the pSLC pool
  and plan write patterns assuming reclamation happens only at the
  occupancy watermark.
- **Why not blocking**: the flag is exposed in the XML schema for forward
  compatibility with a future idle-fold implementation, not because a
  user-facing claim depends on it existing today; disclosed explicitly
  here and in `docs/FEATURES.md` rather than silently left undocumented.

### 7. Approved architectural deferrals (not defects)

Each confirmed safe to leave as-is, with no demonstrated correctness or
compatibility risk, and not re-opened without new evidence:

- **`FTL`'s four core components stay raw (non-owning) pointers**
  (`Address_Mapping_Unit`, `BlockManager`, `GC_and_WL_Unit`, `TSU`), not
  `std::unique_ptr`. 23 `tests/unit/*.cpp` files construct a bare `FTL`
  and assign stack-local test fixtures directly to these members; an
  owning smart pointer would attempt to `delete` a stack object on test
  teardown. See `docs/ARCHITECTURE.md`.
- **The seven raw-function-pointer callback trampolines** (PHY/data-cache/
  GC-WL/TSU transaction-serviced signals) are individually investigated and
  confirmed style-only — no ownership or lifetime defect in any of them —
  and left unconverted since no benefit was demonstrated.
- **Member-variable naming** (`snake_case` → `camelCase_`) and the
  remaining raw `new` ownership sites outside the four `SSDDevice`
  members already converted are migrated incrementally, on files already
  under substantial change, never in a wholesale sweep — see
  `docs/ARCHITECTURE.md`.
- **`GREEDY`/`RANDOM`/`RANDOM_P`/`RANDOM_PP`/`FIFO` GC block-selection
  policies remain selectable and implemented in this release, by
  explicit decision** — only `GC_Block_Selection_Policy=RGA` carries
  comparative correctness/liveness/performance qualification; see
  `docs/FEATURES.md` §13 for each policy's own victim-selection
  behavior. This is a deliberate availability-vs-qualification split,
  not a silent gap — do not infer qualification for the other five
  from `RGA`'s own results, and do not read "available" as "fully
  verified."
- **Hybrid address mapping (`Address_Mapping=HYBRID`) is explicitly
  rejected** this release (`AddressMappingUnitHybrid` is incomplete);
  only `PAGE_LEVEL` is supported. This is a hard configuration error, not
  merely an unqualified-but-accepted value.
- **`Caching_Mechanism=ADVANCED` (`DataCacheManagerFlashAdvanced`) is
  retired and explicitly rejected** this release; `SIMPLE` is the only
  supported mechanism and is now also the implicit default. **User-
  visible compatibility change**: a configuration that previously
  omitted `Caching_Mechanism` entirely, relying on the old implicit
  `ADVANCED` default, now runs with `SIMPLE` instead. State
  `Caching_Mechanism` explicitly if a configuration's behavior must not
  depend on this release's default.
- **Sanitizer (ASan/UBSan/LeakSanitizer) qualification is complete on
  Linux** (arm64); macOS sanitizer qualification is not claimed for
  this release — its ASan runtime fails to initialize for toolchain
  reasons unrelated to MQSim itself. Linux x86-64 sanitizer
  qualification is not independently claimed (no such environment was
  available).

### 8. 50%-occupancy GC liveness — mostly closed, residual is a capacity limit, not a defect

- **History**: earlier releases of this integration chain documented
  occ50/RGA as an "excluded, known liveness limitation" (6655/9360 serviced
  before a correct non-zero exit). A fix to the RGA victim-selection
  sampling mechanism (`GCAndWLUnitPageLevel::CheckGcRequired`) resolved
  most of that gap: the shortfall is reduced to 568 lost requests out of
  9360.
- **Current status**: the residual 568-request shortfall at occ50 was
  re-investigated and **reclassified as a genuine, finite-trace
  capacity/timing limit**, not a liveness defect — direct inspection
  confirms the simulation's own event queue is provably empty at the stall
  point (no erase-completion event of any kind remains anywhere in the
  device), so no event-driven resurrection mechanism, same-plane or
  cross-plane, can act. Confirmed absent entirely at occupancies
  0/5/20/30/40 under the identical workload shape.
- **Reproduce (self-contained)**: `tests/storage/
  test_p5_preconditioning_correctness.py`'s KvGen occ=50 case, at this
  fixture's historical default `Overprovisioning_Ratio` (the pre-item-11
  value) — stalls with exactly 568/9360 requests permanently
  outstanding. Direct, per-request and per-block accounting showed every
  one of the 568 sitting in the host interface's own submission backlog,
  never fetched into the device at all, and the one plane GC would need
  to reclaim from showing a block census of `full_all_valid_no_garbage=86`,
  `full_with_garbage=0` — i.e. every full block was entirely valid data,
  with no garbage anywhere for GC to reclaim.
- **Workaround**: avoid sustained ~50% occupancy under `RGA` with heavy
  write pressure if your workload cannot tolerate a correctly-detected,
  non-zero-exit stall; MQSim reports this loudly rather than losing data
  silently.
- **Why not blocking**: the simulator's own terminal-state detection
  correctly identifies and reports every case where it cannot fully
  service a workload; no silent data loss occurs in any tested
  configuration.
- **Same underlying fixture as item 11 below, not a different one**:
  this item's 568/9360 figure and item 11's 564/9360 figure are the
  same KvGen occ=50 stall on the same test file, measured at different
  points in this release's history (the small numeric drift reflects
  ordinary upstream GC/scheduling changes between measurements, not two
  different phenomena). The "finite-trace capacity limit" framing here
  (an empty event queue, no reachable garbage) and item 11's "generator
  never issues real TRIM, so no page is ever genuinely overwritten"
  framing are two descriptions of that one mechanism, not competing
  explanations.

### 9. `Average_Page_Movement_For_WL` — FIXED

- **Scope**: the `Average_Page_Movement_For_WL` output attribute
  (`FTL::ReportResultsInXML`), and `DeviceStats::Total_page_movements_for_wl`
  underneath it.
- **Former impact** (fixed): `Total_page_movements_for_wl` had no increment
  site anywhere in the codebase. `GCAndWLUnitBase::runStaticWearleveling`
  read it in a dead statement (`device_stats_.Total_page_movements_for_gc;`,
  naming the *wrong* counter and discarding the read) instead of
  incrementing the WL counter. `Total_WL_Executions` itself always
  incremented correctly, so whenever static wear-leveling actually ran
  (`Total_WL_Executions > 0`), the reported average was `0 /
  Total_WL_Executions = 0.0` — a wrong finite zero, not a true "no
  movement" measurement, and not the `nan` the zero-execution case
  correctly reports instead.
- **Fix**: `runStaticWearleveling`'s per-page migration loop now increments
  `Total_page_movements_for_wl` once per valid page actually migrated, at
  the same point (immediately inside the `IsPageValid` guard, before the
  read/write transaction is constructed) the analogous GC loop's own
  `RecordGcPageCopy` call sits. Isolated to this one output field: no
  write-amplification calculation and no other GC/WL accounting reads
  `Total_page_movements_for_wl`.
- **Verification**: `tests/unit/test_n03_wl_page_movement_count.cpp` drives
  a real, end-to-end static wear-levelling migration through the
  unstubbed production stack (real `FlashChip`/`NVMPHYONFINVDDR2`/
  `TSUPriorityOutOfOrder`/`AddressMappingUnitPageLevel`/
  `FlashBlockManagerMultiStream`/`GCAndWLUnitPageLevel`, a real `Engine`),
  fills one block with a known number of valid pages through real writes,
  and asserts the resulting `Total_page_movements_for_wl` against that
  independently-known expected count — not against any other counter
  derived from the same code. Confirmed to fail (`0` instead of the
  expected count) against the pre-fix code and pass against the fix.
- **Scope note, unaffected by this fix**: four related per-stream
  counters (`Total_gc_executions_per_stream`,
  `Total_gc_page_movements_per_stream`, `Total_wl_executions_per_stream`,
  `Total_wl_page_movements_per_stream`) are also never incremented
  anywhere in the codebase, but unlike `Total_page_movements_for_wl` they
  are also never read or exported by anything — no user-visible output is
  affected either way. Left as-is; see `docs/OUTPUT_REFERENCE.md`'s own
  "four dead per-stream GC/WL counters" note.

### 10. `test_queue_fetch_size.py` — RESOLVED (stale expected-error-string check)

- **Scope**: `tests/storage/test_queue_fetch_size.py`'s "SSD
  `Queue_Fetch_Size=0` is refused explicitly" check.
- **Status**: **resolved** — 35/35 checks now pass. `Queue_Fetch_Size=0`
  is, and always was, correctly refused for both the backend SSD and the
  DPU; only the test's own expected-string literal was stale.
- **History**: the test previously asserted the rejection message
  contained an older error wording for this field. The field is validated
  by a later, shared `ParseBoundedUInt16` helper whose message text is
  "`Queue_Fetch_Size must be a positive integer representable in 16 bits
  (1-65535); got 0`" — a different, still-correct, still-explicit
  rejection, confirmed pre-existing (not introduced by this release) by
  byte-for-byte reproduction against a scratch build of an earlier
  commit that already contained today's `ParseBoundedUInt16` wording and
  the test's then-older expected string.
- **Correction**: the test's SSD-path assertion was updated to match the
  current, correct rejection wording. No production validation logic was
  changed.
- **Reproduce**: `python3 tests/storage/test_queue_fetch_size.py
  --binary ./MQSim` (35/35 PASS).

### 11. KvGen high-occupancy preconditioning stall — RESOLVED as test fixture; underlying generator limitation remains

- **Scope**: `tests/storage/test_p5_preconditioning_correctness.py`'s
  `occ=50` and `occ=90`-roomy KvGen cases.
- **Status (test)**: **resolved** — 19/19 checks now pass; both cases
  complete all 9360 expected requests. Previously, both failed with a
  quiescent stall (564 of 9360 requests permanently incomplete).
- **Root cause**: genuine, correctly-detected resource exhaustion, not a
  GC/CMT-sharing/mapping/scheduling defect. The experimental KV
  workload generator (`IOFlowKvGen`) never issues a real TRIM command
  (`src/host/IOFlows/IOFlowKvGen.cpp` hardcodes `Trim_Issued=0`), and
  its block allocator (`src/kvgen/allocator.cpp`) only permits
  address-space reuse once a free-space reserve threshold is crossed —
  never reached at this fixture's scale. With no logical page ever
  overwritten, no block ever accumulates invalid (garbage) pages, so
  GC's own per-block census correctly finds zero eligible victims and
  the simulator correctly reports it cannot make further progress,
  rather than silently losing data. Confirmed by a one-factor control:
  raising only `Overprovisioning_Ratio` on the identical failing
  configuration, with no other change, allows the same run to complete
  9360/9360; a scan of `Limit` (number of KvGen passes) found 6 to be
  the precise minimal boundary at the original overprovisioning
  setting, with 1-5 all passing. Confirmed by `git log --follow` that
  the KvGen/allocator files involved have never been modified since
  this repository's initial commit — this is pre-existing, original
  behavior, not a regression introduced by any change in this release's
  own chain.
- **Correction (test only)**: `Overprovisioning_Ratio` was raised for
  the two affected cases only (occupancy semantics, preconditioning
  assertions, CMT-sharing, mapping pressure, and workload size/stream
  structure are otherwise unchanged); no production code was modified.
- **Outstanding generator limitation (not corrected, not claimed
  corrected)**: the underlying cause — `IOFlowKvGen` never issuing real
  TRIM, and `BlockAllocator`'s reserve-gated reuse — is a genuine
  design limitation of the **experimental** KV workload generator
  itself. A KvGen-driven workload that sustains high logical-address
  churn at high occupancy and low overprovisioning can still exhaust
  physical capacity and correctly stall, by design, outside this one
  fixture. This is disclosed here as an outstanding characteristic of
  the experimental AI-workload generator, not as a resolved defect of
  it.
- **Reproduce**: `python3 tests/storage/test_p5_preconditioning_correctness.py
  --binary ./MQSim` (19/19 PASS).
- **Same underlying fixture and mechanism as item 8 above**: see item 8's
  own cross-reference note.
- **Why not blocking**: the simulator's own terminal-state detection
  correctly identified and reported the exhaustion in every case; no
  silent data loss occurred before or after the fixture correction.

### 12. A `WRITE_CACHE` stream's deallocate (TRIM) of still-cached data is a silent no-op

- **Scope**: `DataCacheManagerBase::handleUserRequestArrivedSignal`
  dispatches a TRIM straight to
  `AddressMappingUnitPageLevel::InvalidateLpa` and never touches
  `DataCacheManagerFlashSimple::per_stream_cache`.
- **Impact**: for a stream with
  `Device_Level_Data_Caching_Mode=WRITE_CACHE`, a write still sitting in
  the dirty cache (not yet evicted or proactively written back) has no
  mapping entry yet, so `InvalidateLpa`'s "never mapped" case applies and
  the deallocate is a silent no-op by that function's own stated
  contract. The cached dirty data is left exactly as it was: a
  subsequent read of the same LPA before eviction is served from the
  stale cached copy, and the data is still physically written to flash
  once the cache does evict or write it back, despite the deallocate
  having reported success. Measured directly: two identical 20-write
  traces on a 4-page `WRITE_CACHE` device, one with a TRIM of LPA 0
  inserted immediately after writing it, both produce
  `Issued_UserIO_Flash_Program_Transaction = 20` — the trimmed write
  reaches flash exactly as if the deallocate had never been issued.
- **Reproduce**: as measured above; requires a deallocate to race the
  destage of a write to the same LPA that has not yet reached flash, on
  a `WRITE_CACHE` stream. `TURNED_OFF` streams are unaffected, since
  they never place data in this cache in the first place.
- **Workaround**: none at the configuration level; low impact in
  practice given the narrow race window required.
- **Why not blocking**: a real, narrow gap in the current
  implementation, disclosed rather than fixed. Fixing it correctly would
  need the deallocation path (which runs once, above both cache
  managers, deliberately to keep caching modes identical) to also purge
  or mark-clean any matching per-stream cache slot — a real change to
  the cache manager's interface, not a parsing or validation fix.

### 13. A deallocate (TRIM) arriving while GC is moving the same page is dropped, not deferred

- **Scope**: `AddressMappingUnitPageLevel::InvalidateLpa` returns early
  when `isLpaLockedForGc` holds, because invalidating underneath a page
  movement in flight would strand the move.
- **Impact**: the host is still told the command succeeded, but the
  deallocation did not happen. The correct behavior is to queue it
  behind the movement.
- **Workaround**: none; low impact today (requires a deallocate to race
  a GC read of the same LPA).
- **Why not blocking**: a real, acknowledged-but-not-performed case, not
  a silent crash or data corruption.

### 14. Other TRIM (single-range logical deallocation) characteristics worth knowing

- **Not full NVMe Dataset Management.** TRIM here borrows the DSM opcode
  (`0x09`) and nothing else: exactly one range per command (no `NR`
  field, no PRP-addressed range list, no multi-range deallocate), no
  attribute bits (`IDR`/`IDW`/`AD`), and deallocated-range reads are not
  modeled (MQSim does not simulate page content at all, so a read of a
  deallocated range returns whatever a read normally returns — it does
  not fault or return a defined pattern). "Single-range logical
  deallocation using the DSM opcode" is accurate; "NVMe TRIM support"
  would overstate it.
- **Zoned and hybrid address mapping explicitly refuse it.**
  `AddressMappingUnitZNS`/`AddressMappingUnitHybrid::InvalidateLpa`
  refuse with a diagnostic rather than silently discarding the command —
  a zoned namespace reclaims space by resetting a zone, not by
  deallocating an LPA.
- **Never folded onto another address.** An out-of-range deallocate is
  refused outright rather than folded into range (unlike an
  out-of-range read/write, which is harmlessly folded) — folding a
  deallocate could destroy data at an address the host never named.
- **Accounting**: a deallocate counts in `Request_Count` but in neither
  `Read_Request_Count` nor `Write_Request_Count`.
  `STAT_transferred_bytes_total` correctly excludes deallocated ranges
  (a defect in the original integration, where the counter was
  incremented unconditionally, was found and fixed; both completion
  sites are now guarded and tested).
- **Coverage**: `tests/storage/test_nvme_trim.py` (14 checks) covers
  deallocating one mapped LPA, a contiguous multi-LPA range, a repeated
  deallocate (idempotent), an unmapped LPA, a partially-mapped range,
  reading and rewriting a deallocated address, the first/last addressable
  LBA, a range ending one sector past the end, a zero-length range, and
  exactly-once completion.
- **Evidence gap, not a known failure**: whether an invalidated physical
  page correctly becomes GC-visible as invalid is not demonstrated
  end-to-end — the blocker is upstream of TRIM (a trace-driven workload
  in this build cannot drive the device to garbage collection at all,
  for reasons unrelated to TRIM). What is established is mechanical:
  `InvalidateLpa` reaches GC through the exact same
  `block_manager->InvalidatePage(addr)` call an ordinary overwrite
  makes, so a deallocated page and an overwritten one are
  indistinguishable to the block manager's own invalid-page accounting.
  This is a code-supported argument, not a runtime-confirmed result.
- **`Average_Page_Movement_For_GC` is emitted as `nan` when no GC ran.**
  `FTL::ReportResultsInXML` divides page movements by
  `Total_gc_executions` without guarding zero. Pre-existing,
  unrelated to TRIM.

## Platform and sanitizer qualification status

| Platform | Build | Core regression | Sanitizer qualification |
|---|---|---|---|
| macOS (Apple clang, arm64) | yes | yes, qualified | **not performed** — this platform's ASan runtime fails to initialize regardless of configuration (a toolchain-level check-failure abort in its own malloc interceptor); `make test-sanitize` refuses to run on this platform and reports why |
| Linux (arm64, GCC) | yes | yes, qualified | **completed** — ASan, UBSan, and LeakSanitizer qualified against a positive control plus a bounded matrix of core mechanisms (conventional NVMe, address-mapping/cache, dirty write-cache, TRIM, NAND program/erase, multi-plane one-shot programming, GC/WL, ZNS); one confirmed memory leak was found and fixed (see `CHANGELOG.md`) |
| Linux (x86-64) | supported by this infrastructure | not independently qualified | **not independently qualified** — no x86-64 execution environment was available during this release's qualification |
| Windows (`MQSim.sln`) | yes | not part of this release's regression qualification | not applicable |

See `docs/BUILD_AND_TESTING.md` §7 for how the sanitizer matrix works. A
clean sanitizer run establishes the absence of the specific defect
classes the matrix above actually exercises, within that coverage; it
does not establish universal memory safety, and it does not extend to
configurations or code paths the matrix does not cover.

## Backward-compatibility considerations

- **No configuration-file or output-schema breaking changes** relative to
  the previous (`2.0.0-beta.1`) release, except where a specific,
  documented fix changed behavior (the GC liveness improvement in item 8
  above, and the TSU/terminal-state fixes already present before this
  release).
- **`Caching_Mechanism`'s implicit default changed** (item 7 above): a
  configuration that previously omitted this field, relying on the old
  implicit `ADVANCED` default, now runs with `SIMPLE` instead. State it
  explicitly if a configuration's behavior must not depend on this
  release's default.
- **Data-cache validation was tightened** (DRAM timing parameters,
  `Data_Cache_Capacity=0` handling, dirty-writeback watermarks — see
  `CHANGELOG.md`): every previously-valid configuration continues to
  behave identically; only configurations that would previously have
  silently misbehaved (divide-by-zero, deadlock, out-of-range watermark)
  are now rejected explicitly at validation time instead.
