# ZNS Implementation — Testing Plan

This document is the source of truth for ZNS test coverage. It is written **before** any implementation code is changed so each implementation phase has a concrete acceptance criterion.

## Status legend

All tests currently **FAIL** because the implementation has not begun. As each implementation phase lands, the corresponding tests in this table should turn green.

Each test is tagged with an implementation **phase** (P1..P11), matching the phase numbering in the design summary at the end of the grilling session:

| Phase | Subject |
|-------|---------|
| P1    | Parameter plumbing — `BlockManagementMode` enum, XML (de)serialization, builder routing |
| P2    | `Zone` + `ZoneState` + `FlashBlockManagerZNS` skeleton (Open/Reset only) |
| P3    | `AddressMappingUnitZNS` — zone-descriptor translation only |
| P4    | NVMe opcode decoding (0x79/0x7A/0x7D), `UserRequestType` extension, `segmentUserRequest` routing |
| P5    | GC disable path + free-block pool sorted by erase count |
| P6    | `IOFlowZNS` + `IOFlowParameterSetZNS` + sample workload XML |
| P7    | Resource limits (MOR/MAR/ZASL) with LRU implicit-close |
| P8    | Background erase queue for resets |
| P9    | Stats + XML report (`<SSDDevice.ZNS>` section) |
| P10   | Preconditioning (zone-aware initial fill) |
| P11   | SplitFTL parity (`DPUHostInterface`, `HostFTLSimple`, `DeviceManager`) |

## Conventions

- All tests use a deliberately tiny flash geometry so individual cases finish in <5 s of wall-clock:
  - 2 channels × 1 chip × 1 die × 2 planes × 16 blocks × 64 pages × 4 KiB pages
  - → 64 erase blocks total, 16 MiB total flash
  - With default ZNS stripe (2 ch × 1 chip × 1 die × 2 planes × 1 block): **4 blocks per zone, 16 zones total**, **zone capacity = 2048 sectors (1 MiB)**.
- Random seeds are pinned (`<Seed>1</Seed>`) to keep runs reproducible.
- All synthetic workloads are deterministic (count-limited, not time-limited).
- Each test folder contains exactly four files:
  - `ssdconfig.xml`
  - `workload.xml`
  - `expected.json` — assertions in the schema described in `tests/zns/README.md`
  - `description.md` — 1–2 paragraph human-readable summary

## Categories

### A. Bootstrap & configuration (P1)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| A01 | `boot_minimal_zns`            | `<BlockManagementMode>ZNS</BlockManagementMode>` + zero requests. Simulator exits cleanly. Output XML contains `<SSDDevice.ZNS>` with `Total_Zones=16`, `Zone_Capacity_Sectors=2048`, `Zone_Size_Sectors=2048` (or next power of 2), `Max_Open_Resources=14`, `Max_Active_Resources=14`.              |
| A02 | `mode_exclusivity_fdp_zns`    | `<BlockManagementMode>ZNS</BlockManagementMode>` AND legacy `<NVMeFDPEnabled>true</NVMeFDPEnabled>` set. Simulator must abort during config validation. Stderr or stdout contains a clear "mutually exclusive" diagnostic. Non-zero exit code.                                                       |
| A03 | `invalid_stripe_geometry`     | `<ZNS_Stripe_Channels>3</ZNS_Stripe_Channels>` while the device only has 2 channels. Simulator must abort during config validation with a diagnostic that mentions the stripe parameter. Non-zero exit code.                                                                                         |
| A04 | `zone_size_derivation`        | Stripe = 1 channel × 1 chip × 1 die × 2 planes × 1 block, page = 4 KiB, sectors_per_page = 8. Expected: zone capacity = 1024 sectors (1 block × 64 pages × 2 planes × 8 sectors). Zone size = 1024 (already pow2). Verified in `<SSDDevice.ZNS>` attributes.                                         |

### B. Single-zone basic operations (P2, P3, P4)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| B01 | `single_sequential_write`     | One write of one page at LBA 0 of zone 0. Simulator completes. Zone 0 state becomes `IMP_OPEN`, write pointer = 8. No errors. `Issued_UserIO_Flash_Program_Transaction = 2` (one program per backing plane in the stripe).                                                                          |
| B02 | `fill_one_zone`               | Write 2048 sectors sequentially in zone 0 (= zone_capacity). Zone 0 state becomes `FULL`. `Issued_UserIO_Flash_Program_Transaction` = pages per zone (= 256). No GC writes, no mapping writes.                                                                                                       |
| B03 | `out_of_order_write_error`    | Write LBA 0, then LBA 16 (skipping LBA 8). The second write completes with NVMe status `ZONE_INVALID_WRITE` (or moral equivalent). Counted in `Sequential_Write_Violations` ≥ 1 in the ZNS stats.                                                                                                    |
| B04 | `write_past_zone_capacity`    | Write to LBA `zone_capacity + 0`, i.e., in the unmapped power-of-2 tail. Completes with `ZONE_BOUNDARY_ERROR`. (Only meaningful when zone_capacity < zone_size; for tests where they are equal, this test is skipped.)                                                                                |
| B05 | `zone_reset_then_rewrite`     | Fill zone 0 → reset → write LBA 0 again. Reset CQE comes back instantly. Subsequent write succeeds. `Total_Zone_Resets ≥ 1`. Backing erase blocks have `Erase_count ≥ 1`.                                                                                                                             |

### C. Zone management commands (P4)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| C01 | `explicit_open`               | Send Zone Mgmt Send `OPEN` on zone 0 (state EMPTY). Zone state becomes `EXP_OPEN`. `Max_Concurrent_Open_Zones_Observed ≥ 1`.                                                                                                                                                                          |
| C02 | `close_implicitly_open`       | Write 1 page in zone 0 (IMP_OPEN) → send Zone Mgmt Send `CLOSE`. Zone state becomes `CLOSED`. `Max_Concurrent_Active_Zones_Observed ≥ 1`.                                                                                                                                                             |
| C03 | `finish_partial_zone`         | Write 1 page in zone 0 → send Zone Mgmt Send `FINISH`. Zone state becomes `FULL`, WP = zone_capacity. Subsequent writes to zone 0 fail.                                                                                                                                                              |
| C04 | `reset_empty_zone`            | Send Zone Mgmt Send `RESET` on an EMPTY zone. Completes successfully; state stays EMPTY; no erases issued.                                                                                                                                                                                            |
| C05 | `report_zones`                | Send Zone Mgmt Receive `REPORT_ZONES`. Completion data describes all 16 zones with correct state/WP/capacity. Verified via a sentinel value in the ZNS stats.                                                                                                                                         |

### D. Zone Append (P4)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| D01 | `single_zone_append`          | Issue one Zone Append (8 sectors) to zone 0 with `ZSLBA=0`. Completion carries assigned LBA = 0. WP advances to 8.                                                                                                                                                                                    |
| D02 | `concurrent_zone_appends`     | Issue 16 Zone Appends (8 sectors each) to zone 0 in parallel (queue depth = 16). All 16 must complete with disjoint, contiguous assigned LBAs covering 0..127. WP ends at 128.                                                                                                                        |
| D03 | `zasl_violation`              | Issue a Zone Append larger than ZASL (e.g., 256 sectors when ZASL=128 sectors). Completes with NVMe error. `ZASL_Violations ≥ 1` in stats.                                                                                                                                                            |

### E. Resource limits (P7)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| E01 | `mor_lru_implicit_close`      | Override `<ZNS_Max_Open_Resources>2</ZNS_Max_Open_Resources>`. Open zone 0 (write 1 page), open zone 1, open zone 2. Zone 0 must be implicitly closed (state = CLOSED). `Total_Implicit_Closes ≥ 1`.                                                                                                  |
| E02 | `mar_exceeded_error`          | Override `<ZNS_Max_Active_Resources>2</ZNS_Max_Active_Resources>` and `<ZNS_Max_Open_Resources>2</ZNS_Max_Open_Resources>`. Open 2 zones, close them (still CLOSED counts as active), try to open zone 3. Expect NVMe error `TOO_MANY_ACTIVE_ZONES`. `MAR_Violations ≥ 1`.                            |

### F. Reads (P3)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| F01 | `read_written_lba`            | Write zone 0 with 128 sectors → read LBA 0..127. All reads succeed; `Issued_UserIO_Flash_Read_Transaction ≥ 2` (at least one per stripe plane).                                                                                                                                                       |

### G. GC and wear-leveling (P5)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| G01 | `waf_one`                     | Fill 8 zones (50% of device), read them back. No resets, no overwrites. `Issued_GC_Flash_Program_Transaction = 0`, `Issued_Mapping_Flash_Program_Transaction = 0`, `Issued_Flash_Erase_CMD = 0`, `Total_GC_Executions = 0`. Reported `Write_Amplification_Factor = 1.0` (within 1e-3).                |
| G02 | `wear_leveling_at_reset`      | Reset zone 0 → write 1 page → reset → write 1 page (×16 cycles). After many resets, observe that the backing erase blocks chosen at each open are not always the same physical block IDs — confirmed by `Max_Erase_Count_Difference_Across_Blocks ≤ 1` in stats.                                     |

### H. Multi-flow (P6, P7)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| H01 | `multi_flow_disjoint_subsets` | Two IOFlowZNS flows; flow 0 confined to channel 0, flow 1 to channel 1. Both fill their owned zones. Verify each flow only touched zones within its channel subset. `Flow_Zone_Crosstalk = 0`.                                                                                                       |

### I. Stats schema (P9)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| I01 | `stats_schema_present`        | Run B02 again and assert that the output XML contains every documented ZNS-stats attribute (zone state histogram for all 7 states, `Total_Zone_Resets`, `Total_Implicit_Closes`, `Sequential_Write_Violations`, `ZASL_Violations`, `MAR_Violations`, `Max_Concurrent_Open_Zones_Observed`, etc.).     |

### J. SplitFTL parity (P11)

| ID  | Test                          | What it checks                                                                                                                                                                                                                                                                                       |
|-----|-------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| J01 | `splitftl_fill_zone`          | Same workload as B02 but routed through SplitFTL (`<StorageType>SplitFTL</StorageType>`). Final zone state and WP identical to B02. Verifies SplitFTL plumbing matches conventional NVMe path.                                                                                                       |

## Phase → tests map

Use this when running incremental builds:

- **After P1**: A01, A02, A03, A04 should pass.
- **After P2**: B01, C04 should pass.
- **After P3**: B02 should pass.
- **After P4**: B03, B05, C01, C02, C03, C05, D01, D02, D03 should pass.
- **After P5**: G01 should pass.
- **After P6**: (synthetic workload now wired; the tests above can use IOFlowZNS instead of hand-crafted SQEs).
- **After P7**: E01, E02 should pass.
- **After P8**: F01 should pass with realistic latency bounds.
- **After P9**: I01 should pass and B05 should now observe `Total_Zone_Resets`.
- **After P10**: a preconditioning regression test (to be added) should pass.
- **After P11**: J01 should pass.

## Out of scope (for this initial test suite)

- Performance/throughput regression tests (separate effort; reuse the WAF/IOPS numbers already in the output XML).
- Cross-platform binary differences (Linux vs Windows MQSim build).
- Stress tests with >10⁶ requests (the suite focuses on correctness, not scale).
- Trace-replay ZNS workloads (will be covered in P11 follow-up).
