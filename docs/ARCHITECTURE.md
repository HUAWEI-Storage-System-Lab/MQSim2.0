# MQSim 2.0 Architecture

A factual description of MQSim's implementation as it currently exists —
not a proposed refactoring target. Every claim here is checked against
the current source. For naming/style conventions and how to extend the
codebase, see `CONTRIBUTING.md`.

## Directory / module boundaries

```
src/
  main.cpp                 Entry point: args, config parse, build, run, report
  ExecutionParameterSet.*  Top-level simulation-run parameter set
  sim/                     Discrete-event engine (SimObject, Engine, EventTree)
  ssd/                     Standalone-SSD model: host interface, FTL, address
                           mapping, GC/WL, block management, TSU, data cache,
                           ONFI/PHY, ZNS, pSLC
  split_ftl/               DPU/HostFTL architecture: DPUDevice, DPUHostInterface,
                           HostFTLBase/HostFTLSimple, DeviceManager, DataCache
  storage_subsystem/       Builder + parameter set selecting SingleSSD / JBOF /
                           SimpleSplitFTL topology
  communication/           PCIe/RDMA interconnect modeling (transport
                           abstraction for JBOF/Split-FTL)
  nvm_chip/FlashMemory/    NAND chip/die/plane/block physical model
  host/                    Host-side workload generators (IOFlows) and
                           host-system parameter sets
  utils/                   Shared helpers (RNG, XML writer, digests, logical
                           address partitioning)
  kvgen/                   KV/MoE AI-workload trace generator and backend
                           models (own module, consumed by
                           host/IOFlows/IOFlowKvGen) -- experimental;
                           lower_snake_case by a deliberate import-boundary
                           convention from its own origin, distinct from the
                           rest of src/'s file-naming convention
tests/
  unit/                    Linked and compile-only C++ unit tests (own Makefile)
  storage/, nvme/, zns/, kv/, moe/, build/, validation/  Production-binary-
                           driven Python test harnesses
docs/                      Feature guides, this architecture document,
                           configuration/output reference
```

Module boundaries are directory-based, not namespace-based: `SSD_Components`
is the dominant namespace across most of `src/ssd/`, `SplitFTLComponents`
across `src/split_ftl/`, with some cross-inclusion where Split-FTL reuses
`SSD_Components` types directly (backend SSDs are ordinary `SSDDevice`
instances built by the same `StorageSubsystemBuilder`).

## Deployment topologies

Three deployment topologies share the same device and media models,
selected by `StorageType`/`Storage_Subsystem_Parameter_Set`:

```
                 ┌───────────────────────────┐
                 │          Host(s)           │  synthetic / trace / KV / MoE
                 │  (workload generators)     │  I/O flow generators
                 └─────────────┬───────────────┘
                               │ NVMe / SATA
                 ┌─────────────▼───────────────┐
                 │   Storage Subsystem Builder   │  SingleSSD | SimpleSplitFTL | JBOF
                 └─────────────┬───────────────┘
            ┌──────────────────┼──────────────────┐
            │                  │                  │
   ┌────────▼────────┐  ┌──────▼───────┐  ┌───────▼────────┐
   │   HostFTL / DPU   │  │   SSDDevice   │  │   SSDDevice    │  ...
   │ (Split-FTL/JBOF   │  │  (standalone  │  │  (backend N)   │
   │  only)            │  │   SSD path)   │  │                │
   └────────┬──────────┘  └──────┬───────┘  └───────┬────────┘
            └──────────────────┬─┴──────────────────┘
                     ┌──────────▼──────────┐
                     │         FTL          │  Address Mapping + CMT, GC/WL,
                     │                       │  Flash Block Manager, TSU
                     └──────────┬──────────┘
                     ┌──────────▼──────────┐
                     │   NAND backend        │  Channels → Chips → Dies →
                     │ (ONFI timing, Planes)  │  Planes → Blocks → Pages
                     └───────────────────────┘
```

| Topology | What it models | Notes |
|---|---|---|
| **SingleSSD** | One standalone, direct-attached SSD. Skips the HostFTL/DPU layer entirely. | Structurally backward-compatible with MQSim 1.0 workflows — except `Caching_Mechanism=ADVANCED` and `Address_Mapping=HYBRID` are now rejected outright: an old config using either fails explicitly rather than silently degrading. |
| **SplitFTLSimple** | One DPU-resident HostFTL in front of one or more backend SSDs, each with its own device-side FTL. | Shares its implementation with JBOF below — the only difference is a display label, not the model. |
| **JBOF** | A multi-backend-SSD enclosure reachable over an NVMe-oF/RDMA-style transport. | Transport is an aggregate timing abstraction (queueing/serialization/transfer delay), not a byte-level RDMA protocol emulation. |

## Discrete-event simulation engine

`MQSimEngine::Engine` (the `Simulator` singleton) holds a single, global,
time-ordered event queue (`EventTree`). `StartSimulation` repeatedly
processes every event at the current minimum timestamp before advancing;
the run ends when the queue is empty or a component sets `stop`. Time is
an opaque `sim_time_type` (nanoseconds), never wall-clock. There is no
notion of "idle time" as a schedulable condition today — only concrete,
already-scheduled events exist; a component that needs to be revisited
later must have something schedule an event for it. This is a recognized
gap whose concrete, user-visible instance is `pSLC_Idle_Fold_Enabled` —
see `docs/SUPPORT_AND_LIMITATIONS.md` item 6.

Every simulation-visible component derives from `MQSimEngine::SimObject`
(event registration, `ExecuteSimulatorEvent`) and, where it reports
results, `MQSimEngine::SimReporter` (`ReportResultsInXML`). Below that,
each major subsystem has a base class with one or more concrete
implementations selected at build time by configuration, not at runtime by
a plugin mechanism:

| Base | Concrete implementations | Selected by |
|---|---|---|
| `AddressMappingUnitBase` | `AddressMappingUnitPageLevel`, `AddressMappingUnitHybrid` (incomplete), `AddressMappingUnitZNS` | ZNS vs. non-ZNS geometry |
| `FlashBlockManagerBase` | `FlashBlockManagerMultiStream`, `FlashBlockManagerFDP`, `FlashBlockManagerZNS` | FDP / ZNS / plain multi-stream |
| `GCAndWLUnitBase` | `GCAndWLUnitPageLevel`, `GCAndWLUnitZNS` | ZNS vs. non-ZNS |
| `TSUBase` | `TSUOutOfOrder`, `TSUPriorityOutOfOrder` | `Transaction_Scheduling_Policy` |
| `DataCacheManagerBase` | `DataCacheManagerFlashSimple` (supported), `DataCacheManagerFlashAdvanced` (decommissioned — do not extend) | fixed per build today |
| `HostInterfaceBase` | `HostInterfaceNVMe`, `HostInterfaceSATA`, `SplitFTLComponents::DPUHostInterface` | `HostInterface_Type` / topology |
| `StorageSubsystem` | `SSDDevice`, `SplitFTLComponents::DPUDevice` | `StorageSubsystemType` |

## Host-side request generation

`IOFlowBase` and its subclasses (`src/host/IOFlows/`) generate or replay
host I/O: `IOFlowSynthetic` (configurable distributions/queue-depth/rate
generators), `IOFlowTraceBased` (ASCII trace replay, including TRIM —
see `docs/FEATURES.md` §14), `IOFlowZNS`, `IOFlowMultiProducerSynthetic`
(the multi-stream generator the research-inspired examples use), and the
**experimental** `IOFlowKvGen`/`IOFlowKVSession`/`IOFlowMoe` AI-workload
generators built on `src/kvgen/`. Each flow owns its own submission/
completion bookkeeping (`Submission_backlog`, `Waiting_user_requests`)
and reports host-layer statistics (`STAT_generated_request_count` and
siblings) independently of `DeviceStats` — see "Statistics ownership"
below.

## Host interfaces

`HostInterfaceNVMe`/`HostInterfaceSATA` decode host requests into
`UserRequest`s; `SplitFTLComponents::DPUHostInterface` terminates the
host-facing NVMe queue pairs for JBOF/Split-FTL topologies instead (see
"HostFTL / DPU integration" below).

## Flash translation layer: NAND / FTL / TSU separation

`FTL` (a `NVMFirmware`) is the per-device container holding
`Address_Mapping_Unit`, `BlockManager`, `GC_and_WL_Unit`, `TSU`, and `PHY`
as public raw-pointer members, assembled once by
`StorageSubsystemBuilder::buildSSDDevice`. The layering is:

- **Address mapping**: `AddressMappingUnitBase` translates LPA → PPA, owns
  the per-stream CMT and the overfull-plane park queues
  (`AddressMappingUnitPageLevel`'s `Read_/Write_transactions_for_overfull_planes`),
  and is the only caller that hands a transaction to the TSU.
- **Garbage collection / wear leveling**: `GCAndWLUnitBase`/
  `GCAndWLUnitPageLevel` owns victim selection (GREEDY, RGA, RANDOM
  family, FIFO — see `docs/FEATURES.md` §13) and wear-leveling, consulted
  by the address mapping unit (`CheckGcRequired`) and by itself on
  NAND-event completion (`handleTransactionServicedSignalFromPHY`).
  `FlashBlockManagerBase`/subclasses own the physical per-plane block
  pools (`PlaneBookKeepingType`, `Free_block_pool`/`PSLC_Free_block_pool`)
  that both the address mapping unit and the GC unit read and mutate
  through it, never directly. `FlashBlockManagerFDP` adds per-RUH
  placement bookkeeping (see `docs/FEATURES.md` §6-7); `FlashBlockManagerZNS`
  adds zone-ordered allocation (see `docs/FEATURES.md` §8); pSLC's
  per-block mode state and fold-back pool live inside this layer too —
  see `docs/feature-guides/PSLC.md` for the full model.
- **Transaction scheduling**: `TSUBase`/subclasses own command batching
  and per-die/per-channel dispatch ordering (including one-shot wordline
  bundling via `wordlineWriteBuffers`/`preparedOneShotBundles`), and are
  the sole path from a translated transaction to `NVMPHYONFI`.
- **NAND / ONFI timing**: `NVMPHYONFI`/`NVMPHYONFINVDDR2` own ONFI/SCA
  command and data timing and broadcast transaction-serviced completion
  via a raw-function-pointer signal (`TransactionServicedHandlerType`) —
  see `docs/feature-guides/ONFI_TIMING_MODEL.md` for the full timing
  model.

A transaction's lifetime is: created by the address mapping unit (user,
mapping, or GC/WL source) → submitted to the TSU → dispatched to the PHY
→ completion signal fans out to the data cache manager and the GC/WL unit
→ deleted by whichever handler consumes it last (convention, not RAII).

## Data caching

`DataCacheManagerBase`/`DataCacheManagerFlashSimple` sits between the
host interface and the FTL: per-stream cache slots
(`Device_Level_Data_Caching_Mode`: `TURNED_OFF`/`WRITE_CACHE`), dirty-
writeback watermarks, and proactive write-back scheduling.
`DataCacheManagerFlashAdvanced` exists in source but is decommissioned —
`Caching_Mechanism=ADVANCED` is rejected at configuration validation; do
not extend it. TRIM (deallocate) is handled once, above both managers'
own dispatch (`DataCacheManagerBase::handleUserRequestArrivedSignal`),
precisely so this split never has to special-case either implementation
— see `docs/FEATURES.md` §14.

## FDP and ZNS mechanisms

Both are alternate `FlashBlockManagerBase`/`AddressMappingUnitBase`
implementations selected at build time (see the interface-hierarchy table
above), not a separate execution path layered on top of the standard one.
FDP (`FlashBlockManagerFDP`) adds Reclaim Group/Reclaim Unit Handle
placement bookkeeping to the ordinary block-management interface; ZNS
(`AddressMappingUnitZNS`/`FlashBlockManagerZNS`/`GCAndWLUnitZNS`/
`ZoneManager`) replaces page-level translation with zone-ordered,
sequential-write-only allocation and its own WAF/wear-leveling/MOR/MAR
statistics. See `docs/FEATURES.md` §6-8 for configuration and qualified
combinations (ZNS+pSLC is mutually exclusive; FDP's tested scope is a
single Reclaim Group per device).

## HostFTL / DPU integration (Split-FTL and JBOF)

`StorageSubsystemBuilder::buildDpuStorageSubsystem` builds both the `JBOF`
and `SimpleSplitFTL` `StorageSubsystemType` variants through the same
code path (`DpuPolicyKind::JBOF` vs. `DpuPolicyKind::SPLITFTL_SIMPLE`) —
JBOF is a policy variant of the DPU/Split-FTL architecture, not a
separate, DPU-free topology. `DPUHostInterface` terminates the
host-facing NVMe queue pairs; `HostFTLBase`/`HostFTLSimple` decides
host-side placement across backend SSDs; `DeviceManager` owns the backend
NVMe queue pairs to each backend `SSDDevice` (an ordinary, unmodified
`SSDDevice` built by the same `buildSSDDevice` a standalone device uses,
reached over the `src/communication/` PCIe/RDMA transport-timing
abstraction); `DataCache` (Split-FTL's own, distinct from
`DataCacheManagerFlashSimple`) implements request-coalescing/merge-buffer
behavior on the DPU side. `DpuRequestEngine` layers the finite-core
compute-contention model on top of this path, structurally inert
(`DPU_Core_Count=0`) unless explicitly configured — see
`docs/feature-guides/DPU_AND_HOSTFTL.md` for the full model.

## Experimental workload generation (KV and MoE)

`IOFlowKvGen`/`IOFlowKVSession`/`IOFlowMoe` (`src/host/IOFlows/`) replay
or synthesize AI-storage workloads (LLM KV-cache reuse, Mixture-of-Experts
GPU-cache/SSD-fetch patterns) against the same NVMe/Split-FTL/JBOF backend
every other feature uses — no separate backend timing model. Built on
`src/kvgen/` (`allocator`, `backend`, `fs_model`, `gpu_sched`, `trace`,
`trace_loader`, `workload`, `moe/*`), a first-party module consumed
directly by the host layer. **Experimental**: validation is incomplete
and interfaces may evolve — see `docs/SUPPORT_AND_LIMITATIONS.md`.

## Component ownership and object lifetime

A small, verified set of device-level leaf components use
`std::unique_ptr`; the rest of the codebase is still raw pointers and raw
`new`/`delete`. Exactly four members were converted, each independently
grep-verified (across `src/` **and** `tests/unit/*.cpp`) to have a single,
unambiguous owner with no second holder anywhere in the repository:
`SSDDevice::Channels` (`std::vector<std::unique_ptr<NVMChannelBase>>`) and
`SSDDevice::Cache_manager`/`ZNS_Config`/`Zone_Manager`. Non-owning aliases
to the same underlying objects are left as raw pointers and explicitly
documented as such: `FTL::PHY` (alias of `SSDDevice::_PHY`) and
`FTL::Data_cache_manager` (alias of `SSDDevice::Cache_manager`) — neither
is ever deleted through the `FTL` side.

**`FTL`'s own four components (`Address_Mapping_Unit`, `BlockManager`,
`GC_and_WL_Unit`, `TSU`) remain raw pointers, deliberately.** They look
like an equally safe leaf conversion at first glance — production code
alone shows a single owner, `SSDDevice::~SSDDevice` — but 23 files in
`tests/unit/` construct a bare `FTL` and assign a stack-local test
fixture's address directly (`ftl.BlockManager = &bm;`), a borrowing
pattern that would turn an owning `unique_ptr` into a guaranteed
use-after-free (deleting a stack object) the moment such a test's `FTL`
is destroyed or reassigned. These four members are therefore **not
uniformly owned** across the codebase's own test and production paths,
and stay raw pointers until the test-rig pattern itself is addressed
(e.g. giving the test rig its own non-owning accessor distinct from the
production owning one) — a change to the test harness convention, not a
one-line type change. The general lesson: a leaf-ownership claim is only
as good as its weakest consumer, and test rigs are a real, separate
consumer class a production-only search will not surface by itself.

Everywhere else — `AddressMappingUnitBase`, `FlashBlockManagerBase`,
`GCAndWLUnitBase`, `TSUBase`, `NVMPHYONFI`, and the remaining component
graph — is still raw-pointer members, constructed by
`StorageSubsystemBuilder` and owned (deleted) by their containing object's
destructor, or, for device-level components, never explicitly freed
before process exit in several paths. Ownership is documented by
convention and by comment (e.g. `FTL.h`'s own "Borrowed, never owned"
annotations on `DeviceStats&`), not enforced by the type system, except
where noted above.

Transaction objects (`NVMTransactionFlash` and subclasses) are a separate,
deliberately-unconverted case: they are created at 33 sites and deleted at
exactly one choke point (`NVMPHYONFI::broadcastTransactionServicedSignal`),
but pass through several queues in between (TSU per-die dispatch queues,
`wordlineWriteBuffers`/`preparedOneShotBundles`, address-mapping overfull/
barrier queues) that hold a raw pointer without being the eventual
deleter. An owning smart pointer at any of those intermediate points would
conflict with the TSU's existing reentrant-dispatch design; manual
`new`/`delete` at the handoff points is deliberate here, not an oversight.

Seven raw-function-pointer callback trampolines exist across
`AddressMappingUnitPageLevel`, `DataCacheManagerFlashAdvanced`,
`DataCacheManagerFlashSimple`, `GCAndWLUnitBase`, `NVMPHYONFINVDDR2`
(x2), `TSUBase` — each a `static void handle...Signal(void*, ...)`
trampoline. All seven are confirmed style-only (no handler stores its
pointer past its own call; the shared broadcaster deletes the
transaction exactly once, after every handler returns) — no ownership or
lifetime defect, including the one handler
(`AddressMappingUnitPageLevel`'s) that reentrantly resubmits to the TSU.
Left unconverted to a typed handler since no benefit was demonstrated;
converting one is a pure style change requiring its own hot-path cost
measurement first, not a mechanical sweep.

## Configuration ownership

Configuration lives in `ParameterSetBase`-derived classes
(`DeviceParameterSet`, `FlashParameterSet`, `IOFlowParameterSet` and its
per-flow-type subclasses, `StorageSubsystemParameterSet`, `DPUParameterSet`,
etc.), populated by XML parsing in `main.cpp`'s
`read_configuration_parameters`. Several parameter-set classes
(`DeviceParameterSet`, `FlashParameterSet`, `HostParameterSet`,
`IOFlowParameterSet` and subclasses, `DPUParameterSet`,
`StorageSubsystemParameterSet`, `ONFITimingProfiles`,
`LogicalAddressPartitioningUnit`) expose their fields as process-wide
`static` members rather than instance fields — new code should read
through an instance, not the static directly, but changing the existing
static surface is out of scope for incidental work, since many
already-qualified call sites and test fixtures depend on it.

## Statistics ownership

Each `SSDDevice`/backend owns one `DeviceStats` instance
(`FTL::Statistics()`), populated by the components that generate the
statistic (GC/WL unit, block manager, TSU, address mapping unit all write
into the same shared struct via a reference, never a copy) and emitted
centrally by `FTL::ReportResultsInXML`. Host-side statistics
(`STAT_generated_request_count` and siblings) live on `IOFlowBase` and its
subclasses and are emitted by `IOFlowBase::ReportResultsInXML` —
deliberately separate from `DeviceStats`, since they count host-layer
events (generated/serviced/backlog), not NAND-layer events.

## Transaction and queue ownership

A `UserRequest` (host-visible) is split by the data cache manager into one
or more `NVMTransactionFlash` (READ/WRITE, further typed by
`Transaction_Source_Type`: user I/O, GC/WL, mapping). Queue ownership is
distributed, not centralized: the address mapping unit owns translation-
pending and overfull-plane queues; the TSU owns per-die dispatch queues and
one-shot wordline buffers; the data cache manager owns per-stream cache
slots and proactive-write-back scheduling; the host interface owns
per-stream submission/completion ring state
(`Submission_backlog`/`Waiting_user_requests`/`InProgressRequests`,
`InputStreamNVMe`). No transaction or request is ever owned by two of
these simultaneously by design.

## Error handling

Two macros, used throughout: `PRINT_MESSAGE` (informational, non-fatal) and
`PRINT_ERROR` (prints, then `exit(1)` after an interactive
`std::cin.get()` wait — so any automated harness invoking the binary must
pass `stdin=DEVNULL`). Invalid configuration is rejected eagerly, before
any workload executes, with every violated constraint named in one
diagnostic where practical (e.g. pSLC's mandatory-field validation).
Runtime invariant violations (corrupted mapping, double-ownership, resource
exhaustion treated as a bug rather than an expected backpressure condition)
also go through `PRINT_ERROR` — there is no exception-based error-handling
path and no recoverable-error return-code convention; a `PRINT_ERROR` is
always meant to be fatal and diagnostic, not a flow-control signal.
Twenty-two sites across `DeviceParameterSet.cpp` and two other files
bypass this convention with a direct `exit(1)`, a known, non-functional
style inconsistency (a compiler warning and interactive-wait-convention
gap, not a behavior defect).

## Testing and build organization

`make` (top-level `Makefile`, `-std=c++17 -Wall -Wextra -Wpedantic`) builds
`./MQSim`. `tests/unit/` has its own `Makefile` with two tiers: **linked**
tests (`check-linked`, link against real production `.o` files and drive a
real, unstubbed subsystem) and **compile-only** tests (static-assert-based,
no runtime behavior, used for template/constructor-shape contracts such as
`test_dpu_dram_policy_independence.cpp`). `tests/storage/`, `tests/nvme/`,
`tests/zns/`, `tests/kv/`, `tests/moe/` are Python harnesses that drive the
actual built `./MQSim` binary end-to-end against generated or fixture XML,
asserting on stdout, exit code, and the result XML document — the
dominant test style for anything that needs a real, multi-component
production path rather than an isolated unit rig. See
`docs/BUILD_AND_TESTING.md` for the complete testing guide. `make
differential` compares two builds' behavior against
`MQSIM_BASELINE_SRC_ROOT`; no default baseline is configured.

## Known, explicitly accepted architectural debt

- **~248 raw `new` sites remain** across `src/`, zero `std::unique_ptr`
  ownership outside the handful of `SSDDevice` members converted (see
  "Component ownership" above). `FTL`'s own four components stay raw
  deliberately — see above, not an oversight.
- `snake_case` member variables throughout legacy code remain (naming
  debt; directory naming is already resolved — see "Directory / module
  boundaries" above). Full member-naming migration remains gradual,
  file-by-file, per `CONTRIBUTING.md`'s own guidance.
- The seven raw-function-pointer callback trampolines (above) remain
  unconverted as a batch.
- Several parameter-set classes expose configuration as process-wide
  `static` fields rather than instance state (see "Configuration
  ownership" above).
- 22 direct `exit(1)`/`std::exit(1)` calls bypass the documented
  `PRINT_ERROR` convention (19 in `DeviceParameterSet.cpp`'s own
  validation logic, one each in `FlashBlockManagerFDP.cpp` and
  `AddressMappingUnitZNS.cpp`).
- `FlashBlockManagerFDP.cpp`/`FlashBlockManagerMultiStream.cpp` implement
  structurally similar allocation methods with real but un-extracted
  duplication.
- No idle-time/background-trigger scheduling primitive — every revisit of
  a stalled component must be anchored to an already-scheduled event (see
  "Discrete-event simulation engine" above).

## Extension points

- **A new workload shape**: add an `IOFlowBase` subclass under
  `src/host/IOFlows/` (see "Host-side request generation" above) — no
  change to the FTL/backend is needed unless the new flow needs a new
  host-interface semantic.
- **A new GC victim-selection policy**: add a case to
  `GC_Block_Selection_Policy` and the corresponding logic in
  `GCAndWLUnitPageLevel`/`GCAndWLUnitBase` (see `docs/FEATURES.md` §13 for
  the existing six policies' own qualification status — a new policy
  should state its own comparative evidence explicitly, not inherit
  `RGA`'s).
- **A new address-mapping or block-management scheme**: add a
  `AddressMappingUnitBase`/`FlashBlockManagerBase` subclass and wire it
  into `StorageSubsystemBuilder`'s selection logic (see the
  interface-hierarchy table above for the existing FDP/ZNS/pSLC
  precedent).
- **A new transport or enclosure topology**: extend
  `StorageSubsystemBuilder::buildDpuStorageSubsystem`'s `DpuPolicyKind`
  selection (see "HostFTL / DPU integration" above) rather than adding a
  parallel builder path.
