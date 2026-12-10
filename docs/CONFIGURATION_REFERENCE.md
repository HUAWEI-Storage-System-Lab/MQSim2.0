# MQSim 2.0 Configuration Reference

Source-derived specification of MQSim 2.0's input XML interfaces. Every
entry below is read directly from the parameter-set classes that parse
it (`DeserializeFromXml`) and the validation that follows parsing
(`ValidateAndAbortOnError`, or inline checks in the parser itself) — not
inferred, and not copied from an earlier document without re-checking it
against the current source. Where this document and an older guide
(`README.md`'s own parameter list, a feature guide under `docs/`)
disagree, this document reflects the code as it stands; the discrepancy
itself is noted where found.

**Scope**: the Execution/Host, Storage-Subsystem-Device, NAND-geometry,
DPU/JBOF/SplitFTL, synthetic/trace/ZNS-workload, stream-level, and
KV/MoE-workload parameter groups are all now documented at full,
per-parameter detail below. FDP, ZNS (device-level), pSLC, and ONFI
Conventional/SCA are each tabulated above in their own subsection and
additionally cross-referenced to their dedicated, deeper feature guide
(`docs/FEATURES.md`, `docs/feature-guides/`) — those pointers are
supplementary detail, not a substitute for the tables already present
here.

## How to read each entry

**XML name** · **Parent element** · **Purpose** · **Type** · **Unit** ·
**Default** · **Accepted values/range** · **Validation** ·
**Dependencies** · **Topology/workload** · **Status** · **Source**.

**Status** is one of: **Accepted** (the parser takes it and assigns a
field, nothing more verified here), **Implemented** (a runtime
consumer reads the field and its value visibly affects simulated
behavior, confirmed by reading that consumer), **Qualified** (covered
by a passing entry in the regression suites named), **Unsupported**
(explicitly rejected), **Deprecated/Retired** (accepted historically,
now rejected or defaulted away). A value being **Accepted** does not
imply **Qualified** — see `docs/SUPPORT_AND_LIMITATIONS.md` for
what has actual regression coverage.

---

## Execution settings

| | |
|---|---|
| **XML name** | *(top-level: `Execution_Parameter_Set` wraps `Host_Parameter_Set` and `Storage_Subsystem_Parameter_Set`)* |
| **Source** | `src/ExecutionParameterSet.h/.cpp` |

`ExecutionParameterSet` itself carries no scalar parameters of its own —
it is the container `main.cpp` deserializes the `-i` config file into,
holding one `HostParameterSet` and one `StorageSubsystemParameterSet`.

## Host configuration (`Host_Parameter_Set`)

Source: `src/host/HostParameterSet.h/.cpp`.

| XML name | Type | Unit | Default | Accepted / Validation | Status |
|---|---|---|---|---|---|
| `PCIe_Lane_Bandwidth` | double | GB/s | `4` | Finite, strictly positive (rejected otherwise as of this release) | Implemented |
| `PCIe_Lane_Count` | unsigned int | lanes | `4` | Positive, must fit in 32 bits (rejected otherwise as of this release) | Implemented |
| `SATA_Processing_Delay` | `sim_time_type` (uint64) | ns | `0` | Nonnegative (a leading `-` is now rejected; `std::stoul`'s own grammar would otherwise wrap it into a near-`UINT64_MAX` delay with no error) | Implemented (SATA host interface only) |
| `Enable_ResponseTime_Logging` | bool | — | `false` | Strict `true`/`false` (case-insensitive) as of this release; any other value is now a configuration error, not silently `true` | Implemented |
| `Enable_PerRequest_Logging` | bool | — | `false` | Strict `true`/`false`, same as above. Not serialized by `SerializeToXml` at time of writing — present in deserialization and in `HostParameterSet.h`'s own doc comment, absent from the round-trip XML writer | Implemented |
| `ResponseTime_Logging_Period_Length` | `sim_time_type` | ns | `400000` | Nonnegative; must be strictly positive when `Enable_ResponseTime_Logging=true` (checked once, after the full parse loop, since attribute order is not guaranteed) | Implemented |

`Input_file_path` and `IO_Flow_Definitions` are not XML attributes —
the former is set programmatically from the `-i`/`-w` CLI arguments,
the latter is the parsed `IO_Scenario`/workload tree, not part of
`Host_Parameter_Set` itself.

## Storage subsystem configuration (`Storage_Subsystem_Parameter_Set` / `Device_Parameter_Set`)

Source: `src/ssd/DeviceParameterSet.h/.cpp`,
`src/storage_subsystem/StorageSubsystemParameterSet.*`. This is the
largest single parameter group; organized below by sub-area, in the
order `DeviceParameterSet.h` itself declares them.

### Core device identity and mode

| XML name | Type | Default | Notes | Status |
|---|---|---|---|---|
| `Seed` | int | `123` | Seeds this device's own random-number generators | Implemented |
| `Enabled_Preconditioning` | bool | `true` | Non-strict boolean parsing (not touched this pass — only `Ideal_Mapping_Table` and the `Host_Parameter_Set` booleans were converted to strict parsing; see Known Issues) | Implemented |
| `Memory_Type` | enum (`NVM::NVM_Type`) | `FLASH` | Only `FLASH` exists as a value | Accepted |
| `HostInterface_Type` | enum | `NVME` | `NVME`, `SATA` | Implemented |
| `BlockManagementMode` | enum (`BlockAllocationSchemeType`) | `MultiStream` | `MULTI_STREAM`, `FDP`, `ZNS` (rejects anything else) | Implemented, Qualified (all three paths exercised in `tests/storage`/`tests/zns`) |
| `NVMeFDPEnabled` | bool | `false` | | Implemented, Qualified |
| `NVMeFDPMode` | enum (`RUHIsolationModes`) | *(optional)* | `INITIALLY_ISOLATED`, `PERSISTENTLY_ISOLATED` | Implemented |

### ZNS (only consulted when `BlockManagementMode=ZNS`)

| XML name | Type | Unit | Notes | Status |
|---|---|---|---|---|
| `ZNS_Stripe_Channels`, `ZNS_Stripe_Chips`, `ZNS_Stripe_Dies`, `ZNS_Stripe_Planes`, `ZNS_Blocks_Per_Zone` | unsigned int | — | A zone's stripe geometry: product of the four stripe dimensions must evenly divide the corresponding flash dimension; checked in `ValidateAndAbortOnError` | Implemented, Qualified (`tests/zns`, 25/25) |
| `ZNS_Max_Open_Resources`, `ZNS_Max_Active_Resources` | unsigned int | zones | MOR ≤ MAR per the NVMe ZNS spec | Implemented, Qualified |
| `ZNS_Zone_Append_Size_Limit_KB` | unsigned int | KiB | `0` means no limit (same as ZASL=ZoneCap) | Implemented, Qualified |

### SSD controller / host interface

| XML name | Type | Unit | Default | Validation (as of this release) | Status |
|---|---|---|---|---|---|
| `IO_Queue_Depth` | uint16 | commands | `1024` | Positive, fits in 16 bits (previously silently truncated an out-of-range value, e.g. 70000 → 4464; now rejected) | Implemented |
| `Queue_Fetch_Size` | uint16 | commands | `256` | Same as above. This SSD's own NVMe consumer window — independent of any DPU in front of it (`DPUParameterSet`'s own, separate `Queue_Fetch_Size`); `1` remains a valid, qualified value | Implemented, Qualified |
| `Host_Interface_Request_Processing_Delay` | `sim_time_type` | ns | — | Now routed through the shared bounded-delay parser (0 to 1e9 ns, rejects a leading `-`/fractional/suffixed value instead of silently wrapping or truncating) | Implemented |
| `Host_PCIe_Propagation_Delay` | `sim_time_type` | ns | `0` | Same shared bounded-delay parser (pre-existing). One-way flight time on the host-facing PCIe link in a SingleSSD subsystem; a JBOF/SplitFTL frontend uses `RDMA_Latency` instead | Implemented |
| `Write_Completion_Coalescing_Delay` | `sim_time_type` | ns | — | Bounded-delay parser; `0` disables coalescing by timeout | Implemented, Qualified (`tests/nvme` C-series) |
| `Write_Completion_Coalescing_Threshold` | uint16 | CQEs | — | Fits in 16 bits; **`0` is valid and means "disabled"** (documented in the field's own declaration — do not assume 0 is rejected the way it is for `IO_Queue_Depth`) | Implemented, Qualified |
| `Write_Completion_Coalescing_Min_InFlight` | uint16 | commands | — | Fits in 16 bits; `0` accepted (only coalesce once at least this many commands are in flight) | Implemented, Qualified |

### Data cache

| XML name | Type | Unit | Default | Notes | Status |
|---|---|---|---|---|---|
| `Caching_Mechanism` | enum | **`SIMPLE`** (changed this release; previously `ADVANCED`) | `SIMPLE` accepted; **`ADVANCED` is now explicitly rejected** — `DataCacheManagerFlashAdvanced` is retired from supported configurations. Omitting the element now resolves to `SIMPLE`, not the old `ADVANCED` default — see Known Issues for the compatibility note | Deprecated/Retired (ADVANCED); Implemented, Qualified (SIMPLE) |
| `Data_Cache_Sharing_Mode` | enum (`Cache_Sharing_Mode`) | — | `SHARED` (one cache shared across all streams), `EQUAL_PARTITIONING` (XML spelling; internal enumerator is also named `EQUAL_PARTITIONING` here, unlike `CMT_Sharing_Mode`'s divergent naming below) — consulted only with an NVMe host interface | Implemented, Qualified (`tests/storage/test_data_cache_zero_capacity.py`, `test_cache_mixed_streams_writeback.py`) |
| `Data_Cache_Capacity` | unsigned int | bytes | — | **Validated this release** (`DataCacheManagerFlashSimple`'s constructor): the conditional zero-capacity policy — `0` (or a byte count that truncates to 0 whole pages at this device's sector/page size) is accepted only when no stream's `Device_Level_Data_Caching_Mode=WRITE_CACHE`; rejected with a named-parameter `PRINT_ERROR` otherwise. Under `EQUAL_PARTITIONING` the check is applied to the actual **per-stream** truncated page count (`capacity_in_pages / stream_count`), not just the aggregate, so a nonzero total that still truncates to 0 pages per stream is also rejected. `CanAcceptMoreUserIO()` additionally special-cases `capacity_in_bytes==0` to return `true` unconditionally, closing a real pre-existing deadlock where the host-interface fetch gate was permanently `0 < 0` for every stream on the device, not just unused-cache ones | Implemented, Qualified (`test_data_cache_zero_capacity.py`, 8/8; proven to discriminate against the pre-fix commit `fa1ad7f`) |
| `Data_Cache_DRAM_Row_Size` | unsigned int | bytes | — | **Validated this release**: must be positive (rejected otherwise — a zero row size divides by zero in `Utils::EstimateDramAccessTime`'s per-row burst-count arithmetic) | Implemented |
| `Data_Cache_DRAM_Data_Rate` | unsigned int | MT/s | — | **Validated this release**: must be positive (rejected otherwise — a zero rate produces a `+inf` `dram_burst_transfer_time_ddr` in `DataCacheManagerBase`'s constructor, later cast to an integer `sim_time_type`, which is undefined behavior for a non-finite double) | Implemented |
| `Data_Cache_DRAM_Data_Busrt_Size` | unsigned int | bytes | — | **Legacy misspelling ("Busrt") preserved deliberately** — this is the actual, current XML element name in the source; it is not a typo in this document. **Validated this release**: must be positive (same division-by-zero hazard as row size), and must not exceed `Data_Cache_DRAM_Row_Size` — a burst larger than its own row makes the timing model's per-row burst-count term (`row_size / burst_size`) truncate to 0, which would silently mis-time every DRAM access rather than crash. Applied unconditionally at parse time, regardless of any individual stream's own caching mode, since `StorageSubsystemBuilder.cpp` constructs the DRAM timing model whenever `Caching_Mechanism=SIMPLE` is configured at all | Implemented, Qualified (every committed `ssdconfig.xml` in the repository uses 8192/8, confirmed to still pass; audited for this release) |
| `Data_Cache_DRAM_tRCD`, `Data_Cache_DRAM_tCL`, `Data_Cache_DRAM_tRP` | `sim_time_type` | ns | — | Not re-validated this pass (no positivity/finiteness requirement was identified for these three in the current timing model; they are added, not divided by, in `Utils::EstimateDramAccessTime`) | Accepted |
| `Data_Cache_Dirty_Writeback_High_Watermark`, `..._Low_Watermark` | double | fraction (0.0-1.0) | — | **Validated this release**: both must be finite (`std::isfinite`, rejecting a non-finite value such as `inf`/`nan` from malformed XML), and `0 ≤ Low < High ≤ 1` must hold (`Low==High` is also rejected, since it collapses `triggerProactiveWriteback`'s hysteresis band — start writeback above the high mark, stop at the low mark — to nothing). The repository's own values (`0.3`/`0.1`, used by every committed example/test fixture) and the engine's built-in defaults (`0.8`/`0.6`) are both unaffected | Implemented, Qualified (`tests/storage/test_dirty_writeback_watermarks.py`, 11/11; 8/11 of the same checks fail against the pre-fix commit `fa1ad7f`, proving the test discriminates a real gap) |
| `Write_Staging_SRAM_Capacity` | unsigned int | bytes | `2097152` (2 MiB) | A `Caching_Mode::TURNED_OFF` write is acknowledged once its data finishes transferring into this finite SRAM staging buffer — a genuine, enforced capacity ceiling, not an idealized unlimited buffer: admission walks a request's own transaction list, admitting as many leading transactions as currently fit and deferring the rest (retried automatically as capacity frees). Shared across every stream using `TURNED_OFF` on the device — not per-stream | Implemented |
| `Write_Staging_SRAM_Bandwidth_MBps` | unsigned int | decimal MB/s (1 MB = 1,000,000 bytes) | `8000` | Transfer rate into the SRAM staging buffer, i.e. the real, modeled time a `TURNED_OFF` write's own staging-admission step takes before the host is acknowledged. **Must be positive** (rejected otherwise) | Implemented |
| `Write_Staging_DRAM_Capacity` | unsigned int | bytes | `0` (disabled) | Optional additional overflow capacity once the SRAM buffer is full; `0` means DRAM overflow is not available at all, and a transaction too large for SRAM alone is then rejected rather than staged. `Write_Staging_SRAM_Capacity + Write_Staging_DRAM_Capacity` must be at least one flash page (`Page_Capacity`), or no write could ever be staged at all — rejected with a `PRINT_ERROR` naming both configured values and the page size | Implemented |

### Address mapping and CMT

| XML name | Type | Default | Validation (as of this release) | Status |
|---|---|---|---|---|
| `Address_Mapping` | enum | `PAGE_LEVEL` | `PAGE_LEVEL` accepted; **`HYBRID` is now explicitly rejected** (`AddressMappingUnitHybrid` is incomplete) | Unsupported (HYBRID); Implemented, Qualified (PAGE_LEVEL) |
| `Ideal_Mapping_Table` | bool | `false` | **Now strict `true`/`false`** (previously "anything but FALSE" meant true) | Implemented |
| `CMT_Capacity` | unsigned int | bytes | `2097152` (2 MiB) | **Must be positive when `Ideal_Mapping_Table=false`** (new this release); further, the geometry-derived number of usable mapping entries (`CMT_Capacity / CMT_entry_size`, entry size depends on flash geometry) must be at least 1, and — under `CMT_Sharing_Mode=EQUAL_PARTITIONING` — at least 1 per stream (both new this release, checked in `AddressMappingUnitPageLevel`'s constructor, the first point the entry size is actually known) | Implemented |
| `CMT_Sharing_Mode` | enum | `SHARED` | XML value `EQUAL_PARTITIONING` (the internal enumerator is named `EQUAL_SIZE_PARTITIONING` — the XML spelling is preserved deliberately, not renamed to match) | Implemented |

### GC and wear leveling

| XML name | Type | Default | Notes | Status |
|---|---|---|---|---|
| `Plane_Allocation_Scheme` | enum | — | All 24 permutations of C/W/D/P accepted (see `README.md`'s existing list, already accurate) | Implemented |
| `Transaction_Scheduling_Policy` | enum | — | `OUT_OF_ORDER`, `PRIORITY_OUT_OF_ORDER` | Implemented, Qualified |
| `Overprovisioning_Ratio` | double | — | No minimum enforced by this release (an arbitrarily low ratio is accepted; it is the configuration's own responsibility to be physically sensible) | Accepted |
| `GC_Exec_Threshold` | double | — | Fraction of free pages that triggers GC; this is a configured *fraction*, distinct from the integer free-block threshold the runtime GC/WL unit actually compares against (the fraction is resolved to an integer block count once flash geometry is known, the same "resolved at construction time" pattern as the CMT entry-count check above) | Implemented |
| `GC_Block_Selection_Policy` | enum | `RGA` | **All six policies remain selectable: `RGA`, `GREEDY`, `RANDOM`, `RANDOM_P`, `RANDOM_PP`, `FIFO`** — approved release decision, confirmed unchanged this pass (no rejection logic exists or was added for any of them) | `RGA`: Qualified. `GREEDY`/`RANDOM`/`RANDOM_P`/`RANDOM_PP`/`FIFO`: **Accepted and Implemented, explicitly NOT qualified this release** — see `docs/SUPPORT_AND_LIMITATIONS.md`; comparative correctness/liveness/performance testing for these five is deferred, by explicit decision, not an oversight |
| `Use_Copyback_for_GC` | bool | — | Consulted by `GCAndWLUnitPageLevel` for GC-write page-validity bookkeeping | Accepted |
| `Preemptible_GC_Enabled` | bool | — | | Implemented |
| `GC_Hard_Threshold` | double | — | Where preemptible GC execution stops; must be less than `GC_Exec_Threshold` to be meaningful (not newly cross-validated this pass) | Accepted |
| `Dynamic_Wearleveling_Enabled` | bool | — | | Implemented |
| `Static_Wearleveling_Enabled` | bool | — | | Implemented |
| `Static_Wearleveling_Threshold` | unsigned int | — | Difference between min/max erase count that triggers static wear-leveling | Implemented |

### Suspend timing

| XML name | Type | Unit |
|---|---|---|
| `Preferred_suspend_erase_time_for_read`, `..._for_write`, `Preferred_suspend_write_time_for_read` | `sim_time_type` | ns |

### Flash channel / ONFI

| XML name | Type | Default | Notes | Status |
|---|---|---|---|---|
| `Flash_Channel_Count`, `Chip_No_Per_Channel` | unsigned int | — | | Implemented |
| `Flash_Channel_Width` | unsigned int | bytes | | Implemented |
| `Channel_Transfer_Rate` | unsigned int | MT/s | Legacy (`Flash_Comm_Protocol=NVDDR2`) always uses this value; a modern (`NVLPDDR4`) configuration derives its rate from `ONFI_Timing_Mode` instead, and an explicitly-stated `Channel_Transfer_Rate` there must exactly agree with the resolved mode's rate or `ValidateAndAbortOnError` rejects the mismatch (confirmed directly via round-trip testing of the ONFI SCA example) | Implemented, Qualified |
| `Flash_Comm_Protocol` | enum | `NVDDR2` | `NVDDR2` (legacy) or `NVLPDDR4` (ONFI 5.0/6.0) | Implemented, Qualified |
| `ONFI_Revision`, `ONFI_Protocol_Mode`, `ONFI_Timing_Mode` | enum/unsigned int | — | Only meaningful under `NVLPDDR4`; full detail in `docs/feature-guides/ONFI.md`, which remains the authoritative, more granular reference for this sub-area | Implemented, Qualified |
| `Onfi_Column_Address_Cycles`, `Onfi_Row_Address_Cycles` | unsigned int | `0` = unstated | Unstated resolves to the ONFI 6.0 reference default (2 column, 3 row); legacy NVDDR2 rejects these fields entirely | Implemented, Qualified |

### pSLC

See `docs/feature-guides/PSLC.md` for the authoritative, example-backed reference; summarized here for cross-reference:

| XML name | Type | Notes |
|---|---|---|
| `pSLC_Enabled` | bool | Default `false`; every field below parses unconditionally regardless |
| `pSLC_Reservation_Percent`, `pSLC_Read_Latency_ns`, `pSLC_Program_Latency_ns`, `pSLC_Erase_Latency_ns`, `pSLC_Max_Erase_Count` | unsigned int / `sim_time_type` | The four latency/endurance fields are mandatory once `pSLC_Enabled=true` — unlike `NVMeFDPMode`'s optional default, there is no implicit default for these; omitting any one is rejected |
| `pSLC_Fold_High_Watermark_Percent`, `pSLC_Fold_Low_Watermark_Percent` | unsigned int | Policy defaults |
| `pSLC_Idle_Fold_Enabled` | bool | **Parsed but has no runtime effect** — see `docs/SUPPORT_AND_LIMITATIONS.md` item 6 |
| `pSLC_Foldback_Reserve_Blocks_Per_Plane` | unsigned int | |

## NAND geometry and technology (`Flash_Parameter_Set`)

Source: `src/nvm_chip/FlashMemory/FlashParameterSet.h/.cpp`.

| XML name | Type | Unit | Notes | Status |
|---|---|---|---|---|
| `Flash_Technology` | enum | — | `SLC`, `MLC`, `TLC`, `QLC` | Implemented, Qualified |
| `CMD_Suspension_Support` | enum | — | `NONE`, `PROGRAM`, `PROGRAM_ERASE`, `ERASE` | Implemented |
| `Page_Read_Latency_LSB`/`CSB1`/`CSB2`/`MSB` | `sim_time_type` | ns | Per-pass read latency; which of the four are consulted depends on `Flash_Technology` (SLC uses one pass, QLC up to four) | Implemented, Qualified |
| `Page_Program_Latency_LSB`/`CSB1`/`CSB2`/`MSB` | `sim_time_type` | ns | Same pattern, for programming | Implemented, Qualified |
| `One_Shot_Programming_Enabled` | bool | — | Collapses the multi-pass program sequence for a wordline's page group (3 pages TLC, 4 QLC) into one operation, staged via `TSUBase::wordlineWriteBuffers` | Implemented, Qualified (the one-shot multiplane counter split is scheduling-dependent, not a defect — see `docs/SUPPORT_AND_LIMITATIONS.md` item 5) |
| `One_Shot_Program_Latency` | `sim_time_type` | ns | The single collapsed-sequence program latency, used only when one-shot is enabled | Implemented |
| `Block_Erase_Latency` | `sim_time_type` | ns | | Implemented |
| `Block_PE_Cycles_Limit` | unsigned int | cycles | | Implemented |
| `Suspend_Erase_Time`, `Suspend_Program_Time` | `sim_time_type` | ns | | Implemented |
| `Die_No_Per_Chip`, `Plane_No_Per_Die`, `Block_No_Per_Plane`, `Page_No_Per_Block` | unsigned int | — | Core geometry | Implemented, Qualified |
| `Page_Capacity` | unsigned int | bytes | | Implemented |
| `Page_Metadat_Capacity` | unsigned int | bytes | **Legacy misspelling ("Metadat") preserved deliberately**, same as `Data_Cache_DRAM_Data_Busrt_Size` above | Accepted |

## FDP, ZNS, pSLC, ONFI cross-reference

These four are tabulated at full parameter detail already — FDP via the
`NVMeFDPEnabled`/`NVMeFDPMode` rows above, ZNS via the `ZNS_*` rows
above (plus Table 3 below for ZNS *workload* fields), and pSLC via its
own subsection above. Nothing below repeats them; each also has a
deeper feature guide: `docs/FEATURES.md` §6-8, `docs/feature-guides/PSLC.md`,
`docs/feature-guides/ONFI.md`.

## DPU / JBOF / SplitFTL configuration

Source: `src/storage_subsystem/StorageSubsystemParameterSet.h/.cpp`
(topology selection), `src/split_ftl/DPUParameterSet.h/.cpp` (the DPU's
own parameters), wired together in `src/storage_subsystem/StorageSubsystemBuilder.cpp`.
Nesting: `Execution_Parameter_Set > Storage_Subsystem_Parameter_Set >
{ Device_Parameter_Set | DPU_Parameter_Set }`; `DPU_Parameter_Set` is
always parsed, even under `StorageType=SingleSSD`, where it is simply
never read by the builder.

### `Storage_Subsystem_Parameter_Set`

| XML name | Type | Default | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|
| `SSD_Device_Count` | unsigned int | `1` | No parser-level bound; the builder rejects `0` for JBOF/SplitFTLSimple with a named `PRINT_ERROR` ("requires at least one backend SSD"). No upper bound anywhere | Only consulted when `StorageType` is `JBOF`/`SplitFTLSimple`; ignored (with a printed notice) for `SingleSSD` | Implemented, Qualified (`test_jbof_topology.py`, `test_dpu_shared_engine.py`, `test_jbof_splitftl_parity.py`) |
| `StorageType` | enum (string) | `SingleSSD` | `SingleSSD`, `JBOF`, `SplitFTLSimple` (`SimpleSplitFTL` is also accepted as a read-only legacy alias — `SerializeToXml` always writes back `SplitFTLSimple`, never the alias). **An unrecognized string is silently ignored — the field just stays at its prior/default value, with no error or warning** | Selects which builder path runs | Implemented, Qualified. **Validation gap**: typo-tolerant in the wrong direction (silent, not loud) |
| `DPU_Parameter_Set` / `Device_Parameter_Set` (blocks) | nested | — | Structural passthrough to their own `DeserializeFromXml` | — | — |

### `DPU_Parameter_Set`

**JBOF and `SplitFTLSimple` are the same hardware under two name tags** — `StorageSubsystemBuilder::buildDpuStorageSubsystem` constructs identical components for both; only the display string passed as `Policy=` in the output (see Output Reference) differs. `tests/storage/test_jbof_splitftl_parity.py` enforces byte-identical result documents (modulo that one attribute and the provenance digest), 166/166.

**Two unrelated fields share the literal XML name `Data_Cache_Capacity`** — one here (the DPU's DRAM staging admission gate), one in `Device_Parameter_Set` (each backend SSD's own device-resident cache, documented in "Data cache" above). `test_data_cache_zero_capacity.py`/`test_cache_mixed_streams_writeback.py` exercise only the latter.

| XML name | Type | Default | Unit | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|---|
| `RDMA_Bandwidth` | double | `4.0` | GB/s | `std::stod`; **validated at simulation start**: `RDMANetwork::ValidateSimulationConfig()` throws if `<= 0.0` | `RDMANetwork` serialization time | Implemented, Qualified (`test_t5_pcie_propagation_delay.py`) |
| `RDMA_Latency` | unsigned int | `1000` | ns | `std::stoul`, no bound | One-way, per RDMA message, independent of PCIe delays | Implemented, Qualified (`test_t5_pcie_propagation_delay.py`) |
| `RDMA_MTU` | unsigned int | `4096` | bytes | **Validated**: `RDMANetwork::ValidateSimulationConfig()` throws if `==0` | Packetization boundary for serialization time | Implemented, not independently qualified |
| `RDMA_Packet_Overhead` | unsigned int | `0` | bytes/packet | No validation | Added per MTU packet | Implemented, not independently qualified |
| `RDMA_NIC_Processing_Delay` | unsigned int | `0` | ns | No validation. **Charged twice per message** (once per RNIC traversal) | `RDMANetwork::SendMessage` | Implemented, not independently qualified |
| `NVMeOF_Target_Processing_Delay` | unsigned int | `0` | ns | No validation | Read-path per-request processing delay | Implemented (structurally exercised by every JBOF/SplitFTL test) |
| `NVMeOF_Target_Write_Processing_Delay` | unsigned int | — | ns | No validation. **If this element is absent, the parser copies `NVMeOF_Target_Processing_Delay`'s value into it after the parse loop** — a deliberate legacy-compatibility fallback, not a bug: a config with only the read delay set silently gets the same delay for writes | Write-path delay | Implemented |
| `NVMeOF_Write_Completion_Coalescing_Delay` | unsigned int | `0` (disabled) | ns | **Cross-validated**: must be zero iff `..._Threshold` is also zero (both-zero or both-nonzero; `DPUHostInterface::ValidateSimulationConfig` throws otherwise) | Arms a coalescing timer | Implemented, not independently qualified |
| `NVMeOF_Write_Completion_Coalescing_Threshold` | unsigned int | `0` | completions | Same zero/nonzero pairing; must also be `<` the completion-queue depth, which is a **hard-coded `1024`** in the builder, not XML-exposed | — | Implemented, not independently qualified |
| `NVMeOF_Write_Completion_Coalescing_Min_InFlight` | uint16 | `2` | in-flight | **Validated**: must be nonzero | Coalescing gate condition | Implemented, not independently qualified |
| `Data_Cache_Mode` | string | `"WRITE_THROUGH"` | Only the literal `"WRITE_BACK"` selects write-back; **every other value, including a typo, silently resolves to WRITE_THROUGH** — no error on an unrecognized string | Governs early-ACK-on-write timing in `DataCache` | Implemented, Qualified (`test_jbof_splitftl_parity.py`, both modes compared) |
| `Backend_Queue_Depth` | unsigned int | `64` (`kDefaultBackendQueueDepth`) | NVMe queue-pair slots | `0` is a sentinel for "unstated," resolved via `SplitFTLComponents::ResolveBackendQueueDepth` (the same resolver the physical-config digest uses, so they cannot disagree). **A value is narrowed to `uint16_t` before the sentinel check** — an out-of-16-bit-range depth wraps silently. Builder requires the *resolved* depth `>= 2` | Sets each backend's own `IO_Queue_Depth` | Implemented, Qualified (`test_dpu_backend_scaling.py`, `test_dpu_request_flow.py`, `test_t3_physical_config_digest.py`, `test_t6_dpu_cqe_processing_delay.py`, `test_t8_*`) |
| `Queue_Fetch_Size` | uint16 | `2048` | commands | `std::stoull` cast to `uint16_t` (silent truncation on overflow); builder requires `>= 1`. **Explicitly distinct and independently owned from the backend SSD's own `Queue_Fetch_Size`** in `Device_Parameter_Set` (default 256) — this was a real, fixed bug (Q-03) where one value drove both | DPU's own host-facing NVMe submission-queue window | Implemented, Qualified (`test_queue_fetch_size.py`, `test_dpu_request_flow.py`, `test_dpu_backend_scaling.py`); echoed in the result document |
| `JBOF_Logical_Page_Size` | unsigned int | `0` (= use backend's page size) | bytes | **Strictly validated**: if nonzero, must be a multiple of `SECTOR_SIZE_IN_BYTE` AND exactly equal the backend's `Page_Capacity`, or rejected naming both sizes — `0` and the backend's own page size are the only two configurations that ever succeed | `DpuPageSplitter`/`DpuRequestEngine`'s `blocks_per_page` | Implemented, Qualified (`test_jbof_topology.py`, `test_dpu_shared_engine.py`, `test_jbof_splitftl_parity.py`, `test_pslc_e2e_correctness.py`) |
| `Data_Cache_Capacity` | unsigned int | `1073741824` (1 GiB) | bytes | `std::stoul`, no bound | DPU-side `DataCache::CanAcceptMoreUserIO` admission gate | Implemented (real backpressure); not independently qualified for this specific field |
| `Data_Cache_DRAM_Row_Size` / `..._Data_Rate` / `..._Data_Busrt_Size` (misspelling deliberate, same as the device-level field of the same name) / `..._tRCD` / `..._tCL` / `..._tRP` | unsigned int | `8192` / `2133` / `8` / `14` / `14` / `14` | bytes / MT/s / bytes / cycles | No validation (the DPU-side DRAM model does not share the positivity/geometry checks Task 1 of this release added to the device-level fields of the same name) | DPU-side `DataCache::calculateDRAMDelay` via the shared `Utils::EstimateDramAccessTime` | Implemented; not independently qualified (parity tests hold these fixed) |
| `DPU_Core_Count` | unsigned int | `0` (finite-core model disabled) | cores | No validation at all. `0` is the deliberate backward-compatibility sentinel — byte-identical to a configuration that predates the DPU compute-contention model entirely | `DpuRequestEngine`'s core-contention model; no effect unless `DPU_Processing_Time_Per_Fragment_ns` is also nonzero. **Lives in `DPU_Parameter_Set`, not `Device_Parameter_Set` as `docs/FEATURES.md` §10 currently states — that is a documentation error in that file, not in the source** | Implemented, Qualified (`test_dpu_core_contention.py`, `test_dpu_core_timing_precision.py`) |
| `DPU_Processing_Time_Per_Fragment_ns` | `sim_time_type` | `0` | ns | Validated via the shared bounded-delay parser (0-1e9 ns, digits only) | Flat per-fragment cost charged against the soonest-free core; no effect while `DPU_Core_Count==0` | Implemented, Qualified (same two tests as above); same FEATURES.md §10 location caveat applies |
| `Backend_PCIe_Topology` | enum (string) | `STAR` | `STAR` or `DEDICATED`; **an unrecognized value silently leaves the field unchanged** — same validation gap as `StorageType` | Shared-switch-and-link vs. one-dedicated-link-per-backend | Implemented. `STAR` qualified via `tests/nvme/cases/M01_splitftl_multi_device_qd4.json`; **`DEDICATED` has no dedicated regression test found** |
| `Backend_PCIe_Lane_Bandwidth` | double | `4.0` | GB/s | No validation anywhere — `PCIeLink::ValidateSimulationConfig()` is an empty no-op | Feeds every backend `PCIeLink` | Implemented; not independently qualified by name |
| `Backend_PCIe_Lane_Count` | unsigned int (cast to `int`) | `4` | lanes | **No validation** — a configured `0` reaches a modulo-by-lane-count computation in `PCIeLink` with no guard against division/modulo by zero (latent risk, not observed to fire in any reviewed test) | Same `PCIeLink` objects | Implemented; unvalidated; not independently qualified |
| `Backend_PCIe_Propagation_Delay` | `sim_time_type` | `0` | ns, one-way, per message | Bounded-delay parser (0-1e9 ns) | Independent of `Host_PCIe_Propagation_Delay` and `RDMA_Latency` | Implemented, Qualified (`test_t5_pcie_propagation_delay.py`, proves additive composition with the host-facing delay) |
| `Backend_CQE_Processing_Delay` | `sim_time_type` | `1000` (**deliberately nonzero** — an instant-consuming DPU was never the intent) | ns, per backend completion entry (not per host request) | Bounded-delay parser | `DeviceManagerBackendQueuePair::ConsumeCompletionEntry` | Implemented, Qualified (`test_t6_dpu_cqe_processing_delay.py`, proves one delay per fragment, not per host request) |

Parser structural notes: duplicate-element detection and field-order independence are both explicit and qualified (`test_t8_duplicate_parameter_warning.py`, `test_t8_field_order_independence.py`); the entire `DeserializeFromXml` body is wrapped in one `try/catch`, so a deeper, more specific rejection message (e.g. from the bounded-delay parser) may be masked by one generic "Error in the DPU_Parameter_Set!" depending on whether `PRINT_ERROR` re-prints the caught exception's text.

## Workload configuration (`IO_Flow_Parameter_Set_*`, `Stream_Details`)

Source: `src/host/IOFlows/IOFlowParameterSet.h/.cpp` (the shared base
and the `Synthetic`/`ZNS`/`TraceBased` subclasses),
`src/storage_subsystem/StreamParameterSet.h/.cpp`. Top-level structure:
`MQSim_IO_Scenarios > IO_Scenario > IO_Flow_Parameter_Set_{Synthetic,Trace_Based,ZNS_Synthetic,KvGen,Moe,KV_Session}`,
one or more per scenario (up to `NVME_MAX_IO_QUEUE_ID`=254, not the
README's stated 8 — see discrepancies below). **`StreamParameterSet`
and a flow's `Stream_Details` are the identical mechanism, not two
separate configuration surfaces** — every `IOFlowParameterSet` subclass
holds one `StreamParameterSet Stream_Details` member, confirmed end to
end from XML parse through to `StorageSubsystemBuilder`'s and
`HostSystem`'s consumption of that same object.

**Error-handling caveat that applies to every enum field in this
section**: an unrecognized enum value routes through `PRINT_ERROR`,
which writes to stderr, **calls `std::cin.get()` (blocks on a
keystroke), then `exit(1)`** — in a non-interactive context (CI, a
script) a bad config does not just fail, it hangs waiting for console
input before it can exit. Duplicate-element detection
(`Utils::WarnOnDuplicateXmlElements`) only ever warns (non-fatal); it
never catches an *unrecognized* element name, which is why a dead
field like `<Intensity>` (present in nearly every shipped example XML,
read by no parser anywhere in the tree) survives silently.

### Table 1 — Common `Stream_Details` fields (every flow type)

| XML name | Type | Default | Unit | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|---|
| `Device_Level_Data_Caching_Mode` | enum | `TURNED_OFF` | — | `TURNED_OFF`, `READ_CACHE`, `WRITE_CACHE`, `WRITE_READ_CACHE` (case-insensitive). Unrecognized → `PRINT_ERROR` | Per-stream cache mode; the SIMPLE cache manager only actually implements `TURNED_OFF`/`WRITE_CACHE` (documented in "Data cache" above) | Implemented, Qualified |
| `Channel_IDs`, `Chip_IDs`, `Die_IDs`, `Plane_IDs` | comma-separated uint32 lists | empty | — | Must be a subset of the device's own `0..N-1` range for that axis, or `PRINT_ERROR` ("Invalid ... ID specified for I/O flow ..."); re-sorted/de-duplicated via `std::set` regardless of input order | Resource partitioning in the builder | Implemented, Qualified. **Parsing bug**: fixed `char tmp[1000]` buffer with `strncpy` (no guaranteed null-termination) and raw `strtok`/`std::stoi` — a list text ≥1000 chars is UB; a leading `-` is accepted by `std::stoi` and only caught later, indirectly, by the range check |
| `Initial_Occupancy_Percentage` | unsigned int | **uninitialized if the element is omitted** (no member default) | % | `0`-`100` inclusive (negative explicitly caught before the unsigned wrap; `>100` → `PRINT_ERROR`). **README's stated range "1 to 100" is wrong — `0` is explicitly used and accepted in shipped ZNS/FDP examples** | Preconditioning fill ratio | Implemented, Qualified |
| `Host_Completion_Check_Mode` | enum | `POLLING` | — | `POLLING`, `INTERRUPT` (case-insensitive). **Unrecognized text is silently ignored — no error branch at all, unlike every other enum in this section** | **Accepted and stored only — confirmed to have zero behavioral effect.** Completion-delay behavior is driven entirely by whether `Host_Completion_Check_Delay` is zero, independent of this flag | Accepted only |
| `Host_Completion_Check_Delay` | `sim_time_type` | `0` | ns | **Validation gap**: bare `std::stoull`, no leading-minus guard (unlike the sibling field below) — a negative value silently wraps to a huge delay with no diagnostic | Added to end-to-end latency | Implemented, Qualified (`test_t6_completion_detection_delay.py`) |
| `Host_Request_Submission_Delay` | `sim_time_type` | `1000` | ns | Same unguarded `std::stoull` gap | Delays command submission, per split child command | Implemented |
| `Priority_Class` | enum (plain C enum, on the flow root, not `Stream_Details`, but shared by every flow type) | **uninitialized if omitted** | — | `URGENT`, `HIGH`, `MEDIUM`, `LOW` (case-insensitive). Unrecognized → `PRINT_ERROR` | Only consulted under an NVMe host interface (`TSUPriorityOutOfOrder`) | Implemented |
| `FDPReclaimGroupIdentifier`, `FDPPlacementHandle` | uint16 (flow root) | `0` | — | Parsed via unchecked `std::stoi` | **Implemented only for Synthetic and ZNS flows.** Trace-Based, KV_Session, KvGen, and Moe never read these elements into their own members — a value in the XML is silently accepted and dropped for those flow types (KvGen/KV_Session/Moe additionally *reject* a nonzero value outright via `RequireDefaultFdpFields`, specifically so the config doesn't look configured when it isn't; Trace-Based has no such guard and just drops it silently) | Implemented (Synthetic/ZNS only); Accepted-only-then-ignored or Unsupported (nonzero) elsewhere |

Two `StreamParameterSet` fields, `Address_Range_Start`/`Address_Range_End`, are declared but **not currently configurable from XML at all** — no parser anywhere assigns them; a downstream range check in the builder that reads `Address_Range_End` can therefore never fire from a workload file today.

### Table 2 — Synthetic-only fields (`IO_Flow_Parameter_Set_Synthetic`)

No `RequireKnownElements` call exists for this class — any unrecognized element (e.g. `<Intensity>`, present in essentially every shipped example) is silently accepted and ignored.

| XML name | Type | Default | Unit | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|---|
| `Working_Set_Percentage` | unsigned int | `0` | % | Intended 1-100; **clamped to 100 at consumption time with no warning** if `>100` or `<1` — not rejected at parse time | Scales the addressable end-LBA | Implemented |
| `Synthetic_Generator_Type` | enum | `QUEUE_DEPTH` | — | `BANDWIDTH`, `QUEUE_DEPTH`. Unrecognized → `PRINT_ERROR` | Chooses the pacing model | Implemented |
| `Read_Percentage` | **`char`, not `unsigned int`** | `0` | % | Parsed via the 32-bit helper then narrowed into a signed `char` with no upper-bound check — **values beyond 127 overflow the narrowing conversion**. `0` is valid and used (e.g. an append-only ZNS write workload); README's stated range "1 to 100" is wrong | Read/write split | Implemented |
| `Address_Distribution` | enum | `RANDOM_UNIFORM` | — | `STREAMING`, `RANDOM_HOTCOLD`, `RANDOM_UNIFORM`. **`MIXED_STREAMING_RANDOM` exists in the C++ enum but is not a recognized XML string anywhere in this parser** — contrary to README's claim, supplying it is a fatal `PRINT_ERROR`. **Forcibly overwritten to `STREAMING` for every ZNS flow at load time** (with a printed warning if the XML asked for something else) | — | Implemented (non-ZNS); overridden (ZNS) |
| `Percentage_of_Hot_Region` | `char` | `0` | % | Same narrowing/no-upper-bound caveat as `Read_Percentage`; only meaningful under `RANDOM_HOTCOLD` | — | Implemented when active |
| `Generated_Aligned_Addresses` | bool | `false` | — | Lax parsing: only the literal `"FALSE"` (case-insensitive) is false, **everything else — including garbage text — is true** (does not use the hardened boolean parser defined in the same file) | **Latent division-by-zero** if `true` and `Address_Alignment_Unit=0` — no cross-field guard | Implemented |
| `Address_Alignment_Unit` | unsigned int | `0` | sectors | No positivity check | Only consulted if aligned addresses are enabled | Implemented |
| `Request_Size_Distribution` | enum | `FIXED` | — | `FIXED`, `NORMAL`. Unrecognized → `PRINT_ERROR` | `NORMAL` additionally needs `Variance_Request_Size`, floored at 1 sector | Implemented |
| `Average_Request_Size` | unsigned int | `0` | sectors | No positivity check | **Division-by-zero risk**: `0` with `Synthetic_Generator_Type=BANDWIDTH` and nonzero `Bandwidth` divides by zero computing the inter-arrival time; unguarded | Implemented |
| `Variance_Request_Size` | unsigned int | `0` | sectors | Non-negative enforced | Only used under `NORMAL` | Implemented |
| `Seed` | int | `0` | — | **README claims "all positive integer values"; the parser enforces nothing of the kind** — bare `std::stoi`, 0 and negative both accepted | Seeds up to 6 independent generator instances | Implemented |
| `Average_No_of_Reqs_in_Queue` | unsigned int | `0` | requests | 32-bit hardened parse | Only meaningful under `QUEUE_DEPTH` | Implemented, Qualified (`test_flow_parameter_parsing.cpp`) |
| `Bandwidth` | uint64 | `0` (sentinel: unused) | bytes/s | 64-bit hardened parse. **Historical defect, now fixed**: used to parse via `std::stoi` into an `unsigned int`, so the canonical 8 Gb/s throughput value (8,000,000,000) overflowed and crashed every canonical-throughput workload | Only meaningful under `BANDWIDTH` | Implemented, Qualified (`test_flow_parameter_parsing.cpp`, exact-value and overflow-rejection locked in by name) |
| `Stop_Time` | `sim_time_type` | `0` | ns | Unguarded `std::stoll` — a negative value silently becomes a huge unsigned delay | Mutually exclusive in effect with `Total_Requests_To_Generate`: if `>0`, the request count is never consulted. **`Stop_Time=0` and `Total_Requests_To_Generate=0` together generate zero requests, not an unbounded flow** | Implemented |
| `Total_Requests_To_Generate` | unsigned int | `0` | requests | 32-bit hardened parse | Only consulted if `Stop_Time=0` | Implemented |

### Table 3 — ZNS workload-specific fields (`IO_Flow_Parameter_Set_ZNS_Synthetic`, extends Table 2 + Table 1)

Requires the target device's `BlockManagementMode=ZNS`; using this tag against a non-ZNS device (or the plain Synthetic tag against a ZNS device) is a fatal, explicit `PRINT_ERROR`.

| XML name | Type | Default | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|
| `ZNS_Active_Zones` | uint16 | `0` | Bare `std::stoi` cast to `uint16_t`, no bound check | Combined with `ZNS_Starting_Zone_Id` to compute the flow's LBA range | Implemented |
| `ZNS_Starting_Zone_Id` | uint32 | `0` | Bare `std::stoul`, no bound check | Same | Implemented |
| `ZNS_Use_Zone_Append`, `ZNS_Reset_When_Full` | bool | `false` | Same lax true/false parsing as `Generated_Aligned_Addresses` | **Accepted/stored on the parameter set; not found consumed by the host-side flow files** — actual append-vs-write behavior comes from the `Zone_Mgmt_Script`'s own op kind, a separate mechanism. Flag as accepted-only / runtime effect not confirmed from the host side | Accepted only (host side) |
| `ZNS_Preconditioning_Distribution` | enum | `STREAMING` | Only `STREAMING` or `RANDOM_UNIFORM` — anything else (including `RANDOM_HOTCOLD`) is a fatal `PRINT_ERROR` naming it unimplemented (tracked as N-22) | **Deliberately independent** of `Address_Distribution` (pinned to `STREAMING` for host I/O on ZNS); governs only which zones preconditioning fills | Implemented |
| `Zone_Mgmt_Script` (container of `<Op>` entries: `Op_Kind` ∈ `WRITE`/`READ`/`ZONE_MGMT_SEND`/`ZONE_MGMT_RECV`/`ZONE_APPEND`, `Action` ∈ `OPEN`/`CLOSE`/`FINISH`/`RESET`/`REPORT_ZONES`, `LBA`/`Zone_Slba`, `Sectors`) | structural block | empty | Replayed once, before the normal generator starts, against the device's `ZoneManager`. **An unknown `Op_Kind`/`Action` is non-fatal** — just a printed warning, unlike almost every other enum in this section | No-op if the script is empty or no zone manager is wired in | Implemented, Qualified (`tests/zns/` suite, `C05_report_zones` exercises `REPORT_ZONES` specifically) |

### Table 4 — Trace-based-only fields (`IO_Flow_Parameter_Set_Trace_Based`)

| XML name | Type | Default | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|
| `File_Path` | string | `""` | Must be a readable ASCII trace file at `StartSimulation` time, or a fatal `PRINT_ERROR` | — | Implemented |
| `Percentage_To_Be_Executed` | int | **uninitialized if omitted** | Intended 1-100; `>100` clamped to 100 with a printed (non-fatal) message. **Only takes effect when `Relay_Count==1`** — see next row | Depends on `Relay_Count` | Implemented, conditionally dead |
| `Relay_Count` | int | **uninitialized if omitted** | `0` is silently accepted and produces zero requests. **The single most important undocumented cross-field rule in this surface**: `IOFlowTraceBased::StartSimulation` honors `Percentage_To_Be_Executed` only when `Relay_Count` is exactly `1`; any other value (`0`, `2`, `3`, …) replays the entire trace file that many times and `Percentage_To_Be_Executed` is silently, completely ignored — no warning | Governs which of the two fields actually controls run length | Implemented |
| `Time_Unit` | enum | **uninitialized if omitted** | `PICOSECOND`, `NANOSECOND`, `MICROSECOND`. Unrecognized → `PRINT_ERROR` | Governs how the trace's arrival-time column is interpreted | Implemented |

**ASCII trace line format** (confirmed in `src/host/IOFlows/ASCII_Trace_Definition.h`): exactly 5 space-delimited fields, `<Arrival_Time> <Device_Number> <Starting_LBA> <Size_in_Sectors> <Type>`; a line with any other field count silently terminates trace reading (treated as EOF, not an error). `Device_Number` is read but unused for addressing. `Type`: `0`=WRITE, `1`=READ, `2`=TRIM/deallocate — **type code 2 exists, is parsed, and is exercised by `tests/storage/test_nvme_trim.py`, but is not mentioned in README's description of the trace format at all** (README documents only 0/1). Arrival times across the file must be monotonically non-decreasing or a fatal `PRINT_ERROR` fires both at load and at end-of-run.

### README.md "MQSim Workload Definition" — verified discrepancies

Checked line-by-line against the current source, since Task 4 of this
pass requires the source to be the authority. Confirmed accurate except:

1. **"up to 8 different workloads within each IO_Scenario tag" is stale** — the real ceiling is `NVME_MAX_IO_QUEUE_ID`=254 (`src/communication/CommunicationDefinitions.h`), enforced with an explicit `throw`.
2. README shows the legacy flat parameter layout (fields as direct children of the flow element); every shipped example and test instead uses the nested `<Stream_Details>` wrapper, which README never shows.
3. `Initial_Occupancy_Percentage` range is documented as "1 to 100"; the real, used, accepted range is 0-100 inclusive.
4. `IO_Flow_Parameter_Set_ZNS_Synthetic` and all of Table 3 above are entirely absent from README's workload section.
5. `FDPReclaimGroupIdentifier`/`FDPPlacementHandle` are present in nearly every shipped synthetic example and are undocumented in README.
6. `Host_Completion_Check_Mode`/`..._Delay`/`Host_Request_Submission_Delay` are present in every shipped `<Stream_Details>` block and are entirely absent from README's parameter list.
7. `Address_Distribution`'s documented range includes `MIXED_STREAMING_RANDOM`, which is **not actually a reachable XML value** (see Table 2).
8. The trace format description omits type code `2` (TRIM/deallocate).
9. `Seed`/`Read_Percentage`/`Percentage_of_Hot_Region`'s documented bounds are not actually enforced by the parser, and `0` is valid/used for the latter two, contradicting README's stated "1 to 100."

Everything else in README's Trace-Based and Synthetic parameter
descriptions (Priority_Class range, Channel/Chip/Die/Plane_IDs
semantics, Working_Set_Percentage/Synthetic_Generator_Type/Request_Size_Distribution/
Average_Request_Size/Variance_Request_Size/Bandwidth/Stop_Time/Total_Requests_To_Generate
descriptions) matches the source accurately and is not repeated here.

## KV and MoE workload configuration

Source: `src/host/IOFlows/IOFlowParameterSetKvGen.h/.cpp`,
`IOFlowParameterSetMoe.h/.cpp`, and (not a separate file — it lives
alongside the Synthetic/ZNS/TraceBased classes)
`IOFlowParameterSet.h/.cpp`'s own `IOFlowParameterSetKVSession`. All
three additionally accept the shared base elements in Table 1 above,
with one restriction: `FDPReclaimGroupIdentifier`/`FDPPlacementHandle`
are accepted only at the value `0` for all three — a nonzero value is
explicitly **rejected** (`RequireDefaultFdpFields` throws), specifically
so the XML never looks configured when the device will never see the
value. A `<Seed>` element under `IO_Flow_Parameter_Set_Moe` is now
accepted and parsed unconditionally, but it only has an actual effect
under `Placement=RANDOM`, the one policy that draws a genuine random
permutation; every other `Placement` policy for this flow is fully
deterministic and silently ignores a configured seed entirely, since
there is nothing for it to seed.

### KvGen (`IO_Flow_Parameter_Set_KvGen`)

Validation architecture note: `IOFlowKvGen::ValidateSimulationConfig()`
is an **empty function body**. Every cross-field/range check instead
lives in `DeserializeFromXml` or `StartSimulation`, so a bad KvGen
config fails one simulation phase later than an equivalent MoE
mistake.

| XML name | Type | Default | Unit | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|---|
| `Trace` | string | `""` (required) | path | Empty → `PRINT_ERROR` | — | Implemented |
| `Trace_Format` | string | `AUTO` | — | `AUTO`\|`MOONCAKE`\|`QWEN_BAILIAN` (exact case). Unknown → `PRINT_ERROR` | — | Implemented |
| `Block_Tokens` | uint32 | `16` | tokens | Must agree with the trace's own chunking or the engine throws | — | Implemented |
| `Time_Scale` | double | `1.0` | trace-unit → seconds | Must be `>0`. **Mutually exclusive with `Trace_Time_Unit`** — both present is a fatal error | — | Implemented |
| `Trace_Time_Unit` | string | unset | — | `ns`\|`us`\|`ms` (lower-cased compare); resolves to a `Time_Scale` | Mutually exclusive with explicit `Time_Scale` | Implemented |
| `Arrival_Model` | string | `""` | — | Only `AS_RECORDED` accepted. **Validated then discarded** — `StartSimulation` hardcodes `ArrivalModel::AS_RECORDED` regardless of this field's parsed value | — | Accepted/validated, not actually threaded through (harmless since only one value is legal) |
| `Limit` | uint64 | `0` (whole trace) | requests | — | `workloadDone()` gate | Implemented |
| `Model` | string | `qwen3-8b` | — | `dsv4`,`dsv3`,`dsv2-lite`,`qwen3-8b`,`qwen3-32b`,`llama3-8b`,`llama3-70b` (exact case) | Only consulted if `Bytes_Per_Token==0`; unknown model + no override → `PRINT_ERROR` | Implemented |
| `Bytes_Per_Token` | uint64 | `0` (derive from `Model`) | bytes | If resolved value is still 0 → `PRINT_ERROR` (the historical SIGFPE-at-startup defect this guards) | Overrides `Model`'s geometry lookup | Implemented |
| `Retain_GB` | double | `30.064771072` | GB (×1e9 B) | `>=0` | Cache retention budget | Implemented |
| `Eviction` | string | `LRU` | — | `ARENA_WRAP`\|`LRU`, **exact case** (no uppercasing, unlike most other enums here) | Checked in `StartSimulation`, not at parse time | Implemented |
| `Alloc_Granularity` | uint32 | `4096` | bytes | No explicit zero-check | — | Implemented |
| `Max_IO_Sectors` | uint32 | `1024` | 512B sectors | **No range/zero validation** — unlike MoE's identically-named field, which does validate | — | Implemented; validation gap vs. MoE |
| `Fs_Model` | string | `ext4` | — | `ext4`\|`none`. Unknown → `PRINT_ERROR`. `ext4` also hardcodes a 5s commit interval (not configurable) | — | Implemented |
| `Gpu_Tier_Tokens` | uint64 | `0` (no GPU tier) | tokens | — | `gpu_tier_bytes = tokens × bytes_per_token` | Implemented |
| `Dispatch_Put_us`, `Unlink_Overhead_us`, `Unlink_mbps` | double | `86.0` / `115.3` / `12280.0` | µs / µs / MB/s | `>=0` | **Zeroed when `Gpu_Sched=true`** | Implemented |
| `Read_Svc_Overhead_us`, `Read_Svc_Bandwidth_mbps` | double | `38.4` / `18566.0` | µs / MB/s | `>=0` | **Forced to 0 when `Gpu_Sched=true`** (prevents double-charging the device) | Implemented, conditionally inert |
| `IO_Threads` | uint32 | `4` | threads | — | — | Implemented |
| `Max_Concurrent_Requests` | uint32 | `0` (unbounded) | requests | **Required non-zero when `Gpu_Sched=true`** (parse-time error otherwise) | — | Implemented |
| `Saturate_Admission` | bool | `false` | — | Standard true/false/1/0 | Only meaningful if `Max_Concurrent_Requests!=0` | Implemented |
| `Prefill_Fixed_ms`, `Prefill_Tok_Per_s`, `Tpot_ms`, `Decode_Start_ms` | double | `0.0` | ms / tok/s / ms/token / ms | `>=0` | **Superseded once `Gpu_Sched=true`** by the scheduler's own step model; implemented only in scalar mode | Implemented (scalar mode only) |
| `Save_Decode_Cache` | bool | `false` | — | — | Gates `DECODE_PUT` emission and end-of-`Limit` flush | Implemented |
| `Max_Output_Tokens`, `Force_Output_Tokens` | uint32 | `0` | tokens | **Mutually exclusive** — both nonzero throws inside the engine's own `Configure()` | — | Implemented |
| `Immediate_Visibility` | bool | `false` | — | — | **Diagnostic escape hatch only** — removes the device from the reuse decision; not a modeling option | Implemented (debug use only) |
| `Gpu_Sched` | bool | `false` | — | Requires `Max_Concurrent_Requests!=0` | Also unconditionally forces `closed_loop_reads=true` regardless of this flag | Implemented |
| `Sched_Token_Budget`, `Gpu_KV_Tokens`, `Sched_Pipeline_Steps`, `Sched_Block_Tokens`, `Sched_Prefill_Tok_Per_s`, `Decode_Base_ms`, `Decode_ms_Per_1k`, `Connector_ms_Per_Chunk` | uint32/uint64/double | `2048`/`0`/`2`/`16`/`4780.0`/`10.1685`/`0.0903`/`2.1441` | tokens/tokens/passes/tokens/tok-s/ms/ms-per-1k/ms-per-chunk | **Only active when `Gpu_Sched=true`**, inert otherwise. `Sched_Prefill_Tok_Per_s=0` divides by zero (header comment: caused `inf` TTFTs in the first closed-loop run) | — | Implemented, conditional |
| `Latency_Out` | string | `""` | path | Written only when `Gpu_Sched=true` AND non-empty | Per-scheduled-request CSV (see Output Reference) | Implemented, conditionally inert |

### KV_Session (`IO_Flow_Parameter_Set_KV_Session`)

Validation architecture note: essentially every cross-field/range check
here lives in `IOFlowKVSession::ValidateSimulationConfig` (called before
`StartSimulation`), not in the parser.

| XML name | Type | Default | Unit | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|---|
| `Address_Layout_Seed` | uint32 | `0` (identity layout) | — | — | Affine permutation of the prefix pool | Implemented |
| `Session_Slot_Index` | uint32 | `0` | — | Must be `< Active_Session_Slots`, validated | — | Implemented |
| `Active_Session_Slots` | uint32 | `1` | — | Must be nonzero; `× Wave_Count` must not overflow `unsigned int` | — | Implemented |
| `Layers_Per_Session` | uint32 | `32` | layers | `>0` | Combines into prefix size | Implemented |
| `Requests_Per_Layer` | uint32 | `64` | requests | `>0` | Same | Implemented |
| `Request_Size_Sectors` | uint32 | `256` (128 KiB) | 512B sectors | `>0` | Same | Implemented |
| `Max_Outstanding_Requests` | uint32 | `32` | requests | `>=1` | Per-session queue depth | Implemented |
| `Compute_Interval_Nano_Sec` | uint64 | `1562500` (1.5625 ms) | ns | No explicit lower bound (0 not refused) | Gates layer-to-layer advance | Implemented |
| `First_Wave_Start_Nano_Sec` | uint64 | `0` | ns | — | — | Implemented |
| `Wave_Interval_Nano_Sec` | uint64 | `0` | ns | Must be nonzero if `Wave_Count>1` | — | Implemented |
| `Wave_Count` | uint32 | `1` | waves | — | Combines with `Active_Session_Slots` for the overflow check | Implemented |
| `Address_Space_Start_Sector`, `Address_Space_Sector_Count` | uint64 | `0` | sectors | `Sector_Count=0` falls back to this flow's own partition; otherwise cross-checked against the exact number of sectors `Wave_Count × Active_Session_Slots` prefixes need, and **rejected with a hard failure (not a warning) if capacity is too small** — fixes a prior, real silent-prefix-aliasing defect | — | Implemented, Qualified |
| `Record_Path_Prefix` | string | `""` (disables all record/capture output) | path prefix | — | Reused verbatim for both the records (`.requests/.layers/.sessions.csv`) and the capture (`.trace`/`.sidecar.csv`) files — no separate knob for the two | Implemented |

### MoE (`IO_Flow_Parameter_Set_Moe`)

Validation architecture note: `IOFlowMoe::ValidateSimulationConfig()`
is fully populated and front-loads nearly every structural check,
unlike KvGen.

| XML name | Type | Default | Unit | Accepted values / validation | Dependencies | Status |
|---|---|---|---|---|---|---|
| `Trace` | string | `""` (required) | path | Empty → `PRINT_ERROR` | — | Implemented |
| `Model` | string | `dsv2-lite` | — | `dsv2-lite`\|`qwen3-30b-a3b`, **exact case**. Unknown → `PRINT_ERROR` | — | Implemented |
| `Limit` | uint64 | `0` (whole capture) | steps | — | — | Implemented |
| `Gpu_Cache_Experts` | uint32 | `0` (tier off) | experts (per layer if `Gpu_Cache_Per_Layer`) | If per-layer, must be `<=` the resolved model's experts-per-layer, or a pool that can never fill is rejected | Depends on `Model`, `Gpu_Cache_Per_Layer` | Implemented |
| `Gpu_Cache_Per_Layer` | bool | **`true`** (deliberately differs from the underlying library's own default of `false`, to match the reference deployment's one-pool-per-layer reality) | — | — | — | Implemented |
| `Host_Cache_Experts` | uint32 | `0` (tier off) | experts | — | — | Implemented |
| `Gpu_Policy` | string | `LRU` | — | `LRU`\|`FIFO`\|`LFU`, exact case. **`OPTIMAL` is explicitly refused by name** (Belady needs future references nothing supplies; would silently degrade to FIFO while claiming to be the ceiling) | — | Implemented. **There is no `Host_Policy` XML element at all** — the engine's host/CPU tier eviction is hardcoded to LRU, unconfigurable from XML |
| `Max_IO_Sectors` | uint32 | `256` | 512B sectors | **Explicitly validated** `>0` and `<=65535` (NVMe NLB ceiling) — unlike KvGen's identically-named, unvalidated field | — | Implemented |
| `Alloc_Granularity` | uint32 | `4096` | bytes | `>0` | — | Implemented |
| `Xfer_KiB` | uint32 | `1024` | KiB | `>0` | Loader's own read size, splits independently of `Max_IO_Sectors` | Implemented |
| `Placement` | string | `STORE_ORDER` | — | `STORE_ORDER`\|`LAYER_MAJOR`\|`EXPERT_MAJOR`\|`RANDOM`\|`HASH_PARTITION`\|`HOT_COLD`, exact case | `STORE_ORDER` requires `Store_Order`; `HOT_COLD` requires `Regions>=2`; `Ssd_Count>1` requires a derived stride from `Max_IO_Sectors` | Implemented |
| `Store_Order` | string | `""` | path | CSV `layer,expert` rows; required and parsed only under `Placement=STORE_ORDER` | — | Implemented |
| `Fs_Model` | string | `none` (differs from KvGen's `ext4` default) | — | `none`\|`ext4`. **Incompatible with `Ssd_Count>1`** — both set throws inside the placement library | — | Implemented |
| `Regions` | uint32 | `1` | regions | `>=1`; `HOT_COLD` needs `>=2` | Meaningful only for `HASH_PARTITION`/`HOT_COLD` | Implemented |
| `Hot_Fraction` | double | `0.1` | fraction | `[0,1]` | Meaningful only for `HOT_COLD` | Implemented |
| `Ssd_Count` | uint32 | `1` | channel groups | `>=1`. **Deliberately not cross-checked against the simulator's actual configured device count** (explicit design decision) | `>1` requires stride, incompatible with `Fs_Model=ext4` | Implemented |
| `Layer_Compute_us`, `Host_Per_Expert_us` | double | `0.0` | µs | `>=0` | Measured constants; `0` = instantaneous | Implemented |
| `Lookahead_Layers` | uint32 | `0` (demand-driven) | layers | — | — | Implemented, Qualified |
| `Max_Inflight_Experts` | uint32 | `1` | experts | **Explicitly refused at `0`** (a prior silent clamp to 1 is now unreachable from config) | — | Implemented, Qualified |
| `Steps_Out`, `Fetches_Out` | string | `""` (no file) | path | — | Per-pass / per-fetch CSV (see Output Reference) | Implemented |


## Known documentation/validation gaps this pass did not close

- `Enabled_Preconditioning` and most other booleans across
  `DeviceParameterSet.cpp` still use the pre-existing
  "anything but FALSE means true" parsing — only `Ideal_Mapping_Table`
  (explicitly named in this release's approved fixes) and the two
  `Host_Parameter_Set` booleans were converted to strict parsing. A
  wholesale conversion of every boolean in this large file was judged
  out of scope for a narrowly-targeted release pass.
- A `WRITE_CACHE` stream's deallocate (TRIM) of an LPA whose only
  resident copy is a dirty, not-yet-destaged cache entry is observed
  to be a silent no-op at the cache level: a read before eviction
  returns the stale cached data unchanged, and that data is later
  physically written back exactly as if the deallocate had never been
  issued — recorded as item 12 in
  `docs/SUPPORT_AND_LIMITATIONS.md`, not fixed, since a correct
  fix needs `DataCacheManagerBase` to gain a virtual hook into a cache
  manager's own slot table, which is a cache-manager interface change
  rather than a validation fix. `TURNED_OFF` streams are unaffected.

§3.4 (DRAM parameter validation), §3.5 (cache-capacity zero policy),
and §3.6 (writeback watermark/sharing validation) from this release's
own approved fix list, previously listed here as not implemented, are
now **implemented, tested, and documented** — see the "Data cache" and
"NAND geometry and technology" sections above for the specific fields
and their validation, and `tests/storage/test_data_cache_zero_capacity.py`,
`test_dirty_writeback_watermarks.py`, and
`test_cache_mixed_streams_writeback.py` for the regression coverage.
