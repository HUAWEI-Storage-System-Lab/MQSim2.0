# Changelog

A concise, top-level pointer to this project's substantive public
changes. Full detail for each entry lives in the linked document; this
file does not duplicate it.

## Post-2.0.0 stabilization (unreleased)

Public build and testing infrastructure, plus a round of core-storage
test-fixture corrections, on top of the 2.0.0 stable release below. No
production simulator behavior changed in this round except where noted.

- **Linux sanitizer qualification completed.** `make test-sanitize`'s
  own build/coverage/reporting infrastructure is now verified working
  end to end on Linux (arm64, GCC): a positive control confirms the
  sanitizer runtime genuinely detects deliberate violations in the
  environment, followed by a bounded ASan/UBSan/LeakSanitizer matrix
  across conventional NVMe, address-mapping/cache, dirty write-cache,
  TRIM, NAND program/erase, multi-plane one-shot programming, GC/WL,
  and ZNS. macOS sanitizer qualification remains not performed (its own
  ASan runtime fails to initialize for toolchain reasons unrelated to
  MQSim). See `docs/SUPPORT_AND_LIMITATIONS.md`'s platform/sanitizer
  table.
- **One confirmed memory leak found and fixed**: a Split-FTL/DPU
  per-fragment request's own lazily-allocated write-payload buffer was
  never freed at that fragment's own completion, accumulating for the
  life of a simulation under JBOF/DPU traffic. Fixed by freeing it
  (when present) alongside the fragment's own teardown, mirroring this
  project's existing request-cleanup convention elsewhere. Purely a
  memory-cleanup correction: no effect on simulated behavior, timing,
  or any output field — confirmed by byte-identical reference output
  before and after, including Example 8 (Split-FTL/JBOF), which
  exercises this exact code path.
- **Public `make`/`make test*` interface**: a machine-readable test
  inventory (`tests/build/test_inventory.json`) and dispatcher
  (`tests/build/run_tests.py`) drive twelve public targets (`make`,
  `make clean`, `make help`, `make test`, `make test-unit`,
  `make test-nvme`, `make test-zns`, `make test-storage`,
  `make test-examples`, `make test-experimental`, `make test-all`,
  `make test-sanitize`), with explicit core-vs-experimental
  classification and honest experimental-failure reporting. See
  `docs/BUILD_AND_TESTING.md`.
- **Four core-storage test-fixture corrections.** No production code
  changed in any of the four; each correction updated a test's own
  expectation to match correct, already-existing simulator behavior:
  - A KvGen preconditioning fixture did not reserve enough spare
    capacity (overprovisioning) at two tested occupancy levels, so it
    could not complete even though the simulator itself was behaving
    correctly.
  - A provenance test compared its result against a KV/MoE baseline
    digest that was already known to be stale.
  - A terminal-state test still expected the `ADVANCED` caching
    mechanism to run, even though that mechanism had already been
    retired and is now rejected at configuration time.
  - A one-shot program-command test compared live counters against a
    stale pinned census, for a counter split that legitimately varies
    with transaction scheduling rather than staying fixed.
  See `docs/SUPPORT_AND_LIMITATIONS.md` items 5 and 11 for the full
  detail behind each correction.
- **Three production behavior changes** (the exceptions to "no production
  behavior changed" above):
  - **ZNS zone reset now erases physically.** A zone reset used to return
    its backing blocks straight to the free-block pool with no physical
    erase transaction, no NAND timing, and no wear-count increment.
    Resets now detach a zone's blocks immediately (the logical reset
    itself does not wait) and submit a real erase transaction per block
    through the same TSU/PHY/NAND timing infrastructure conventional GC
    uses; a pending-erase block cannot be reallocated before its own
    physical erase completes. See `docs/SUPPORT_AND_LIMITATIONS.md` and
    Example 6's README.
  - **Write-staging capacity is now a genuine, segmented hard ceiling.**
    Write-staging admission previously could, in some configurations,
    admit a transaction whose data exceeded the configured SRAM/DRAM
    capacity, or defer an entire oversized request without segmenting
    it (risking deadlock when no other request was in flight to retry).
    Admission now walks a request's own transaction list, admitting as
    many leading transactions as currently fit and deferring only the
    remainder, with deferred requests retried automatically as capacity
    frees up. See `docs/CONFIGURATION_REFERENCE.md`'s write-staging
    section.
  - **One-shot multiplane grouping now requires matching block density.**
    A native and a pSLC candidate sharing a physical wordline ID on
    different planes of the same die could previously be bundled into one
    physical one-shot command, silently applying one density's timing to
    the other's pages. Grouping now also requires the candidates share
    the same `BlockDensityMode`.
- **Documentation consolidation**: experimental-maturity notices added
  consistently for the KV/MoE AI-workload framework across
  `README.md`, `docs/FEATURES.md`, `docs/USER_GUIDE.md`,
  `docs/EXAMPLES.md`, and the affected example READMEs; the main
  example index corrected to list all 14 examples; all 14 canonical
  examples' reference datasets, figures, and READMEs regenerated and
  rewritten against the current reference binary (see
  `docs/REFERENCE_BINARY_PROVENANCE.md`); Example 9 (KV cache)'s
  quick-start command and working-directory explanation corrected.

## 2.0.0 (Stable)

First stable release of MQSim 2.0: NVMe/SATA, ZNS, FDP, Split-FTL/
HostFTL/JBOF with a DPU compute-contention model, ONFI 5.0/6.0
Conventional and SCA timing, pSLC, one-shot programming, and
experimental KV/MoE AI-storage workload generation, built on and
compatible with the original MQSim (FAST 2018) design. See `README.md`'s
"What is New in v2.0" section and `docs/FEATURES.md` for the complete
feature list. Qualification evidence and known limitations:
`docs/SUPPORT_AND_LIMITATIONS.md`.

**What changed since `2.0.0-beta.1`**: that release shipped only the TSU
reentrant-seal ownership fix and terminal-state detection, with ZNS/FDP/
Split-FTL/JBOF/KV/MoE already present but not yet fully qualified, and
pSLC, ONFI 5.0/6.0, and the DPU compute-contention model not yet written.
This release added or qualified all of the above, completed a full
qualification pass of the 50%-occupancy GC liveness behavior (the
shortfall `2.0.0-beta.1` documented as an unconditionally excluded
limitation is now mostly resolved, with the small residual reclassified
as a genuine, finite-trace capacity limit — see
`docs/SUPPORT_AND_LIMITATIONS.md`), completed a repository-wide C++17
architecture closure (circular-dependency removal, directory renames to
`lower_snake_case`, four `SSDDevice` members converted to
`std::unique_ptr` ownership — see `docs/ARCHITECTURE.md`), and added a
comprehensive regression and documentation pass (1,896+ checks across
every supported configuration area, a single reader-facing user guide,
per-feature documentation for all 12 supported capability areas, and a
public known-issues record).

**Post-release data-cache validation correction** (no other documented
behavior, GC policy, or release decision changed): DRAM timing parameters
(`Data_Cache_DRAM_Row_Size`, `..._Data_Rate`, `..._Data_Burst_Size`) are
now validated positive, with burst size checked against row size, closing
a divide-by-zero/undefined-cast hazard reachable regardless of per-stream
caching mode; `Data_Cache_Capacity=0` is now conditionally valid (allowed
only when no stream uses `WRITE_CACHE`) rather than deadlocking the whole
device's host-interface fetch gate; dirty-writeback watermarks are now
validated finite and `0 ≤ Low < High ≤ 1`. Every previously-valid
configuration continues to behave identically. See
`docs/CONFIGURATION_REFERENCE.md`'s "Data cache" section for the exact
rules. One gap was found and disclosed rather than fixed in this pass: a
`WRITE_CACHE` stream's deallocate (TRIM) of data still resident only in
the dirty write cache is a silent no-op — see
`docs/SUPPORT_AND_LIMITATIONS.md`.

**Licensing**: MIT License (`LICENSE` at the repository root). The
original MQSim's copyright notice (SAFARI Research Group, ETH Zurich,
FAST 2018) is preserved; the substantial new material added since is
released under the same license, with its own copyright line naming
Huawei Zurich Storage Systems Lab. The vendored `rapidxml` library
carries its own notice — see `src/utils/rapidxml/license.txt`.

**Upgrading from `2.0.0-beta.1`**: no configuration-file or
output-schema breaking changes. Every `2.0.0-beta.1` configuration
continues to behave identically except where a specific, documented fix
changed behavior (the GC liveness improvement above, and the
TSU/terminal-state fixes already present in beta.1).

## Earlier history

`2.0.0-beta.1` and the milestone-by-milestone development history before
it are not included in this public distribution, which begins from the
2.0.0 stable release.
