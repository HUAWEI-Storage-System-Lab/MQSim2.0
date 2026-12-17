# MQSim 2.0 Configuration Reference

Source-derived specification of MQSim 2.0's input XML interfaces. Every
entry below is read directly from the parameter-set classes that parse
it (`DeserializeFromXml`) and the validation that follows parsing
(`ValidateAndAbortOnError`, inline checks in the parser, constructor-time
checks in the consuming components, and simulation-start
`ValidateSimulationConfig` checks) — not
inferred, and not copied from an earlier document without re-checking it
against the current source. Where this document and an older guide
(a feature guide under `docs/`, or an older README parameter list)
disagree, this document reflects the code as it stands; the discrepancy
itself is noted where found.

**Scope**: the Execution/Host, Storage-Subsystem-Device, NAND-geometry,
DPU/JBOF/SplitFTL, synthetic/trace/ZNS-workload, stream-level, and
KV/MoE-workload parameter groups are all now documented at full,
per-parameter detail below. ZNS (device-level), pSLC, and ONFI
Conventional/SCA are each tabulated below in their own subsection, and
FDP's parameters in "Core device identity and mode"; all four are
additionally cross-referenced to their dedicated, deeper feature guide
(`docs/FEATURES.md`, `docs/feature-guides/`) — those pointers are
supplementary detail, not a substitute for the tables already present
here.

## How to read each entry

Every parameter table has the same columns:

| Column | Contents |
|---|---|
| **Parameter** | The XML element name, exactly as the parser matches it. |
| **Description** | What the parameter does, then its **Unit** ("Unit: ns") where the value has one, then, for an enum- or string-valued parameter, every value the parser accepts after **Options:**, with any alias and the case rule (case-insensitive vs. exact case). |
| **Type** | The C++ type the value is parsed into. |
| **Default** | The value used when the element is omitted. |
| **Dependencies** | *(workload, KV/MoE and DPU tables only)* Other parameters this one interacts with. |
| **Notes** | Validation behavior and caveats, then **Validated:** and **Status:** (both defined below). |

**Validated** says whether the simulator checks the value: **Yes**
(an invalid value or combination is rejected with an error before or
at simulation start), **Partial** (only some invalid values or
combinations are rejected; others are silently accepted, truncated or
clamped), **No** (the value is only parsed — any number, or any text
for a lax boolean or a silently-ignored enum, is accepted). Plain
number-format errors (non-numeric text) are not counted as validation.
Neither is integer overflow at parse time: a value too large for the
field's integer type, or a negative number read into an unsigned field,
often wraps silently, and rows mention it only where it is known to
matter. A later narrowing cast by the consumer (for example a 32-bit
field passed on as 16 bits) does count, because it silently changes a
value the field itself accepted.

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
| **Parameter** | *(top-level: `Execution_Parameter_Set` wraps `Host_Parameter_Set` and `Storage_Subsystem_Parameter_Set`)* |
| **Source** | `src/ExecutionParameterSet.h/.cpp` |

`ExecutionParameterSet` itself carries no scalar parameters of its own —
it is the container `main.cpp` deserializes the `-i` config file into,
holding one `HostParameterSet` and one `StorageSubsystemParameterSet`.

## Host configuration (`Host_Parameter_Set`)

Source: `src/host/HostParameterSet.h/.cpp`.

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `PCIe_Lane_Bandwidth` | Bandwidth of one lane of the host-facing PCIe link. Unit: GB/s | double | `4` | Finite, strictly positive (rejected otherwise). Validated: Yes. Status: Implemented |
| `PCIe_Lane_Count` | Number of lanes in the host-facing PCIe link. Unit: lanes | unsigned int | `4` | Positive, must fit in 32 bits (rejected otherwise). The PCIe link stores it as a signed `int`, so a value above 2147483647 is accepted but becomes negative. Validated: Partial. Status: Implemented |
| `SATA_Processing_Delay` | Overall hardware and software processing delay to send/receive one SATA message. Unit: ns | `sim_time_type` (uint64) | `0` | Nonnegative (a leading `-` as the first character is rejected; whitespace before it bypasses the check; `std::stoul`'s own grammar would otherwise wrap it into a near-`UINT64_MAX` delay with no error). Validated: Yes. Status: Implemented (SATA host interface only) |
| `Enable_ResponseTime_Logging` | Enables the period-averaged response-time log (one row per `ResponseTime_Logging_Period_Length`) | bool | `false` | Strict `true`/`false` (case-insensitive); any other value is a configuration error, not silently `true`. Validated: Yes. Status: Implemented |
| `Enable_PerRequest_Logging` | Enables the per-request log: one row per completed host request (arrival, enqueue, completion, both latency components, LBA, sector count, type) | bool | `false` | Strict `true`/`false`, same as above. Validated: Yes. Status: Implemented |
| `ResponseTime_Logging_Period_Length` | Length of each averaging period of the response-time log. Unit: ns | `sim_time_type` | `400000` | Nonnegative; must be strictly positive when `Enable_ResponseTime_Logging=true` (checked once, after the full parse loop, since attribute order is not guaranteed). Validated: Yes. Status: Implemented |

`Input_file_path` and `IO_Flow_Definitions` are not XML attributes —
the former is set programmatically from the `-w` workload path (with its
extension stripped),
the latter is the parsed `IO_Scenario`/workload tree, not part of
`Host_Parameter_Set` itself.

## Storage subsystem configuration (`Storage_Subsystem_Parameter_Set` / `Device_Parameter_Set`)

Source: `src/ssd/DeviceParameterSet.h/.cpp`,
`src/storage_subsystem/StorageSubsystemParameterSet.*`. This is the
largest single parameter group; organized below by sub-area, in the
order `DeviceParameterSet.h` itself declares them.

### Core device identity and mode

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `Seed` | Seed for this device's own random-number generators | int | `123` | Validated: No. Status: Implemented |
| `Enabled_Preconditioning` | Precondition (pre-fill) the device to each flow's `Initial_Occupancy_Percentage` before the simulation starts | bool | `true` | Non-strict boolean parsing (within `Device_Parameter_Set` only `Ideal_Mapping_Table` uses strict parsing, as do the `Host_Parameter_Set` booleans; see "Known documentation/validation gaps" at the end of this document). Validated: No. Status: Implemented |
| `Memory_Type` | Non-volatile memory technology the device is built from. Options: `FLASH` (the only value). | enum (`NVM::NVM_Type`) | `FLASH` | Case-insensitive; anything else → `PRINT_ERROR`. Validated: Yes. Status: Accepted |
| `HostInterface_Type` | Host interface protocol between host and SSD. Options: `NVME`, `SATA`. | enum | `NVME` | Case-insensitive; anything else → `PRINT_ERROR`. Validated: Yes. Status: Implemented |
| `BlockManagementMode` | Block allocation / data placement scheme of the device. Options: `MULTI_STREAM` (alias `MULTISTREAM`), `FDP` (NVMe Flexible Data Placement), `ZNS` (NVMe Zoned Namespaces). | enum (`BlockAllocationSchemeType`) | `MULTI_STREAM` | Case-insensitive; anything else → `PRINT_ERROR`. `FDP` requires `NVMeFDPEnabled=true`; `ZNS` is rejected together with `NVMeFDPEnabled=true` or `pSLC_Enabled=true`. Only `ZNS` is acted on by this value itself: the FDP block manager is selected by `NVMeFDPEnabled`, so `MULTI_STREAM` with `NVMeFDPEnabled=true` is accepted and runs FDP. Validated: Yes. Status: Implemented, Qualified for `MULTI_STREAM` (including FDP through `NVMeFDPEnabled=true`) and `ZNS` (`tests/storage`, `tests/zns`); no test sets the literal value `FDP` |
| `NVMeFDPEnabled` | Enables NVMe Flexible Data Placement on this device; this flag (not `BlockManagementMode`) selects the FDP block manager | bool | `false` | Lax boolean parsing (any text other than `FALSE`, case-insensitive, is true). Required by `BlockManagementMode=FDP`; rejected together with `BlockManagementMode=ZNS`. Validated: Partial. Status: Implemented, Qualified |
| `NVMeFDPMode` | FDP Reclaim Unit Handle (RUH) isolation mode. Options: `INITIALLY_ISOLATED`, `PERSISTENTLY_ISOLATED`. | enum (`RUHIsolationModes`) | `PERSISTENTLY_ISOLATED` *(optional)* | Case-insensitive; anything else → `PRINT_ERROR`. With `pSLC_Enabled=true` and FDP, must be `PERSISTENTLY_ISOLATED` (`INITIALLY_ISOLATED` is rejected). Validated: Yes. Status: Implemented |

### ZNS (only consulted when `BlockManagementMode=ZNS`)

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `ZNS_Stripe_Channels`, `ZNS_Stripe_Chips`, `ZNS_Stripe_Dies`, `ZNS_Stripe_Planes`, `ZNS_Blocks_Per_Zone` | A zone's stripe geometry: how many channels, chips, dies and planes one zone is striped across, and how many blocks it takes from each. Unit: channels / chips / dies / planes / blocks respectively | unsigned int | `1` each | Each stripe value must be in [1, N] and divide the corresponding flash dimension N evenly (`ZNS_Blocks_Per_Zone` against `Block_No_Per_Plane`); checked in `ValidateAndAbortOnError`. Validated: Yes. Status: Implemented, Qualified (`tests/zns`) |
| `ZNS_Max_Open_Resources`, `ZNS_Max_Active_Resources` | Maximum number of zones that may be open (MOR) / active (MAR) at the same time. Unit: zones | unsigned int | `14` / `14` | Both must be nonzero, MOR ≤ MAR (NVMe ZNS spec), and MAR must not exceed the device's total zone count; rejected otherwise. Validated: Yes. Status: Implemented, Qualified |
| `ZNS_Zone_Append_Size_Limit_KB` | Zone Append Size Limit (ZASL): the largest data size one Zone Append command may carry. Unit: KiB | unsigned int | `128` | `0` means no limit (same as ZASL=ZoneCap); a value larger than the zone capacity is silently capped to it. Validated: No. Status: Implemented, Qualified |

### SSD controller / host interface

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `IO_Queue_Depth` | For NVMe, the size of each submission/completion queue; for SATA, the size of the NCQ control structure. Unit: commands | uint16 | `1024` | Positive, fits in 16 bits (previously silently truncated an out-of-range value, e.g. 70000 → 4464; now rejected). Validated: Yes. Status: Implemented |
| `Queue_Fetch_Size` | Maximum number of requests per I/O stream (queue) that this SSD's host interface keeps in progress at once; used by both the NVMe and SATA host interfaces. Unit: requests | uint16 | `256` | Same as above. Independent of any DPU in front of it (`DPUParameterSet`'s own, separate `Queue_Fetch_Size`); `1` remains a valid, qualified value. Validated: Yes. Status: Implemented, Qualified |
| `Host_Interface_Request_Processing_Delay` | Controller (host-interface) processing delay charged per request. Unit: ns | `sim_time_type` | `0` | Now routed through the shared bounded-delay parser (0 to 1e9 ns, rejects a leading `-`/fractional/suffixed value instead of silently wrapping or truncating). Validated: Yes. Status: Implemented |
| `Host_PCIe_Propagation_Delay` | One-way flight time on the host-facing PCIe link (host to SSD; in a JBOF/SplitFTL subsystem, host to its RDMA NIC, with `RDMA_Latency` added on top). Unit: ns | `sim_time_type` | `0` | Same shared bounded-delay parser (pre-existing). Validated: Yes. Status: Implemented |
| `Write_Completion_Coalescing_Delay` | Maximum time a write completion may be held back to be coalesced with others. Unit: ns | `sim_time_type` | `0` | Bounded-delay parser. Must be zero exactly when `Write_Completion_Coalescing_Threshold` is zero (both zero = coalescing disabled; coalescing runs only when both are nonzero) — checked by the NVMe host interface at simulation start. Validated: Yes. Status: Implemented, Qualified (`tests/nvme` C-series) |
| `Write_Completion_Coalescing_Threshold` | Number of pending write completions that triggers posting them together. Unit: completion-queue entries (CQEs) | uint16 | `0` | Fits in 16 bits; **`0` is valid and means "disabled"** (documented in the field's own declaration — do not assume 0 is rejected the way it is for `IO_Queue_Depth`), but only together with `Write_Completion_Coalescing_Delay=0`: the two must be both zero or both nonzero. Must also be less than `IO_Queue_Depth` (the completion-queue depth; for JBOF/SplitFTL backend SSDs, the resolved `Backend_Queue_Depth`, which replaces it). Both checks run in the NVMe host interface at simulation start. Validated: Yes. Status: Implemented, Qualified |
| `Write_Completion_Coalescing_Min_InFlight` | Coalescing only applies once at least this many commands are in flight. Unit: commands | uint16 | `2` | Fits in 16 bits. `0` passes the parser but is rejected at simulation start by the NVMe host interface ("minimum in-flight count must be non-zero"). Validated: Yes. Status: Implemented, Qualified |

### Data cache

The SSD controller's DRAM buffer for user data (`DataCacheManagerFlashSimple`), separate from the CMT, which caches mapping entries, and from the DPU's own cache in `DPU_Parameter_Set`; each flow chooses how it uses this cache with `Device_Level_Data_Caching_Mode` (Table 1). The SIMPLE manager implements only the `TURNED_OFF` and `WRITE_CACHE` modes; a `READ_CACHE` or `WRITE_READ_CACHE` stream hits a `PRINT_ERROR` at its first request.

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `Caching_Mechanism` | Data-cache manager implementation. Options: `SIMPLE` (only accepted value), `ADVANCED` (recognized but rejected). | enum | `SIMPLE` (previously `ADVANCED`) | Case-insensitive; any other value → `PRINT_ERROR`. **`ADVANCED` is rejected** — `DataCacheManagerFlashAdvanced` is retired from supported configurations. Omitting the element resolves to `SIMPLE`, not the old `ADVANCED` default — see `docs/SUPPORT_AND_LIMITATIONS.md` ("Known issues" §7 and "Backward-compatibility considerations") for the compatibility note. Validated: Yes. Status: Deprecated/Retired (ADVANCED); Implemented, Qualified (SIMPLE) |
| `Data_Cache_Sharing_Mode` | How the data cache is shared among concurrently running I/O flows. Options: `SHARED` (one cache shared across all streams), `EQUAL_PARTITIONING` (capacity split equally per stream; XML spelling; internal enumerator is also named `EQUAL_PARTITIONING` here, unlike `CMT_Sharing_Mode`'s divergent naming below). | enum (`Cache_Sharing_Mode`) | `SHARED` | Case-insensitive; anything else → `PRINT_ERROR`. Consulted only with an NVMe host interface. Validated: Yes. Status: Implemented, Qualified (`tests/storage/test_data_cache_zero_capacity.py`, `test_cache_mixed_streams_writeback.py`) |
| `Data_Cache_Capacity` | Capacity of the device's DRAM data cache. Unit: bytes | unsigned int | `536870912` (512 MiB) | Checked in `DataCacheManagerFlashSimple`'s constructor: the conditional zero-capacity policy — `0` (or a byte count that truncates to 0 whole pages at this device's sector/page size) is accepted only when no stream's `Device_Level_Data_Caching_Mode=WRITE_CACHE`; rejected with a named-parameter `PRINT_ERROR` otherwise. Under `EQUAL_PARTITIONING` the check is applied to the actual per-stream truncated page count (`capacity_in_pages / stream_count`), not just the aggregate, so a nonzero total that still truncates to 0 pages per stream is also rejected. `CanAcceptMoreUserIO()` additionally special-cases `capacity_in_bytes==0` so that it bypasses the cache-occupancy gate; it is still gated by write-staging room when any stream is `TURNED_OFF`. Validated: Yes. Status: Implemented, Qualified (`test_data_cache_zero_capacity.py`) |
| `Data_Cache_DRAM_Row_Size` | Row size of the cache DRAM (DRAM timing model). Unit: bytes | unsigned int | `8192` | Must be positive (rejected otherwise — a zero row size divides by zero in `Utils::EstimateDramAccessTime`'s row-count arithmetic, `size / row_size` and `size % row_size`). Validated: Yes. Status: Implemented |
| `Data_Cache_DRAM_Data_Rate` | Data transfer rate of the cache DRAM. Unit: MT/s | unsigned int | `800` | Must be positive (rejected otherwise — a zero rate produces a `+inf` `dram_burst_transfer_time_ddr` in `DataCacheManagerBase`'s constructor, later cast to an integer `sim_time_type`, which is undefined behavior for a non-finite double). There is no upper bound: the rate is multiplied by 10^6 in 32-bit unsigned arithmetic, so a rate of 4295 MT/s or more silently overflows and yields a wrong DRAM burst time. Validated: Partial. Status: Implemented |
| `Data_Cache_DRAM_Data_Busrt_Size` | Number of bytes transferred in one DRAM burst (depends on the number of DRAM chips). Unit: bytes | unsigned int | `4` | Legacy misspelling ("Busrt") is the actual XML element name, not a typo in this document. Must be positive (same division-by-zero hazard as row size), and must not exceed `Data_Cache_DRAM_Row_Size`. The timing model's per-row burst-count term (`row_size / burst_size / 2`, integer arithmetic) truncates to 0 for any burst larger than half the row, which silently mis-times every access larger than one row rather than crash; the check rejects only a burst larger than the whole row, so a burst above half the row is still accepted. Checked at parse time whatever the streams' caching modes, because `StorageSubsystemBuilder.cpp` builds the DRAM timing model whenever `Caching_Mechanism=SIMPLE`. Validated: Partial. Status: Implemented (the repository's committed configurations use row size 8192 with burst 8, except `ssdconfig1.xml`, which uses burst 1; no test exercises the burst-larger-than-row rejection) |
| `Data_Cache_DRAM_tRCD`, `Data_Cache_DRAM_tCL`, `Data_Cache_DRAM_tRP` | Cache-DRAM timing parameters: row-to-column delay (tRCD), CAS latency (tCL) and row precharge time (tRP). Unit: ns | `sim_time_type` | `13` / `13` / `13` | No positivity/finiteness requirement (they are added, not divided by, in `Utils::EstimateDramAccessTime`, which times every data-cache DRAM access). Validated: No. Status: Implemented |
| `Data_Cache_Dirty_Writeback_High_Watermark`, `..._Low_Watermark` | Dirty-data fraction of the cache above which proactive writeback starts (high) and below which it stops (low). Unit: fraction of cache capacity (0.0-1.0) | double | `0.8` / `0.6` | Both must be finite (`std::isfinite`, rejecting a non-finite value such as `inf`/`nan` from malformed XML), and `0 ≤ Low < High ≤ 1` must hold (`Low==High` is also rejected, since it collapses `triggerProactiveWriteback`'s hysteresis band — start writeback above the high mark, stop at the low mark — to nothing). The values most committed configurations use (`0.3`/`0.1`) and the engine's built-in defaults (`0.8`/`0.6`) are both valid. Validated: Yes. Status: Implemented, Qualified (`tests/storage/test_dirty_writeback_watermarks.py`) |
| `Write_Staging_SRAM_Capacity` | Capacity of the controller SRAM buffer that stages writes of `TURNED_OFF` (uncached) streams before they are acknowledged. Unit: bytes | unsigned int | `2097152` (2 MiB) | A `Caching_Mode::TURNED_OFF` write is acknowledged once its data finishes transferring into this SRAM staging buffer, which has a finite capacity: admission walks a request's own transaction list, admitting as many leading transactions as currently fit and deferring the rest (retried automatically as capacity frees). Shared across every stream using `TURNED_OFF` on the device — not per-stream. Only the sum with `Write_Staging_DRAM_Capacity` is checked at startup (see next row); a single transaction must fit entirely in one of the two pools, so a configuration that passes the sum check can still stall when a stream is `TURNED_OFF`: requests are fetched only while a whole page fits in one pool, so no request is fetched and the run ends with a quiescent-state error. Validated: Partial. Status: Implemented |
| `Write_Staging_SRAM_Bandwidth_MBps` | Transfer rate into the SRAM write-staging buffer. Unit: decimal MB/s (1 MB = 1,000,000 bytes) | unsigned int | `8000` | Sets the real, modeled time a `TURNED_OFF` write's own staging-admission step takes before the host is acknowledged. Must be positive (rejected otherwise). Validated: Yes. Status: Implemented |
| `Write_Staging_DRAM_Capacity` | Optional DRAM overflow capacity for write staging once the SRAM buffer is full. Unit: bytes | unsigned int | `0` (disabled) | Optional additional overflow capacity once the SRAM buffer is full; `0` means DRAM overflow is not available at all, and a transaction too large for SRAM alone is then rejected rather than staged. `Write_Staging_SRAM_Capacity + Write_Staging_DRAM_Capacity` must be at least one flash page (`Page_Capacity`) — otherwise the run stops at startup with an error naming both configured values and the page size. That sum check is not sufficient: a transaction must fit entirely in SRAM or entirely in DRAM, so e.g. SRAM 10 KiB + DRAM 10 KiB with a 16 KiB page passes it and then stalls the same way. Validated: Partial. Status: Implemented |

### Address mapping and CMT

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `Address_Mapping` | Logical-to-physical address mapping scheme of the FTL. Options: `PAGE_LEVEL` (only accepted value), `HYBRID` (recognized but rejected). | enum | `PAGE_LEVEL` | Case-insensitive; any other value → `PRINT_ERROR`. **`HYBRID` is rejected** (`AddressMappingUnitHybrid` is incomplete). Validated: Yes. Status: Unsupported (HYBRID); Implemented, Qualified (PAGE_LEVEL) |
| `Ideal_Mapping_Table` | If `true`, every mapping entry is always found in the cached mapping table (CMT), so mapping entries are never read from flash | bool | `false` | Strict `true`/`false` (previously "anything but FALSE" meant true). Validated: Yes. Status: Implemented |
| `CMT_Capacity` | Size of the SRAM/DRAM space used to cache the address mapping table (Cached Mapping Table, CMT). Unit: bytes | unsigned int | `2097152` (2 MiB) | Must be positive when `Ideal_Mapping_Table=false`; further, the geometry-derived number of usable mapping entries (`CMT_Capacity / CMT_entry_size`, entry size depends on flash geometry) must be at least 1, and — under `CMT_Sharing_Mode=EQUAL_PARTITIONING` — at least 1 per stream (both checked in `AddressMappingUnitPageLevel`'s constructor, the first point the entry size is actually known). Not used under `BlockManagementMode=ZNS`; the parse-time positivity check still applies there, but the entry-count checks (page-level FTL only, and skipped when `Ideal_Mapping_Table=true`) do not run. Validated: Yes. Status: Implemented |
| `CMT_Sharing_Mode` | How the CMT space is shared among concurrently running flows. Options: `SHARED` (one CMT shared by all flows), `EQUAL_PARTITIONING` (CMT split equally per flow). | enum | `SHARED` | Case-insensitive; anything else → `PRINT_ERROR`. For XML value `EQUAL_PARTITIONING`, the internal enumerator is named `EQUAL_SIZE_PARTITIONING` — the XML spelling is preserved deliberately, not renamed to match. Validated: Yes. Status: Implemented |

### GC and wear leveling

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `Plane_Allocation_Scheme` | Order in which consecutive logical pages are striped across the parallelism levels: **C**hannel, **W**ay (chip), **D**ie, **P**lane — the leftmost letter changes fastest. Options (all 24 permutations of C/W/D/P): `CWDP`, `CWPD`, `CDWP`, `CDPW`, `CPWD`, `CPDW`, `WCDP`, `WCPD`, `WDCP`, `WDPC`, `WPCD`, `WPDC`, `DCWP`, `DCPW`, `DWCP`, `DWPC`, `DPCW`, `DPWC`, `PCWD`, `PCDW`, `PWCD`, `PWDC`, `PDCW`, `PDWC`. | enum | `CWDP` | Case-insensitive; anything else → `PRINT_ERROR`. Not used under `BlockManagementMode=ZNS` (zones define placement). Validated: Yes. Status: Implemented |
| `Transaction_Scheduling_Policy` | Flash transaction scheduler (TSU) policy. Options: `OUT_OF_ORDER`, `PRIORITY_OUT_OF_ORDER` (schedules by each flow's `Priority_Class`). | enum | `OUT_OF_ORDER` | Case-insensitive; anything else → `PRINT_ERROR`. `PRIORITY_OUT_OF_ORDER` is meant for NVMe but is not restricted to it: under SATA it is accepted and requests without a priority class are treated as `HIGH`. Validated: Yes. Status: Implemented, Qualified |
| `Overprovisioning_Ratio` | Spare (over-provisioned) space as a fraction of the device's whole available storage space. Unit: fraction | double | `0.07` | No minimum enforced (an arbitrarily low ratio is accepted; it is the configuration's own responsibility to be physically sensible); a value below `0.05` only prints a warning. Sets the logical capacity (physical pages × (1 − ratio)). With `pSLC_Enabled=true` it feeds the pSLC feasibility check, which rejects an infeasible combination. Validated: Partial. Status: Implemented |
| `GC_Exec_Threshold` | Ratio of free blocks in a plane (free-block pool ÷ `Block_No_Per_Plane`) below which garbage collection is triggered on that plane. Unit: fraction | double | `0.05` | This is a configured *fraction*, distinct from the integer free-block threshold the runtime GC/WL unit actually compares against (the fraction is resolved to an integer block count once flash geometry is known, the same "resolved at construction time" pattern as the CMT entry-count check above). The resolved threshold is floor(ratio × `Block_No_Per_Plane`), raised silently to at least 1 and then to at least 10 (the hard-coded maximum number of concurrent GC operations per plane). With `pSLC_Enabled=true` it feeds the pSLC feasibility check, which rejects an infeasible combination. Ignored under `BlockManagementMode=ZNS` (the ZNS GC unit hard-codes its own value). Validated: Partial. Status: Implemented |
| `GC_Block_Selection_Policy` | Policy for choosing the victim block to garbage-collect. Options: `RGA` (randomized greedy), `GREEDY`, `RANDOM`, `RANDOM_P`, `RANDOM_PP`, `FIFO`. | enum | `RGA` | Case-insensitive; anything else → `PRINT_ERROR`. Ignored under `BlockManagementMode=ZNS` (the ZNS GC unit hard-codes its own value). All six policies are selectable (no rejection logic exists for any of them). Validated: Yes. Status: `RGA`: Implemented, Qualified. `GREEDY`/`RANDOM`/`RANDOM_P`/`RANDOM_PP`/`FIFO`: Implemented, not qualified — see `docs/SUPPORT_AND_LIMITATIONS.md`; comparative correctness/liveness/performance testing for these five is deferred, by explicit decision, not an oversight |
| `Use_Copyback_for_GC` | Relocate each valid page during GC / wear leveling with one on-chip copyback write instead of a read followed by a write | bool | `false` | Lax boolean parsing (any text other than `FALSE` is true). Ignored under `BlockManagementMode=ZNS` (the ZNS GC unit hard-codes its own value). Validated: No. Status: Implemented |
| `Preemptible_GC_Enabled` | Allows GC to be preempted by user I/O while every plane of that chip still has a free-block ratio at or above `GC_Hard_Threshold` | bool | `true` | Lax boolean parsing (any text other than `FALSE` is true). Ignored under `BlockManagementMode=ZNS` (the ZNS GC unit hard-codes its own value). Validated: No. Status: Implemented |
| `GC_Hard_Threshold` | Free-block ratio of a plane (free-block pool ÷ `Block_No_Per_Plane`) below which GC on that chip stops being preemptible. Unit: fraction | double | `0.005` | Must be less than `GC_Exec_Threshold` to be meaningful (not cross-validated). The resolved block count is raised silently to at least 1. Ignored under `BlockManagementMode=ZNS` (the ZNS GC unit hard-codes its own value). Validated: No. Status: Implemented |
| `Dynamic_Wearleveling_Enabled` | Enables dynamic wear leveling | bool | `true` | Lax boolean parsing (any text other than `FALSE` is true). Ignored under `BlockManagementMode=ZNS` (the ZNS GC unit hard-codes its own value). Validated: No. Status: Implemented |
| `Static_Wearleveling_Enabled` | Enables static wear leveling | bool | `true` | Lax boolean parsing (any text other than `FALSE` is true). Ignored under `BlockManagementMode=ZNS` (the ZNS GC unit hard-codes its own value). Validated: No. Status: Implemented |
| `Static_Wearleveling_Threshold` | Difference between the minimum and maximum block erase counts that triggers static wear leveling. Unit: P/E cycles | unsigned int | `100` | Ignored under `BlockManagementMode=ZNS` (the ZNS GC unit hard-codes its own value). Validated: No. Status: Implemented |

### Suspend timing

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `Preferred_suspend_erase_time_for_read`, `..._for_write`, `Preferred_suspend_write_time_for_read` | Remaining-time thresholds for suspension: an ongoing erase (for a waiting read / write) or program (for a waiting read) that has less than this much time left is allowed to finish instead of being suspended. Unit: ns | `sim_time_type` | `700000` / `700000` / `100000` | Take effect only when `CMD_Suspension_Support` allows suspending that operation. Validated: No. Status: Implemented |

### Flash channel / ONFI

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `Flash_Channel_Count`, `Chip_No_Per_Channel` | Number of flash channels in the SSD, and number of flash chips (ways) on each channel. Unit: channels / chips | unsigned int | `8` / `4` | No check of their own. Under `BlockManagementMode=ZNS`, each must be at least the matching `ZNS_Stripe_Channels` / `ZNS_Stripe_Chips` (which must be ≥ 1) and divisible by it, so `0` is rejected there. Validated: Partial. Status: Implemented |
| `Flash_Channel_Width` | Data width of one flash channel. Unit: bytes | unsigned int | `1` | Validated: No. Status: Implemented |
| `Channel_Transfer_Rate` | Data transfer rate of a flash channel. Unit: MT/s | unsigned int | `300` | Legacy (`Flash_Comm_Protocol=NVDDR2`) always uses this value; a modern (`NVLPDDR4`) configuration derives its rate from `ONFI_Timing_Mode` instead, and an explicitly-stated `Channel_Transfer_Rate` there must exactly agree with the resolved mode's rate or `ValidateAndAbortOnError` rejects the mismatch (confirmed directly via round-trip testing of the ONFI SCA example). Validated: Partial. Status: Implemented, Qualified |
| `Flash_Comm_Protocol` | Flash channel interface protocol. Options: `NVDDR2` (legacy), `NVLPDDR4` (ONFI 5.0/6.0 NV-LPDDR4; also set `ONFI_Revision`). | enum | `NVDDR2` | Case-insensitive; anything else → `PRINT_ERROR`. Validated: Yes. Status: Implemented, Qualified |
| `ONFI_Revision` | ONFI specification revision whose NV-LPDDR4 timing tables are used. Options: `LEGACY`, `ONFI_5_0`, `ONFI_6_0`. | enum | `LEGACY` | Exact case (no upper-casing); anything else → `PRINT_ERROR`. `NVLPDDR4` requires `ONFI_5_0` or `ONFI_6_0` (`LEGACY` is rejected there), and `NVDDR2` requires `LEGACY` (any other revision is rejected); full detail in `docs/feature-guides/ONFI.md`, which remains the authoritative, more granular reference for this sub-area. Validated: Yes. Status: Implemented, Qualified |
| `ONFI_Protocol_Mode` | ONFI command/address protocol mode. Options: `CONVENTIONAL`, `SCA` (Separate Command Address). | enum | `CONVENTIONAL` | Exact case; anything else → `PRINT_ERROR`. `SCA` requires `ONFI_Revision=ONFI_6_0`. Under `NVDDR2`, stating this element at all (even `CONVENTIONAL`) is rejected. Validated: Yes. Status: Implemented, Qualified |
| `ONFI_Timing_Mode` | NV-LPDDR4 timing mode (speed bin); sets the channel cycle time and transfer rate. Options: `0`–`19` under `ONFI_5_0` (up to 2400 MT/s), `0`–`26` under `ONFI_6_0` (up to 4800 MT/s); any other value is rejected. | unsigned int | none — **required** for `ONFI_5_0`/`ONFI_6_0` | Under `NVDDR2`, stating this element at all is rejected. Validated: Yes. Status: Implemented, Qualified |
| `ONFI_Column_Address_Cycles`, `ONFI_Row_Address_Cycles` | Number of column / row address cycles per flash command. Unit: cycles | unsigned int | `0` = unstated | Unstated resolves to the ONFI 6.0 reference default (2 column, 3 row); legacy NVDDR2 rejects these fields entirely. Each must be 1–15 (ONFI 6.0 packs each into 4 bits), and the resulting column / row address space must cover the page size / block geometry, or the configuration is rejected. **Known defect**: the coverage check computes `1 << (8 × cycles)` in 64 bits, which is undefined for 8–15 cycles, so only 1–7 are checked reliably. Validated: Yes. Status: Implemented, Qualified |

### pSLC

See `docs/feature-guides/PSLC.md` for the authoritative, example-backed reference; summarized here for cross-reference:

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `pSLC_Enabled` | Enables a pseudo-SLC (pSLC) region carved out of the native-mode flash | bool | `false` | Lax boolean parsing (any text other than `FALSE` is true). Every field below parses unconditionally regardless. When `true`, rejected together with `BlockManagementMode=ZNS`, and with FDP unless `NVMeFDPMode=PERSISTENTLY_ISOLATED`. Validated: Partial. Status: Implemented, Qualified (`tests/storage/test_pslc_config_validation.py`, `test_pslc_e2e_correctness.py`) |
| `pSLC_Reservation_Percent`, `pSLC_Read_Latency_ns`, `pSLC_Program_Latency_ns`, `pSLC_Erase_Latency_ns`, `pSLC_Max_Erase_Count` | Share of each plane's blocks permanently reserved for pSLC, rounded up to whole blocks (Unit: %, 1-99); pSLC-mode page read, page program and block erase latencies (Unit: ns); pSLC block endurance (Unit: P/E cycles) | unsigned int / `sim_time_type` | none — required when `pSLC_Enabled=true` | All five fields are mandatory once `pSLC_Enabled=true` — unlike `NVMeFDPMode`'s optional default, there is no implicit default for these; omitting any one is rejected. `pSLC_Reservation_Percent` must be 1–99, the three latencies nonzero, and `pSLC_Max_Erase_Count` > 0. (A negative latency is parsed as a signed number and wraps to a huge unsigned latency; it is not caught.) Validated: Yes. Status: Implemented, Qualified (same two tests) |
| `pSLC_Fold_High_Watermark_Percent`, `pSLC_Fold_Low_Watermark_Percent` | pSLC pool occupancy at which admission closes and fold-back (migrating still-valid pSLC pages to native blocks) starts / at which fold-back stops and admission reopens. Unit: % of pSLC pool | unsigned int | `80` / `40` | When `pSLC_Enabled=true`: Low must be below High, and High must be 1–100; rejected otherwise. Not checked when pSLC is disabled. Validated: Yes. Status: Implemented |
| `pSLC_Idle_Fold_Enabled` | Intended to allow folding while the device is idle | bool | `true` | **Parsed but has no runtime effect** — see `docs/SUPPORT_AND_LIMITATIONS.md` item 6. Validated: No. Status: Accepted |
| `pSLC_Foldback_Reserve_Blocks_Per_Plane` | Native blocks per plane reserved as fold-back's migration destination. Unit: blocks | unsigned int | `2` | No bound of its own; a reserve that leaves the native pool infeasible (together with GC headroom and `Overprovisioning_Ratio`) is rejected by the pSLC feasibility check (run only when `pSLC_Enabled=true`). Validated: Partial. Status: Implemented |

## NAND geometry and technology (`Flash_Parameter_Set`)

Source: `src/nvm_chip/FlashMemory/FlashParameterSet.h/.cpp`.

| Parameter | Description | Type | Default | Notes |
|---|---|---|---|---|
| `Flash_Technology` | Bits stored per flash cell. Options: `SLC`, `MLC`, `TLC`, `QLC`. | enum | `MLC` | Case-insensitive; anything else → `PRINT_ERROR`. Validated: Yes. Status: Implemented, Qualified |
| `CMD_Suspension_Support` | Which in-progress flash operations may be suspended to serve a waiting request. Options: `NONE`, `PROGRAM`, `PROGRAM_ERASE`, `ERASE`. | enum | `ERASE` | Case-insensitive; anything else → `PRINT_ERROR`. Validated: Yes. Status: Implemented, Qualified (`test_n48_command_suspension.py`: `NONE`, `ERASE`, `PROGRAM_ERASE`) |
| `Page_Read_Latency_LSB`/`CSB1`/`CSB2`/`MSB` | Page read latency for each page type (LSB, CSB1, CSB2, MSB) of a wordline. Unit: ns | `sim_time_type` | `75000` each | Which are used depends on `Flash_Technology`: SLC uses `LSB`; MLC `LSB`, `MSB`; TLC `LSB`, `CSB1`, `MSB`; QLC all four. The others are ignored. Validated: No. Status: Implemented, Qualified |
| `Page_Program_Latency_LSB`/`CSB1`/`CSB2`/`MSB` | Page program latency for each page type of a wordline. Unit: ns | `sim_time_type` | `750000` each | Same per-technology mapping as the read latencies. Validated: No. Status: Implemented, Qualified |
| `One_Shot_Programming_Enabled` | Collapses the multi-pass program sequence for a wordline's page group (3 pages TLC, 4 QLC) into one operation, staged via `TSUBase::wordlineWriteBuffers` | bool | `false` | Applies only to TLC and QLC; silently forced off for SLC and MLC. Lax boolean parse (any text other than `FALSE` is true). Rejected for a phased multi-producer synthetic experiment (`IO_Flow_Parameter_Set_MultiProducer_Synthetic`). Validated: Partial. Status: Implemented, Qualified (the one-shot multiplane counter split is scheduling-dependent, not a defect — see `docs/SUPPORT_AND_LIMITATIONS.md` item 5) |
| `One_Shot_Program_Latency` | Latency of the single collapsed-sequence program, used only when one-shot programming is enabled. Unit: ns | `sim_time_type` | `3000000` | Validated: No. Status: Implemented |
| `Block_Erase_Latency` | Block erase latency. Unit: ns | `sim_time_type` | `3800000` | Validated: No. Status: Implemented |
| `Block_PE_Cycles_Limit` | Program/erase endurance of a block. Unit: P/E cycles | unsigned int | `10000` | Only sizes an internal erase-count histogram that nothing reads; blocks are not retired or limited when they reach it. Validated: No. Status: Accepted |
| `Suspend_Erase_Time`, `Suspend_Program_Time` | Time needed to suspend an ongoing erase / program operation. Unit: ns | `sim_time_type` | `700000` / `100000` | Validated: No. Status: Implemented |
| `Die_No_Per_Chip`, `Plane_No_Per_Die`, `Block_No_Per_Plane`, `Page_No_Per_Block` | Core flash geometry: dies per chip, planes per die, blocks per plane, pages per block. Unit: dies / planes / blocks / pages | unsigned int | `2` / `2` / `2048` / `256` | `0` is not rejected by the parser. It is rejected indirectly under `BlockManagementMode=ZNS` (for dies, planes and blocks, by the `ZNS_Stripe_*` / `ZNS_Blocks_Per_Zone` checks) and, for `Block_No_Per_Plane`, by pSLC validation. Under `Flash_Comm_Protocol=NVLPDDR4` the product of the four must fit in the ONFI row address space (`ONFI_Row_Address_Cycles`); with pSLC enabled, `Page_No_Per_Block` must be divisible by the bits per cell. Validated: Partial. Status: Implemented, Qualified |
| `Page_Capacity` | Data capacity of one flash page. Unit: bytes | unsigned int | `8192` | `0` is not rejected. Must not exceed `Write_Staging_SRAM_Capacity + Write_Staging_DRAM_Capacity`, and under `Flash_Comm_Protocol=NVLPDDR4` must fit in the ONFI column address space (`ONFI_Column_Address_Cycles`). Validated: Partial. Status: Implemented |
| `Page_Metadat_Capacity` | Metadata (spare/OOB) area of one flash page. Unit: bytes | unsigned int | `1872` | Legacy misspelling ("Metadat") preserved deliberately, same as `Data_Cache_DRAM_Data_Busrt_Size` above. Validated: No. Status: Accepted |

## FDP, ZNS, pSLC, ONFI cross-reference

This table maps each feature to the sections of this document that hold
its parameters, and to its deeper feature guide.

| Feature | Parameters in this document | Feature guide |
|---|---|---|
| FDP | `BlockManagementMode=FDP`, `NVMeFDPEnabled`, `NVMeFDPMode` ("Core device identity and mode"); per-flow `FDPReclaimGroupIdentifier` / `FDPPlacementHandle` (workload Table 1) | `docs/FEATURES.md` §6–7 |
| ZNS | `BlockManagementMode=ZNS` ("Core device identity and mode"); device-level `ZNS_*` ("ZNS"); workload fields (workload Table 3) | `docs/FEATURES.md` §8 |
| pSLC | `pSLC_*` ("pSLC") | `docs/feature-guides/PSLC.md`; `docs/FEATURES.md` §4–5 and §7 |
| ONFI | `Flash_Comm_Protocol`, `Channel_Transfer_Rate`, `ONFI_*` ("Flash channel / ONFI"). The 15 `ONFI_Override_t_*` timing-override elements are documented only in the feature guide | `docs/feature-guides/ONFI.md`, `docs/feature-guides/ONFI_TIMING_MODEL.md`; `docs/FEATURES.md` §2 |

## DPU / JBOF / SplitFTL configuration

Source: `src/storage_subsystem/StorageSubsystemParameterSet.h/.cpp`
(topology selection), `src/split_ftl/DPUParameterSet.h/.cpp` (the DPU's
own parameters), wired together in `src/storage_subsystem/StorageSubsystemBuilder.cpp`.
Nesting: `Execution_Parameter_Set > Storage_Subsystem_Parameter_Set >
{ Device_Parameter_Set | DPU_Parameter_Set }`; `DPU_Parameter_Set` is
always parsed, even under `StorageType=SingleSSD`, where it is never
read by the builder (its values are still included in the result's
physical-configuration digest).

### `Storage_Subsystem_Parameter_Set`

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `SSD_Device_Count` | Number of backend SSDs behind the DPU. Unit: devices | unsigned int | `1` | Only consulted when `StorageType` is `JBOF`/`SplitFTLSimple`; ignored for `SingleSSD` (the builder prints a general notice that only `Device_Parameter_Set` is used) | No parser-level bound; the builder rejects `0` for JBOF/SplitFTLSimple with a named `PRINT_ERROR` ("requires at least one backend SSD"). No upper bound anywhere. Validated: Partial. Status: Implemented, Qualified (`test_jbof_topology.py`, `test_dpu_shared_engine.py`, `test_jbof_splitftl_parity.py`) |
| `StorageType` | Storage-subsystem topology to build. Options: `SingleSSD` (one SSD attached directly to the host), `JBOF`, `SplitFTLSimple` (both: a DPU front-end in front of `SSD_Device_Count` backend SSDs). | enum (string) | `SingleSSD` | Selects which builder path runs | Exact case. `SimpleSplitFTL` is also accepted as a read-only legacy alias — `SerializeToXml` always writes back `SplitFTLSimple`, never the alias. **An unrecognized string is silently ignored — the field just stays at its prior/default value, with no error or warning**. Validated: No. Status: Implemented, Qualified. **Validation gap**: typo-tolerant in the wrong direction (silent, not loud) |
| `DPU_Parameter_Set` / `Device_Parameter_Set` (blocks) | Nested parameter blocks for the DPU and for each SSD device | nested | — | — | Structural passthrough to their own `DeserializeFromXml` |

### `DPU_Parameter_Set`

**JBOF and `SplitFTLSimple` are the same hardware under two name tags** — `StorageSubsystemBuilder::buildDpuStorageSubsystem` constructs identical components for both; only the mode name differs (the `Policy=` string in the output, see Output Reference; the provenance digest; and console text). `tests/storage/test_jbof_splitftl_parity.py` enforces byte-identical result documents (modulo that one attribute and the provenance digest), 166/166.

**Two unrelated fields share the literal XML name `Data_Cache_Capacity`** — one here (the DPU's DRAM staging admission gate), one in `Device_Parameter_Set` (each backend SSD's own device-resident cache, documented in "Data cache" above). `test_data_cache_zero_capacity.py`/`test_cache_mixed_streams_writeback.py` exercise only the latter.

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `RDMA_Bandwidth` | Bandwidth of the host↔DPU RDMA network link. Unit: GB/s | double | `4.0` | `RDMANetwork` serialization time | `std::stod`; validated at simulation start: `RDMANetwork::ValidateSimulationConfig()` throws if `<= 0.0`. `NaN` and infinity are not rejected. Validated: Partial. Status: Implemented (`test_t5_pcie_propagation_delay.py` varies `RDMA_Latency`, not this field) |
| `RDMA_Latency` | One-way propagation/switch latency of an RDMA message between host and DPU. Unit: ns | unsigned int | `1000` | One-way, per RDMA message, independent of PCIe delays | `std::stoul`, no bound. Validated: No. Status: Implemented, Qualified (`test_t5_pcie_propagation_delay.py`) |
| `RDMA_MTU` | Payload bytes carried per RDMA (RoCE) packet. Unit: bytes | unsigned int | `4096` | Packetization boundary for serialization time | `RDMANetwork::ValidateSimulationConfig()` throws if `==0`. Validated: Yes. Status: Implemented, not independently qualified |
| `RDMA_Packet_Overhead` | Wire bytes (headers) added to every RDMA packet. Unit: bytes per packet | unsigned int | `0` | Added per MTU packet | No validation. Validated: No. Status: Implemented, not independently qualified |
| `RDMA_NIC_Processing_Delay` | Processing delay of one RDMA NIC traversal. Unit: ns | unsigned int | `0` | `RDMANetwork::SendMessage` | No validation. **Charged twice per message** (once per RNIC traversal). Validated: No. Status: Implemented, not independently qualified |
| `NVMeOF_Target_Processing_Delay` | NVMe-oF target (DPU) processing delay per request that is not a write (reads, and also TRIM). Unit: ns | unsigned int | `0` | Per-request processing delay for every non-`WRITE` request | No validation. Validated: No. Status: Implemented (structurally exercised by every JBOF/SplitFTL test) |
| `NVMeOF_Target_Write_Processing_Delay` | NVMe-oF target (DPU) processing delay per write request. Unit: ns | unsigned int | = `NVMeOF_Target_Processing_Delay` | Write-path delay | No validation. **If this element is absent, the parser copies `NVMeOF_Target_Processing_Delay`'s value into it after the parse loop** — a deliberate legacy-compatibility fallback, not a bug: a config with only the read delay set silently gets the same delay for writes. Validated: No. Status: Implemented |
| `NVMeOF_Write_Completion_Coalescing_Delay` | Maximum time the DPU holds a write completion back to coalesce it with others. Unit: ns | unsigned int | `0` (disabled) | Arms a coalescing timer | Cross-validated: must be zero iff `..._Threshold` is also zero (both-zero or both-nonzero; `DPUHostInterface::ValidateSimulationConfig` throws otherwise). Validated: Yes. Status: Implemented, not independently qualified |
| `NVMeOF_Write_Completion_Coalescing_Threshold` | Number of pending write completions that triggers posting them together. Unit: completions | unsigned int | `0` | — | Same zero/nonzero pairing; must also be `<` the completion-queue depth, which is a hard-coded `1024` in the builder, not XML-exposed. Parsed as 32-bit but cast to 16 bits when passed to the DPU host interface, so values `>=65536` wrap silently before these checks run. Validated: Partial. Status: Implemented, not independently qualified |
| `NVMeOF_Write_Completion_Coalescing_Min_InFlight` | A write completion is coalesced only if at least this many commands (of any type) are in progress on its stream, or a coalescing timer is already running for that stream. Unit: in-flight commands | unsigned int (cast to uint16) | `2` | Coalescing gate condition | Must be nonzero. Parsed as 32-bit but cast to 16 bits when passed to the DPU host interface, so values `>=65536` wrap silently (e.g. `65537` becomes `1`). Validated: Partial. Status: Implemented, not independently qualified |
| `Data_Cache_Mode` | Write policy of the DPU's DRAM data cache. Options: `WRITE_THROUGH`, `WRITE_BACK`. | string | `"WRITE_THROUGH"` | Governs early-ACK-on-write timing in `DataCache` | Exact case. Only the literal `"WRITE_BACK"` selects write-back; **every other value, including a typo, silently resolves to WRITE_THROUGH** — no error on an unrecognized string. Validated: No. Status: Implemented, Qualified (`test_jbof_splitftl_parity.py` runs both modes and checks the mode is attached; no test checks the early-ACK timing difference) |
| `Backend_Queue_Depth` | Depth of each DPU-to-backend-SSD NVMe queue pair. Unit: queue-pair slots (commands) | unsigned int | `64` (`kDefaultBackendQueueDepth`) | Sets each backend's own `IO_Queue_Depth` | `0` is a sentinel for "unstated," resolved via `SplitFTLComponents::ResolveBackendQueueDepth` (the same resolver the physical-config digest uses, so they cannot disagree). **A value is narrowed to `uint16_t` before the sentinel check** — an out-of-16-bit-range depth wraps silently. Builder requires the *resolved* depth `>= 2`. Validated: Partial. Status: Implemented, Qualified (`test_dpu_backend_scaling.py`, `test_t3_physical_config_digest.py`, `test_t6_dpu_cqe_processing_delay.py`, `test_t8_*`) |
| `Queue_Fetch_Size` | The DPU's own host-facing NVMe submission-queue consumer window. Unit: commands | uint16 | `2048` | DPU's own host-facing NVMe submission-queue window | `std::stoull` cast to `uint16_t` (silent truncation on overflow); builder requires `>= 1`. Explicitly distinct from the backend SSD's own `Queue_Fetch_Size` in `Device_Parameter_Set` (default 256). Validated: Yes. Status: Implemented, Qualified (`test_queue_fetch_size.py`); echoed in the result document |
| `JBOF_Logical_Page_Size` | Logical page size the DPU splits host requests into; `0` = use the backend's page size. Unit: bytes | unsigned int | `0` (= use backend's page size) | `DpuPageSplitter`/`DpuRequestEngine`'s `blocks_per_page` | Strictly validated: if nonzero, must be a multiple of `SECTOR_SIZE_IN_BYTE` AND exactly equal the backend's `Page_Capacity`, or rejected naming both sizes — `0` and the backend's own page size are the only two configurations that ever succeed. Validated: Yes. Status: Implemented, Qualified (`test_jbof_topology.py`, `test_dpu_shared_engine.py`, `test_jbof_splitftl_parity.py`, `test_pslc_e2e_correctness.py`) |
| `Stripe_Unit_Sectors` | Round-robin unit the aggregate namespace is striped across the backend SSDs in: sector `h` goes to SSD `(h / Stripe_Unit_Sectors) mod SSD_Device_Count`. `0` = one logical page (the per-page stripe). Unit: 512-byte sectors | unsigned int | `0` | `StripePlacementPolicy`, `DpuPageSplitter`; `JBOF` and `SplitFTLSimple`; ignored by `SingleSSD`. E.g. `33792` places one 16.5 MiB expert per SSD | Digits only, at most 32 bits; the builder refuses a nonzero value that is not a whole number of logical pages or exceeds one backend's capacity. Commands are still cut at page boundaries. With a nonzero unit the aggregate namespace holds whole units per backend only. Serialized only when nonzero, so existing physical-configuration digests are unchanged. Validated: Yes. Status: Implemented, Qualified (`tests/unit/test_dpu_stripe_unit_mapping.cpp`, `test_dpu_stripe_unit.py`) |
| `Data_Cache_Capacity` | Capacity of the DPU's DRAM data cache (DRAM staging admission gate). Unit: bytes | unsigned int | `1073741824` (1 GiB) | DPU-side `DataCache::CanAcceptMoreUserIO` admission gate | `std::stoul`, no bound. Validated: No. Status: Implemented (real backpressure); not independently qualified for this specific field |
| `Data_Cache_DRAM_Row_Size` / `..._Data_Rate` / `..._Data_Busrt_Size` (misspelling deliberate, same as the device-level field of the same name) / `..._tRCD` / `..._tCL` / `..._tRP` | DPU cache-DRAM timing model: row size, data rate, burst size, and tRCD / tCL / tRP timings. Unit: bytes / MT/s / bytes / ns (for the three timings) | unsigned int | `8192` / `2133` / `8` / `14` / `14` / `14` | DPU-side `DataCache::calculateDRAMDelay` via the shared `Utils::EstimateDramAccessTime` | No validation (the DPU-side DRAM model does not share the positivity/geometry checks of the device-level fields of the same name). Validated: No. Status: Implemented; not independently qualified (parity tests hold these fixed) |
| `DPU_Core_Count` | Number of DPU processing cores in the finite-core contention model; `0` disables the model. Unit: cores | unsigned int | `0` (finite-core model disabled) | `DpuRequestEngine`'s core-contention model; no effect unless `DPU_Processing_Time_Per_Fragment_ns` is also nonzero. Lives in `DPU_Parameter_Set`, not `Device_Parameter_Set` | No validation at all. `0` is the deliberate backward-compatibility sentinel — byte-identical to a configuration that predates the DPU compute-contention model entirely. Validated: No. Status: Implemented, Qualified (`test_dpu_core_contention.py`, `test_dpu_core_timing_precision.py`) |
| `DPU_Processing_Time_Per_Fragment_ns` | Processing time a DPU core spends on each request fragment. Unit: ns | `sim_time_type` | `0` | Flat per-fragment cost charged against the soonest-free core; no effect while `DPU_Core_Count==0` | Validated via the shared bounded-delay parser (0-1e9 ns, digits only). Validated: Yes. Status: Implemented, Qualified (same two tests as above) |
| `Backend_PCIe_Topology` | PCIe topology between the DPU and its backend SSDs. Options: `STAR` (all backends share one switch and link), `DEDICATED` (one dedicated link per backend). | enum (string) | `STAR` | Shared-switch-and-link vs. one-dedicated-link-per-backend | Exact case. **An unrecognized value silently leaves the field unchanged** — same validation gap as `StorageType`. Validated: No. Status: Implemented, Qualified (`tests/nvme/cases/M01_splitftl_multi_device_qd4.json` covers both `STAR` and `DEDICATED`) |
| `Backend_PCIe_Lane_Bandwidth` | Bandwidth of one lane of each DPU-to-backend PCIe link. Unit: GB/s | double | `4.0` | Feeds every backend `PCIeLink` | No validation anywhere — `PCIeLink::ValidateSimulationConfig()` is an empty no-op. Validated: No. Status: Implemented; not independently qualified by name |
| `Backend_PCIe_Lane_Count` | Number of lanes in each DPU-to-backend PCIe link. Unit: lanes | unsigned int (cast to `int`) | `4` | Same `PCIeLink` objects | **No validation** — a configured `0` reaches a modulo-by-lane-count computation in `PCIeLink` with no guard against division/modulo by zero, so the first backend PCIe transfer divides by zero. Validated: No. Status: Implemented; unvalidated; not independently qualified |
| `Backend_PCIe_Propagation_Delay` | Flight time of a message on a DPU-to-backend PCIe link. Unit: ns, one-way, per message | `sim_time_type` | `0` | Independent of `Host_PCIe_Propagation_Delay` and `RDMA_Latency` | Bounded-delay parser (0-1e9 ns). Validated: Yes. Status: Implemented, Qualified (`test_t5_pcie_propagation_delay.py`, proves additive composition with the host-facing delay) |
| `Backend_CQE_Processing_Delay` | DPU processing time for each completion entry it consumes from a backend SSD. Unit: ns, per backend completion entry (not per host request) | `sim_time_type` | `1000` (deliberately nonzero — an instant-consuming DPU was never the intent) | `DeviceManagerBackendQueuePair::ConsumeCompletionEntry` | Bounded-delay parser. Validated: Yes. Status: Implemented, Qualified (`test_t6_dpu_cqe_processing_delay.py`, proves one delay per fragment, not per host request) |

Parser structural notes: duplicate-element detection and field-order independence are both explicit and qualified (`test_t8_duplicate_parameter_warning.py`, `test_t8_field_order_independence.py`); the parse loop (and the write-delay fallback after it) is wrapped in one `catch (...)`, so any exception thrown while parsing (for example a number-format error from `std::stoul`/`std::stod`) is reported only as the generic "Error in the DPU_Parameter_Set!", without the original message. Checks that call `PRINT_ERROR` directly, such as the bounded-delay parser, exit with their own message and are not masked.

## Workload configuration (`IO_Flow_Parameter_Set_*`, `Stream_Details`)

Source: `src/host/IOFlows/IOFlowParameterSet.h/.cpp` (the shared base
and the `Synthetic`/`ZNS`/`TraceBased`/`KVSession` subclasses),
`IOFlowParameterSetKvGen.h/.cpp`, `IOFlowParameterSetMoe.h/.cpp`,
`IOFlowParameterSetMultiProducerSynthetic.h/.cpp`,
`src/storage_subsystem/StreamParameterSet.h/.cpp`. Top-level structure:
`MQSim_IO_Scenarios > IO_Scenario > IO_Flow_Parameter_Set_{Synthetic,Trace_Based,ZNS_Synthetic,KvGen,Moe,KV_Session,MultiProducer_Synthetic}`
(`MultiProducer_Synthetic` is not tabulated in this document; an unknown
flow element name is skipped with a `[warn]` message, not rejected),
one or more per scenario (up to `NVME_MAX_IO_QUEUE_ID`=254, enforced with an explicit
`throw`). **`StreamParameterSet`
and a flow's `Stream_Details` are the identical mechanism, not two
separate configuration surfaces** — every `IOFlowParameterSet` subclass
holds one `StreamParameterSet Stream_Details` member, confirmed end to
end from XML parse through to `StorageSubsystemBuilder`'s and
`HostSystem`'s consumption of that same object.

**Error-handling caveat that applies to almost every enum field in this
section** (exceptions: an unknown `Host_Completion_Check_Mode` is silently
ignored, and an unknown `Zone_Mgmt_Script` `Op_Kind`/`Action` only prints
a message): an unrecognized enum value routes through `PRINT_ERROR`,
which writes to stderr, **calls `std::cin.get()`, then `exit(1)`**.
When stdin is a terminal or an open pipe, the process waits for input
before it exits; with stdin closed or redirected from `/dev/null` it
exits immediately. Duplicate-element detection
(`Utils::WarnOnDuplicateXmlElements`) only ever warns (non-fatal); it
never catches an *unrecognized* element name, which is why a dead
field like `<Intensity>` (present in nearly every shipped example XML,
read by no parser anywhere in the tree) survives silently in Synthetic,
Trace-Based, ZNS and MultiProducer flows. KvGen, Moe and KV_Session call
`RequireKnownElements`, so an unknown element there is fatal.

### Table 1 — Common `Stream_Details` fields (every flow type)

These fields normally sit inside a `<Stream_Details>` child of the flow element. For backward compatibility, a flow with no `<Stream_Details>` child is read with the fields directly under the flow element; if a `<Stream_Details>` child exists, any such fields at the flow level are silently ignored.

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `Device_Level_Data_Caching_Mode` | How this flow's stream uses the device's DRAM data cache. Options: `TURNED_OFF` (no data caching), `READ_CACHE`, `WRITE_CACHE`, `WRITE_READ_CACHE` (case-insensitive). | enum | `TURNED_OFF` | Per-stream cache mode; the SIMPLE cache manager only actually implements `TURNED_OFF`/`WRITE_CACHE` (documented in "Data cache" above) | Unrecognized → `PRINT_ERROR`. Validated: Yes. Status: Implemented, Qualified |
| `Channel_IDs`, `Chip_IDs`, `Die_IDs`, `Plane_IDs` | Flash channels / chips / dies / planes this flow's data may be placed on (resource partitioning). Unit: IDs (0-based indices) | comma-separated uint32 lists | empty | Resource partitioning in the builder. Omitted = all IDs on that axis. Ignored under SATA (every flow gets the whole device). Behind a DPU (`JBOF`/`SplitFTLSimple`) each backend SSD has one stream that owns the whole device, so these lists do not partition backend flash | Must be a subset of the device's own `0..N-1` range for that axis, or `PRINT_ERROR` ("Invalid ... ID specified for I/O flow ..."); re-sorted/de-duplicated via `std::set` regardless of input order. An empty element is treated like an omitted one (all IDs on that axis); an empty token inside the list (e.g. `0,,1`) fails parsing. Each token is parsed with `std::stoi`, so a leading `-` is accepted and only caught later, indirectly, by the range check. Validated: Partial. Status: Implemented, Qualified |
| `Initial_Occupancy_Percentage` | Share of the flow's address space filled by preconditioning before the run starts. Unit: % | unsigned int | **uninitialized if the element is omitted** (no member default) | Preconditioning fill ratio | `0`-`100` inclusive (negative explicitly caught before the unsigned wrap; `>100` → `PRINT_ERROR`). `0` is valid and used in shipped ZNS/FDP examples. Validated: Yes. Status: Implemented, Qualified |
| `Host_Completion_Check_Mode` | How the host is modeled to detect completions. Options: `POLLING`, `INTERRUPT` (case-insensitive). | enum | `POLLING` | **Accepted and stored only — confirmed to have zero behavioral effect.** Completion-delay behavior is driven entirely by whether `Host_Completion_Check_Delay` is zero, independent of this flag | **Unrecognized text is silently ignored — no error branch at all**, unlike the other enums in this section except `Zone_Mgmt_Script`'s `Op_Kind`/`Action`. Validated: No. Status: Accepted only |
| `Host_Completion_Check_Delay` | Delay between a completion being posted and the host detecting it. Unit: ns | `sim_time_type` | `0` | Added to end-to-end latency | **Validation gap**: bare `std::stoull`, no leading-minus guard (same gap as `Host_Request_Submission_Delay` below) — a negative value silently wraps to a huge delay with no diagnostic. Validated: No. Status: Implemented, Qualified (`test_t6_completion_detection_delay.py`) |
| `Host_Request_Submission_Delay` | Host-side delay before each command is submitted to the device. Unit: ns | `sim_time_type` | `1000` | Delays command submission, per split child command | Same unguarded `std::stoull` gap. Validated: No. Status: Implemented |
| `Priority_Class` | NVMe I/O priority class of the flow. Options: `URGENT`, `HIGH`, `MEDIUM`, `LOW` (case-insensitive). | enum (plain C enum, on the flow root, not `Stream_Details`, but shared by every flow type) | **uninitialized if omitted** | Only consulted under an NVMe host interface with `Transaction_Scheduling_Policy=PRIORITY_OUT_OF_ORDER` (`TSUPriorityOutOfOrder`) | Unrecognized → `PRINT_ERROR`. Validated: Yes. Status: Implemented |
| `FDPReclaimGroupIdentifier`, `FDPPlacementHandle` | FDP reclaim group and placement handle the flow's writes are tagged with | uint16 (flow root) | `0` | **Has an effect only for Synthetic flows on an FDP device (`NVMeFDPEnabled=true`).** ZNS flows parse and stamp them, but the ZNS mapping path discards the placement. Trace-Based, MultiProducer_Synthetic (which has its own per-producer FDP fields), KV_Session, KvGen, and Moe never read these elements into their own members — a value in the XML is silently accepted and dropped for those flow types (KvGen/KV_Session/Moe additionally *reject* a nonzero value outright via `RequireDefaultFdpFields`, specifically so the config doesn't look configured when it isn't; Trace-Based has no such guard and just drops it silently) | Parsed via unchecked `std::stoi` and narrowed to 16 bits (e.g. `70000` becomes `4464`). On an FDP device, an out-of-range handle or reclaim group is rejected by the FDP block manager. Validated: Partial. Status: Implemented (Synthetic only); Accepted (ZNS, Trace-Based, MultiProducer_Synthetic); Unsupported (nonzero) for KvGen/KV_Session/Moe |

Two `StreamParameterSet` fields, `Address_Range_Start`/`Address_Range_End`, are declared but **not currently configurable from XML at all** — no parser anywhere assigns them; a downstream range check in the builder that reads `Address_Range_End` can therefore never fire from a workload file today.

### Table 2 — Synthetic-only fields (`IO_Flow_Parameter_Set_Synthetic`)

No `RequireKnownElements` call exists for this class — any unrecognized element (e.g. `<Intensity>`, present in essentially every shipped example) is silently accepted and ignored.

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `Working_Set_Percentage` | Share of the flow's address range the generator actually accesses. Unit: % | unsigned int | `0` | Scales the addressable end-LBA | Intended 1-100; `0` (the default) or any value `>100` is **silently replaced by 100** when the flow is built — not rejected at parse time. Validated: No. Status: Implemented |
| `Synthetic_Generator_Type` | Request pacing model of the synthetic generator. Options: `BANDWIDTH` (requests paced to reach `Bandwidth`), `QUEUE_DEPTH` (keeps `Average_No_of_Reqs_in_Queue` requests outstanding). | enum | `QUEUE_DEPTH` | Chooses the pacing model | Case-insensitive; unrecognized → `PRINT_ERROR`. Validated: Yes. Status: Implemented |
| `Read_Percentage` | Share of generated requests that are reads (the rest are writes). Unit: % | **`char`, not `unsigned int`** | `0` | Read/write split | Parsed via the 32-bit helper then narrowed into a signed `char` with no upper-bound check — **values beyond 127 overflow the narrowing conversion**. `0` is valid and used (e.g. an append-only ZNS write workload). Validated: No. Status: Implemented |
| `Address_Distribution` | How request start addresses are distributed over the working set. Options: `STREAMING` (sequential), `RANDOM_HOTCOLD` (random, skewed toward a hot region sized by `Percentage_of_Hot_Region`), `RANDOM_UNIFORM`. | enum | `RANDOM_UNIFORM` | — | Case-insensitive; unrecognized → `PRINT_ERROR`. **`MIXED_STREAMING_RANDOM` exists in the C++ enum but is not a recognized XML string anywhere in this parser** — supplying it is a fatal `PRINT_ERROR`. **Forcibly overwritten to `STREAMING` for every ZNS flow at load time** (with a printed warning if the XML asked for something else). Validated: Yes. Status: Implemented (non-ZNS); overridden (ZNS) |
| `Percentage_of_Hot_Region` | Size of the hot region under `RANDOM_HOTCOLD`, as a share of the working set. Unit: % | `char` | `0` | — | Same narrowing/no-upper-bound caveat as `Read_Percentage`; only meaningful under `RANDOM_HOTCOLD`. Validated: No. Status: Implemented when active |
| `Generated_Aligned_Addresses` | Align generated start addresses to `Address_Alignment_Unit` | bool | `false` | **Latent division-by-zero** if `true` and `Address_Alignment_Unit=0` — no cross-field guard | Lax parsing: only the literal `"FALSE"` (case-insensitive) is false, **everything else — including garbage text — is true** (does not use the hardened boolean parser defined in the same file). Validated: No. Status: Implemented |
| `Address_Alignment_Unit` | Alignment granularity of generated start addresses. Unit: sectors | unsigned int | `0` | Only consulted if aligned addresses are enabled | No positivity check. Validated: No. Status: Implemented |
| `Request_Size_Distribution` | Distribution of generated request sizes. Options: `FIXED` (every request is `Average_Request_Size`), `NORMAL` (normally distributed around it). | enum | `FIXED` | `NORMAL` additionally needs `Variance_Request_Size`. A sample of `0` is raised to 1 sector; a negative sample is converted to `unsigned` (undefined, in practice a huge size) | Case-insensitive; unrecognized → `PRINT_ERROR`. Validated: Yes. Status: Implemented |
| `Average_Request_Size` | Mean request size. Unit: sectors | unsigned int | `0` | Whenever `Bandwidth` is nonzero (whatever the generator type), the mean inter-arrival time is `Average_Request_Size × 512 × 1e9 / Bandwidth` ns (`IOFlowParameterSetSynthetic::AverageInterArrivalTimeNanoSec`); `tests/unit/test_synthetic_inter_arrival_time.cpp` | No parse-time positivity check; under `FIXED`, `0` produces zero-sector requests, which are fatally rejected at the first submission. Validated: No. Status: Implemented |
| `Variance_Request_Size` | Spread of the request size under `NORMAL`. Despite the name, it is used as the **standard deviation**, not the variance. Unit: sectors | unsigned int | `0` | Only used under `NORMAL` | A leading minus is rejected as a number-format error; no other check. Validated: No. Status: Implemented |
| `Seed` | Seed for this flow's random-number generators | int | `0` | Seeds up to 6 independent generator instances | No range check — bare `std::stoi`, so `0` and negative values are both accepted. Validated: No. Status: Implemented |
| `Average_No_of_Reqs_in_Queue` | Number of outstanding requests the generator maintains under `QUEUE_DEPTH`. Unit: requests | unsigned int | `0` | Only meaningful under `QUEUE_DEPTH` | 32-bit hardened parse. Validated: No. Status: Implemented, Qualified (`test_flow_parameter_parsing.cpp`) |
| `Bandwidth` | Target request bandwidth under `BANDWIDTH`. Unit: bytes/s | uint64 | `0` (sentinel: unused) | Only meaningful under `BANDWIDTH`, but the inter-arrival time is computed whenever it is nonzero (see the note on `Average_Request_Size`) | 64-bit hardened parse. Validated: No. Status: Implemented, Qualified (`test_flow_parameter_parsing.cpp`, exact-value and overflow-rejection locked in by name) |
| `Stop_Time` | Simulated time at which the flow stops generating requests; `0` = use `Total_Requests_To_Generate`. Unit: ns | `sim_time_type` | `0` | Mutually exclusive in effect with `Total_Requests_To_Generate`: if `>0`, the request count is never consulted. **`Stop_Time=0` and `Total_Requests_To_Generate=0` together generate zero requests, not an unbounded flow** | Unguarded `std::stoll` — a negative value silently wraps to a huge stop time, so the flow never stops on time. Validated: No. Status: Implemented |
| `Total_Requests_To_Generate` | Number of requests to generate when `Stop_Time=0`. Unit: requests | unsigned int | `0` | Only consulted if `Stop_Time=0` | 32-bit hardened parse. Validated: No. Status: Implemented |

### Table 3 — ZNS workload-specific fields (`IO_Flow_Parameter_Set_ZNS_Synthetic`, extends Table 2 + Table 1)

Requires the target device's `BlockManagementMode=ZNS`; using this tag against a non-ZNS device (or the plain Synthetic tag against a ZNS device) is a fatal, explicit `PRINT_ERROR`. As for Table 2, the parser does not call `RequireKnownElements`, so a misspelled element is silently ignored.

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `ZNS_Active_Zones` | Number of zones the flow uses, starting at `ZNS_Starting_Zone_Id`. Unit: zones | uint16 | `0` | Combined with `ZNS_Starting_Zone_Id` to compute the flow's LBA range | Bare `std::stoi` cast to `uint16_t`, no bound check. `0` (the default) gives a range that spans no zones; it is not rejected at parse time, but the first host request outside that range is fatally rejected. Validated: No. Status: Implemented |
| `ZNS_Starting_Zone_Id` | First zone of the flow's zone range. Unit: zone index | uint32 | `0` | Same | Bare `std::stoul`, no bound check. Validated: No. Status: Implemented |
| `ZNS_Use_Zone_Append`, `ZNS_Reset_When_Full` | Intended to make the flow use Zone Append instead of regular writes / to reset a zone once it is full | bool | `false` | **Parsed and stored, then never read** — no flow, device or FTL code consults them. Append-vs-write behavior comes only from the `Zone_Mgmt_Script`'s own op kind, a separate mechanism | Same lax true/false parsing as `Generated_Aligned_Addresses`. Validated: No. Status: Accepted |
| `ZNS_Preconditioning_Distribution` | Which zones preconditioning fills. Options: `STREAMING`, `RANDOM_UNIFORM` (case-insensitive) — anything else (including `RANDOM_HOTCOLD`) is a fatal `PRINT_ERROR` naming it unimplemented (tracked as N-22). | enum | `STREAMING` | Deliberately independent of `Address_Distribution` (pinned to `STREAMING` for host I/O on ZNS); governs only which zones preconditioning fills | Validated: Yes. Status: Implemented |
| `Zone_Mgmt_Script` (container of `<Op>` entries, each with `Op_Kind`, `Action`, `LBA`/`Zone_Slba`, `Sectors`) | Scripted sequence of zone operations replayed once before the generator starts. Unit: `LBA`/`Zone_Slba` and `Sectors` are in sectors. Options: `Op_Kind` ∈ `WRITE`, `READ`, `ZONE_MGMT_SEND`, `ZONE_MGMT_RECV`, `ZONE_APPEND`; `Action` ∈ `OPEN`, `CLOSE`, `FINISH`, `RESET`, `REPORT_ZONES` (both case-insensitive). | structural block | empty | No-op if the script is empty or no zone manager is wired in | Replayed once at flow start, against the device's `ZoneManager`; the generator's first event is registered first, and with `Zone_Mgmt_Script_Physical_Writes=true` host I/O can interleave with the rest of the script. **An unknown `Op_Kind`/`Action` is non-fatal**: an unknown `Op_Kind` drops that op with a message (an `<Op>` with no `Op_Kind` is dropped silently); an unknown `Action` keeps the op with no action, and it is skipped at replay with a message. `LBA`/`Sectors` use bare `std::stoull`/`std::stoul`. Validated: No. Status: Implemented, Qualified (`tests/zns/` suite, `C05_report_zones` exercises `REPORT_ZONES` specifically) |
| `Zone_Mgmt_Script_Physical_Writes` | If `true`, each run of `WRITE` ops in `Zone_Mgmt_Script` is submitted as real host I/O through the normal host-to-flash path, and the rest of the script waits until those writes have physically completed; if `false`, script `WRITE` ops only update `ZoneManager` bookkeeping (write pointer and zone state) and never program flash | bool | `false` | Only affects `WRITE` ops inside `Zone_Mgmt_Script` | Same lax true/false parsing as `Generated_Aligned_Addresses`. When `true`, the flow's stream must use `Device_Level_Data_Caching_Mode=TURNED_OFF` and pSLC must be disabled, or a fatal `PRINT_ERROR` is raised. Validated: Partial. Status: Implemented, Qualified (`tests/zns/G03_physical_writes_write_reset_write_is_physical`, `F01_read_written_lba`) |

### Table 4 — Trace-based-only fields (`IO_Flow_Parameter_Set_Trace_Based`)

The parser does not call `RequireKnownElements`: a misspelled element (e.g. `<Relay_count>`) is silently ignored and the field keeps its uninitialized value.

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `File_Path` | Path to the ASCII trace file to replay | string | `""` | — | Must open at `StartSimulation` time, or a fatal `PRINT_ERROR`. The content is not checked: with `Enabled_Preconditioning=true` (the default), an empty file or one whose first line is malformed causes a divide-by-zero while preconditioning statistics are gathered. Validated: Partial. Status: Implemented |
| `Percentage_To_Be_Executed` | Share of the trace to replay (only when `Relay_Count=1`). Unit: % | int | **uninitialized if omitted** | Depends on `Relay_Count` | Intended 1-100. A value `>100` prints "It is set to 100 %" but is **not** clamped (the constructor tests its parameter, which shadows the member), so with `Relay_Count=1`, `150` replays 1.5× the trace. A negative value is not rejected. **Only takes effect when `Relay_Count==1`** — see next row. Validated: No. Status: Implemented, conditionally dead |
| `Relay_Count` | Number of times the trace is replayed | int | **uninitialized if omitted** | Governs which of the two fields actually controls run length | `0` is silently accepted and produces zero requests. An important cross-field rule: `IOFlowTraceBased::StartSimulation` honors `Percentage_To_Be_Executed` only when `Relay_Count` is exactly `1`; any other value (`0`, `2`, `3`, …) replays the entire trace file that many times and `Percentage_To_Be_Executed` is silently, completely ignored — no warning. Validated: No. Status: Implemented |
| `Time_Unit` | Time unit of the trace's arrival-time column. Options: `PICOSECOND`, `NANOSECOND`, `MICROSECOND` (case-insensitive). | enum | **uninitialized if omitted** | **Never read after parsing**: arrival times are always interpreted as ns, whatever this says | Unrecognized → `PRINT_ERROR`. Validated: Yes. Status: Accepted |

**ASCII trace line format** (confirmed in `src/host/IOFlows/ASCII_Trace_Definition.h`): exactly 5 space-delimited fields, `<Arrival_Time> <Device_Number> <Starting_LBA> <Size_in_Sectors> <Type>`; fields must be separated by exactly one space. While the trace is counted (at load and for preconditioning statistics), a line with any other field count ends the count (treated as EOF, not an error); when the trace is replayed past the counted lines, such a line is read as a request (a line with fewer than five fields is indexed out of bounds), not treated as EOF. `Device_Number` is read but unused for addressing. `Type`: `0`=WRITE, `2`=TRIM/deallocate (exercised by `tests/storage/test_nvme_trim.py`); any other value, including `1`, garbage, or a type followed by a trailing space, is treated as READ. Arrival times across the file must be monotonically non-decreasing, or a fatal `PRINT_ERROR` fires; the check runs when the trace is loaded at simulation start, and again when workload statistics are gathered for preconditioning. Trace-based flows are rejected when the device is configured for ZNS.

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
lives in `DeserializeFromXml`, `StartSimulation` or the engine's
`Configure()`, so some bad KvGen settings are reported later than an
equivalent MoE mistake.

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `Trace` | Path to the LLM request trace to replay | string | `""` (required) | — | Empty → `PRINT_ERROR`. Validated: Yes. Status: Implemented |
| `Trace_Format` | Format of the request trace. Options: `AUTO` (detect from the file), `MOONCAKE`, `QWEN_BAILIAN` (exact case). | string | `AUTO` | — | Empty = `AUTO`. Unknown → `PRINT_ERROR` when the simulation starts. Validated: Yes. Status: Implemented |
| `Block_Tokens` | Tokens per KV-cache block (chunk). Unit: tokens | uint32 | `16` | — | Must agree with the trace's own chunking or the engine throws. Validated: Yes. Status: Implemented |
| `Time_Scale` | Multiplier that converts a trace timestamp to seconds (e.g. `1e-3` for a trace in ms). Unit: seconds per trace time unit | double | `1.0` | — | Must be `>0`. **Mutually exclusive with a non-empty `Trace_Time_Unit`** — both set is a fatal error. Validated: Yes. Status: Implemented |
| `Trace_Time_Unit` | Unit of the trace's timestamps; an alternative to `Time_Scale`. Options: `ns`, `us`, `ms` (lower-cased compare, so case-insensitive); resolves to a `Time_Scale`. | string | unset | Mutually exclusive with explicit `Time_Scale` | Validated: Yes. Status: Implemented |
| `Arrival_Model` | How trace arrivals are replayed. Options: `AS_RECORDED` (case-insensitive; the only accepted value). | string | `""` | — | **Validated then discarded** — `StartSimulation` hardcodes `ArrivalModel::AS_RECORDED` regardless of this field's parsed value. Validated: Yes. Status: Accepted (validated, then unused; only one value is legal) |
| `Limit` | Number of trace requests to replay; `0` = the whole trace. Unit: requests | uint64 | `0` (whole trace) | `workloadDone()` gate; under `Gpu_Sched` the engine also holds it (`KvWorkload::SetRequestLimit`), since the flow keeps stepping the scheduler until its batch drains | Validated: Yes under `Gpu_Sched` (`tests/kv/run_tests.py`, "KvGen S: <Limit> bounds the GPU scheduler"). Status: Implemented |
| `Model` | LLM whose KV-cache geometry sets the bytes per token. Options: `dsv4`, `dsv3`, `dsv2-lite`, `qwen3-8b`, `qwen3-32b`, `llama3-8b`, `llama3-70b` (exact case). | string | `qwen3-8b` | Only consulted if `Bytes_Per_Token==0`; unknown model + no override → `PRINT_ERROR` | Validated: Partial. Status: Implemented |
| `Bytes_Per_Token` | KV-cache bytes per token; overrides the `Model` lookup when nonzero. Unit: bytes | uint64 | `0` (derive from `Model`) | Overrides `Model`'s geometry lookup | Any value is accepted; `0` = derive from `Model` (an unknown `Model` is then an error). The resolved-0 guard is defensive: every model gives a nonzero size, so it is unreachable from XML. Validated: No. Status: Implemented |
| `Retain_GB` | Capacity budget of the SSD-resident KV cache. Unit: GB (×1e9 B) | double | `30.064771072` | Used only under `Eviction=LRU` | `>=0`; `0` = no separate budget (the cap is then the flow's whole address range). Validated: Yes. Status: Implemented |
| `Eviction` | Eviction policy of the SSD-resident KV cache. Options: `LRU`, `ARENA_WRAP`, exact case, like the other KV/MoE enums except `Arrival_Model` and `Trace_Time_Unit`. | string | `LRU` | Checked in `StartSimulation`, not at parse time | Validated: Yes. Status: Implemented |
| `Alloc_Granularity` | Allocation granularity of the KV store on the device. Unit: bytes | uint32 | `4096` | — | `0` is not rejected: blocks are then rounded to 512 B sectors, and only the ext4 model's block size falls back to `4096`. Validated: No. Status: Implemented |
| `Max_IO_Sectors` | Largest single I/O issued to the device; larger transfers are split. Unit: 512 B sectors | uint32 | `1024` | — | `0` or values `>65535` are **silently clamped to 65535** — unlike MoE's identically-named field, which rejects them. Validated: No. Status: Implemented |
| `Fs_Model` | Filesystem model between the KV cache and the device. Options: `ext4`, `none` (exact case). | string | `ext4` | — | Unknown → `PRINT_ERROR`. `ext4` also hardcodes a 5s commit interval (not configurable). Validated: Yes. Status: Implemented |
| `Gpu_Tier_Tokens` | Capacity of the GPU KV tier; `0` = no GPU tier. Unit: tokens | uint64 | `0` (no GPU tier) | `gpu_tier_bytes = tokens × bytes_per_token` | Validated: No. Status: Implemented |
| `Trim_On_Evict` | Deallocate an evicted chunk on the device: one NVMe deallocate (TRIM) per evicted extent, split at 65,535 sectors. `false` emits no deallocate, so the device keeps evicted chunks valid until their logical space is rewritten | bool | `true` (the engine's own default) | Boolean parser | Validated: Yes. Status: Implemented |
| `Dispatch_Put_us`, `Unlink_Overhead_us`, `Unlink_mbps` | Measured LMCache costs above the device: dispatch cost per put, synchronous unlink overhead, and unlink throughput. Unit: µs / µs / MB/s | double | `86.0` / `115.3` / `12280.0` | **Zeroed when `Gpu_Sched=true`**, so inert in that mode | `>=0`. Validated: Yes. Status: Implemented |
| `Read_Svc_Overhead_us`, `Read_Svc_Bandwidth_mbps` | Measured read-service cost above the device: per-read overhead and read-service bandwidth. Unit: µs / MB/s | double | `38.4` / `18566.0` | **Forced to 0 when `Gpu_Sched=true`** (prevents double-charging the device) | `>=0`. Validated: Yes. Status: Implemented, conditionally inert |
| `IO_Threads` | Number of I/O threads issuing KV-cache I/O. Unit: threads | uint32 | `4` | — | Passed to the engine but inert in this flow: the engine's write-executor pool is used only when its service model is on, and the flow hardcodes it off (`svc_bandwidth_mbps=0`). Validated: No. Status: Accepted |
| `Max_Concurrent_Requests` | Maximum LLM requests served at once (the batch width); `0` = unbounded. Unit: requests | uint32 | `0` (unbounded) | — | **Required non-zero when `Gpu_Sched=true`** (parse-time error otherwise). Validated: Partial. Status: Implemented |
| `Saturate_Admission` | Ignore trace timestamps and admit a request the instant a concurrency slot frees (fixed-concurrency load) | bool | `false` | Only meaningful if `Max_Concurrent_Requests!=0` | Standard true/false/1/0. Validated: Yes. Status: Implemented |
| `Prefill_Fixed_ms`, `Prefill_Tok_Per_s`, `Tpot_ms`, `Decode_Start_ms` | Scalar serving model: fixed prefill cost, prefill throughput, time per output token (TPOT), and decode start delay. Unit: ms / tokens/s / ms per token / ms | double | `0.0` | `Prefill_*` apply only to the scalar residency model (`Gpu_Sched=false` and `Max_Concurrent_Requests!=0`); `Tpot_ms` also times decode-cache puts in both modes; `Decode_Start_ms` is used only for decode-cache puts, so it has no effect unless `Save_Decode_Cache=true` | `>=0`. Validated: Yes. Status: Implemented |
| `Save_Decode_Cache` | Also store the KV cache produced during decode (`DECODE_PUT`) | bool | `false` | Gates `DECODE_PUT` emission and end-of-`Limit` flush | Validated: Yes. Status: Implemented |
| `Max_Output_Tokens`, `Force_Output_Tokens` | Cap on output tokens per request (the driver's `max_tokens`; `0` = the trace's value) / exact output tokens per request. Unit: tokens | uint32 | `0` | — | **Mutually exclusive** — both nonzero throws inside the engine's own `Configure()`. Validated: Yes. Status: Implemented |
| `Immediate_Visibility` | Diagnostic only: makes writes visible for reuse immediately, taking the device out of the reuse decision | bool | `false` | Diagnostic escape hatch only — removes the device from the reuse decision; not a modeling option | Validated: Yes. Status: Implemented (debug use only) |
| `Gpu_Sched` | Replace the scalar serving model with a step-level model of the vLLM GPU scheduler | bool | `false` | When `true`, zeroes `Dispatch_Put_us`, `Unlink_Overhead_us`, `Unlink_mbps`, `Read_Svc_Overhead_us` and `Read_Svc_Bandwidth_mbps`, and uses the `Sched_*` group below | Requires `Max_Concurrent_Requests!=0`, `Sched_Prefill_Tok_Per_s>0`, `Decode_Base_ms>0` and `Sched_Token_Budget>0`. (Reads are closed-loop in every run, independent of this flag, but device read completions only gate anything when `Max_Concurrent_Requests!=0`.) Validated: Yes. Status: Implemented |
| `Sched_Token_Budget`, `Gpu_KV_Tokens`, `Sched_Pipeline_Steps`, `Sched_Block_Tokens`, `Sched_Prefill_Tok_Per_s`, `Decode_Base_ms`, `Decode_ms_Per_1k`, `Connector_ms_Per_Chunk` | GPU scheduler model: per-step token budget, GPU KV capacity, pipeline steps, KV block size, prefill rate, decode base time, decode time per 1k tokens, connector time per chunk. Unit: tokens / tokens / passes / tokens / tokens/s / ms / ms per 1k tokens / ms per chunk | uint32/uint64/double | `2048`/`0`/`2`/`16`/`4780.0`/`10.1685`/`0.0903`/`2.1441` | — | **Only active when `Gpu_Sched=true`**, inert otherwise. With `Gpu_Sched=true` the engine refuses `Sched_Prefill_Tok_Per_s<=0`, `Decode_Base_ms<=0` and `Sched_Token_Budget=0`; `Sched_Block_Tokens=0` is silently raised to `1`; `Gpu_KV_Tokens=0` = unbounded. Other fields are not range-checked; a negative value in any of the four double fields is rejected at parse time whatever `Gpu_Sched` is. Validated: Partial. Status: Implemented, conditional |
| `Latency_Out` | Path of the per-request TTFT / decode-step CSV; empty = not written | string | `""` | Per-scheduled-request CSV (see Output Reference) | Written only when `Gpu_Sched=true` AND non-empty. Validated: No. Status: Implemented, conditionally inert |

### KV_Session (`IO_Flow_Parameter_Set_KV_Session`)

Validation architecture note: essentially every cross-field/range check
here lives in `IOFlowKVSession::ValidateSimulationConfig` (called before
`StartSimulation`), not in the parser.

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `Address_Layout_Seed` | Address-layout seed: permutes which device prefix region each logical session occupies; `0` = identity layout | uint32 | `0` (identity layout) | Affine permutation of the prefix pool | Validated: No. Status: Implemented |
| `Session_Slot_Index` | Index of this flow's session slot. Unit: slot index | uint32 | `0` | — | Must be `< Active_Session_Slots`. Not checked for consistency across flows: two flows claiming the same slot abort at setup with an uncaught `Duplicate object key` exception, not a config error. Validated: Partial. Status: Implemented |
| `Active_Session_Slots` | Number of concurrently active session slots (one NVMe queue pair each). Unit: slots | uint32 | `1` | — | Must be nonzero; `× Wave_Count` must not overflow `unsigned int`. Not checked for consistency across flows. Validated: Partial. Status: Implemented |
| `Layers_Per_Session` | Layers per logical session; a layer starts only after the previous layer's reads complete and the compute interval elapses. Unit: layers | uint32 | `32` | Combines into prefix size | `>0`. Validated: Yes. Status: Implemented |
| `Requests_Per_Layer` | Read requests issued per layer. Unit: requests | uint32 | `64` | Same | `>0`. Validated: Yes. Status: Implemented |
| `Request_Size_Sectors` | Size of each read request. Unit: 512 B sectors | uint32 | `256` (128 KiB) | Same | `>0`. Validated: Yes. Status: Implemented |
| `Max_Outstanding_Requests` | Per-session queue depth. Unit: requests | uint32 | `32` | Per-session queue depth | `>=1`. Validated: Yes. Status: Implemented |
| `Compute_Interval_Nano_Sec` | Compute time after a layer's last read completes, before the next layer starts (also applied after the last layer). Unit: ns | uint64 | `1562500` (1.5625 ms) | Gates layer-to-layer advance | No explicit lower bound (0 not refused). Validated: No. Status: Implemented |
| `First_Wave_Start_Nano_Sec` | Arrival time of the first session wave. Unit: ns | uint64 | `0` | — | Validated: No. Status: Implemented |
| `Wave_Interval_Nano_Sec` | Interval between session wave arrivals. Unit: ns | uint64 | `0` | — | Must be nonzero if `Wave_Count>1`. A wave that is still running when the next one arrives fails mid-run. Validated: Partial. Status: Implemented |
| `Wave_Count` | Number of session waves, i.e. logical sessions run by each slot. Unit: waves | uint32 | `1` | Combines with `Active_Session_Slots` for the overflow check | `0` = the flow issues nothing. Validated: Partial. Status: Implemented |
| `Address_Space_Start_Sector`, `Address_Space_Sector_Count` | Start and size of the prefix address space shared by all slots. Unit: sectors | uint64 | `0` | — | `Sector_Count=0` falls back to this flow's own partition; in either case the range in force is cross-checked against the exact number of sectors `Wave_Count × Active_Session_Slots` prefixes need, and **rejected with a hard failure (not a warning) if capacity is too small**. Not checked against the device's capacity; `Start_Sector` is ignored when `Sector_Count=0`. Validated: Partial. Status: Implemented, Qualified (`tests/storage/test_t9c_kv_session_semantics.py`, `tests/unit/test_kv_prefix_exhaustion.cpp`) |
| `Record_Path_Prefix` | Path prefix for the record and capture output files; empty disables all output | string | `""` (disables all record/capture output) | Reused verbatim for both the records (`.requests/.layers/.sessions.csv`) and the capture (`.trace`/`.sidecar.csv`) files — no separate knob for the two | Validated: No. Status: Implemented |

### MoE (`IO_Flow_Parameter_Set_Moe`)

Validation architecture note: `IOFlowMoe::ValidateSimulationConfig()`
checks single-field ranges and enum names up front, unlike KvGen;
placement, trace and cache-tier checks still happen in `StartSimulation`
(from `ExpertPlacement::Build`, `MoeTraceLoader` and `MoeWorkload::Configure`).

| Parameter | Description | Type | Default | Dependencies | Notes |
|---|---|---|---|---|---|
| `Trace` | Path to the expert-routing capture (`.routing.jsonl`) | string | `""` (required) | — | Empty → `PRINT_ERROR`. Validated: Yes. Status: Implemented |
| `Model` | MoE model whose expert geometry is used. Options: `dsv2-lite`, `qwen3-30b-a3b`, exact case. | string | `dsv2-lite` | — | Unknown → `PRINT_ERROR`. Validated: Yes. Status: Implemented |
| `Limit` | Number of steps (forward passes) to replay; `0` = the whole capture. Unit: steps | uint64 | `0` (whole capture) | — | Validated: No. Status: Implemented |
| `Gpu_Cache_Experts` | Capacity of the GPU expert cache; `0` = tier off. Unit: experts (per layer if `Gpu_Cache_Per_Layer`) | uint32 | `0` (tier off) | Depends on `Model`, `Gpu_Cache_Per_Layer` | If per-layer, must be `<=` the resolved model's experts-per-layer, or a pool that can never fill is rejected. See `Host_Cache_Experts` for the cross rule with the host tier. Validated: Partial. Status: Implemented |
| `Gpu_Cache_Per_Layer` | Size the GPU expert cache as one pool per layer instead of one shared pool | bool | **`true`** (deliberately differs from the underlying library's own default of `false`, to match the reference deployment's one-pool-per-layer reality) | — | Validated: Yes. Status: Implemented |
| `Host_Cache_Experts` | Capacity of the host (CPU memory) expert cache; `0` = tier off. Unit: experts | uint32 | `0` (tier off) | Depends on `Gpu_Cache_Experts`, `Gpu_Cache_Per_Layer` | With `Gpu_Cache_Per_Layer=false`, `0 < Host_Cache_Experts < Gpu_Cache_Experts` is refused by the engine with an uncaught exception, which aborts the process instead of printing a config error. Validated: Partial. Status: Implemented |
| `Gpu_Policy` | Eviction policy of the GPU expert cache. Options: `LRU`, `FIFO`, `LFU`, exact case. | string | `LRU` | — | **`OPTIMAL` is explicitly refused by name** at parse time, in any case (Belady needs future references nothing supplies; would silently degrade to FIFO while claiming to be the ceiling). Validated: Yes. Status: Implemented. **There is no `Host_Policy` XML element at all** — the engine's host/CPU tier eviction is hardcoded to LRU, unconfigurable from XML |
| `Max_IO_Sectors` | Largest single I/O issued to the device. Unit: 512 B sectors | uint32 | `256` | — | Explicitly validated `>0` and `<=65535` (NVMe NLB ceiling) — unlike KvGen's identically-named field, which silently clamps. Validated: Yes. Status: Implemented |
| `Alloc_Granularity` | Allocation granularity of the expert store on the device. Unit: bytes | uint32 | `4096` | — | `>0`. Validated: Yes. Status: Implemented |
| `Xfer_KiB` | The expert loader's own read size. Unit: KiB | uint32 | `1024` | Loader's own read size, splits independently of `Max_IO_Sectors` | `>0`. Validated: Yes. Status: Implemented |
| `Placement` | How experts are laid out on the device. Options: `STORE_ORDER`, `LAYER_MAJOR`, `EXPERT_MAJOR`, `RANDOM`, `HASH_PARTITION`, `HOT_COLD`, exact case. | string | `STORE_ORDER` | `STORE_ORDER` requires `Store_Order`; `HOT_COLD` requires `Regions>=2` (checked only with `Fs_Model=none` and `Ssd_Count=1`); `RANDOM` uses `Seed`; `Ssd_Count>1` uses `Max_IO_Sectors` as the stride, and the aligned expert footprint must be a whole multiple of `Max_IO_Sectors × 512` B or the run is refused at start | Validated: Yes. Status: Implemented |
| `Store_Order` | Path to a CSV of `layer,expert` rows giving the reference store's on-disk order | string | `""` | — | Required under `Placement=STORE_ORDER`, but read whenever non-empty: an unreadable or empty file aborts. Malformed rows are silently skipped, duplicates are not detected, and an expert missing from the file fails mid-run. Validated: Partial. Status: Implemented |
| `Fs_Model` | Filesystem model between the expert store and the device. Options: `none`, `ext4` (exact case). | string | `none` (differs from KvGen's `ext4` default) | — | **`ext4` is incompatible with `Ssd_Count>1`** — both set throws inside the placement library. Validated: Yes. Status: Implemented |
| `Regions` | Region count: `HASH_PARTITION`'s span count / `HOT_COLD`'s regions. Unit: regions | uint32 | `1` | Meaningful only for `HASH_PARTITION`/`HOT_COLD` | `>=1`; `HOT_COLD` needs `>=2`, but `Regions` and the `>=2` rule apply only with `Fs_Model=none` and `Ssd_Count=1`. Validated: Yes. Status: Implemented |
| `Hot_Fraction` | `HOT_COLD`'s hot share. Unit: fraction | double | `0.1` | Meaningful only for `HOT_COLD` with `Fs_Model=none` and `Ssd_Count=1` | `[0,1]`. Validated: Yes. Status: Implemented |
| `Seed` | Random seed for `Placement=RANDOM` | int | unset (library default `7`) | Used only by `Placement=RANDOM` | Parsed leniently (`stoi`). Validated: No. Status: Implemented (`RANDOM` only) |
| `Ssd_Count` | Number of channel groups standing in for SSDs behind one host. Unit: channel groups | uint32 | `1` | `>1` uses `Max_IO_Sectors` as the stride (see `Placement`), incompatible with `Fs_Model=ext4` | `>=1`. **Deliberately not cross-checked against the simulator's actual configured device count** (explicit design decision). Validated: Yes. Status: Implemented |
| `Layer_Compute_us`, `Host_Per_Expert_us` | Per-layer compute time, and host-side work per fetched expert beyond the device read. Unit: µs | double | `0.0` | Measured constants; `0` = instantaneous | `>=0`. Validated: Yes. Status: Implemented |
| `Lookahead_Layers` | How many layers past the one about to compute the fetcher may prefetch; `0` = demand-driven. Unit: layers | uint32 | `0` (demand-driven) | — | Validated: No. Status: Implemented; Qualified at `0` only (`tests/moe/run_tests.py`) |
| `Max_Inflight_Experts` | Maximum expert reads in the device at once. Unit: experts | uint32 | `1` | — | **Explicitly refused at `0`** (a prior silent clamp to 1 is now unreachable from config). Validated: Yes. Status: Implemented, Qualified (`tests/moe/run_tests.py`) |
| `Steps_Out`, `Fetches_Out` | Output paths: per-forward-pass CSV / per-expert-fetch CSV; empty = not written | string | `""` (no file) | Per-pass / per-fetch CSV (see Output Reference) | Validated: No. Status: Implemented |


## Known documentation/validation gaps this pass did not close

- `Enabled_Preconditioning` and most other booleans across
  `DeviceParameterSet.cpp` still use the pre-existing
  "anything but FALSE means true" parsing — only `Ideal_Mapping_Table`
  (explicitly named in this release's approved fixes) and the two
  `Host_Parameter_Set` booleans were converted to strict parsing (some workload
  booleans are strict as well, e.g. the KV/MoE ones parsed by `ParseBoolean`). A
  wholesale conversion of every boolean in this large file was judged
  out of scope for a narrowly-targeted release pass.

§3.4 (DRAM parameter validation), §3.5 (cache-capacity zero policy),
and §3.6 (writeback watermark/sharing validation) from this release's
own approved fix list, previously listed here as not implemented, are
now **implemented and documented** (§3.5 and §3.6 are also tested; no test
exercises a §3.4 rejection) — see the "Data cache" section above for the specific fields
and their validation, and `tests/storage/test_data_cache_zero_capacity.py`,
`test_dirty_writeback_watermarks.py`, and
`test_cache_mixed_streams_writeback.py` for the regression coverage.
