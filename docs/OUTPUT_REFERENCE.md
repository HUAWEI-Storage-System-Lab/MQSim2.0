# MQSim 2.0 Output Reference

Source-derived specification of the result-document (XML) schema MQSim
writes at the end of a run. Every attribute name below is read directly
from the reporter that writes it (`grep`-verified against the actual
`WriteAttributeString`/`WriteAttributeStringInline` call sites, not
copied from an earlier document without re-checking) — not inferred,
and legacy spelling is preserved exactly as the code emits it. Where
this document and `README.md`'s own, older output-category description
disagree, this document reflects the code as it stands.

**Scope**: Host I/O, FTL/device-level (including GC/wear-leveling, FDP
RUH attribution, and pSLC), ZNS, queue-probe, host-interface,
provenance/digest, DPU/JBOF/SplitFTL, and KV/MoE output are all now
documented at full attribute detail below, each against the actual
source rather than an earlier document. Two fields collected
internally but never written to any output at all
(`BlockEraseHistogram`, four dead per-stream GC/WL counters) were
found while completing this pass and are called out at their natural
location below rather than silently omitted. A third item, the
`Average_Page_Movement_For_WL` output field's own previously-known
numeric defect, was fixed — see that field's own entry below.

## Document structure

A run with N `<IO_Scenario>` entries in the workload file writes N
result documents, each named `<workload_file_stem>_scenario_<k>.xml`
(1-indexed). Root element: **`<MQSim_Results>`** (confirmed directly
from a fresh run's output, not assumed). Within it, the nesting
(from `main.cpp` and the reporters it calls) is:

```
<MQSim_Results>
  <Physical_Configuration_Provenance ... />             (self-closing, real XML attributes)
    <pSLC_Configuration_Provenance ... />                (child of the above; only if pSLC_Enabled)
  <Host>
    <Host.IO_Flow>
      <Name>...</Name> <Request_Count>...</Request_Count> ...   (CHILD ELEMENTS, not attributes -- see note below)
    </Host.IO_Flow>
    ... (one <Host.IO_Flow> per I/O flow)
  </Host>
  <SSDDevice...>
    <SSDDevice.HostInterface>
      <Name>...</Name>
      <SSDDevice.IO_Stream>
        <Stream_ID>...</Stream_ID> <Average_Read_Transaction_Turnaround_Time>...</...> ...   (also child elements)
      </SSDDevice.IO_Stream>
      ... (one <SSDDevice.IO_Stream> per registered stream)
    </SSDDevice.HostInterface>
    <SSDDevice.FTL Issued_UserIO_Flash_Read_Transaction="..." .../>   (self-closing, REAL attributes)
    <SSDDevice.TSU>
      <SSDDevice.TSU.User_Read_TR_Queue... Name="..." .../>           (self-closing, REAL attributes; one per channel x chip, repeated per queue kind, and per NVMe priority class under TSUPriorityOutOfOrder)
      ...
    </SSDDevice.TSU>
  </SSDDevice...>
  <ZNS stats, if Block_Management_Mode=ZNS>                           (self-closing, REAL attributes -- ZoneManager.cpp)
```

**Important, source-confirmed correction to how to read every table
below**: MQSim's `XmlWriter` has two distinct ways a reporter can
write out a named value, and the method names are misleading — the
non-`Inline` method (`WriteAttributeString`, called with an
`attr`/`val` pair) despite its name writes a **child element**
(`<attr>val</attr>`), not an XML attribute; only
`WriteAttributeStringInline` writes a genuine attribute on an
already-open, self-closing start tag. This was confirmed by reading
both methods' actual implementation in `src/utils/XMLWriter.cpp` and
cross-checked against a real result document, not assumed from the
method names. Each table below states which one applies, since parsing
code (XPath, a flat `attrib` dict, etc.) differs completely between
the two:

- **Child-element reporters** (use `<Name>` not `@Name`):
  `IOFlowBase` (Host I/O statistics), `HostInterfaceNVMe`/
  `HostInterfaceSATA` (host-interface and per-stream statistics).
- **Real-attribute reporters** (use `@Name`/`.get('Name')`): `FTL`,
  `ZoneManager` (ZNS), `Flash_Transaction_Queue` (the TSU per-queue
  elements, despite `QueueProbe`'s own separate, apparently-dead
  `ReportResultsInXML` using child elements instead — confirmed no
  caller of that one exists anywhere in `src/`).

## Physical configuration and result provenance

Written once per result document, before any statistic, by `main.cpp`.

| Attribute | Scope | Meaning |
|---|---|---|
| `Digest` | document | Opaque fingerprint (`Utils::ConfigFingerprint`) of the canonical physical configuration actually resolved for this run — the authoritative record of "what was simulated," since defaults/resolution can make the effective config differ from the literal input XML |
| `Digest_Algorithm` | document | Named by `Utils::PHYSICAL_CONFIG_DIGEST_ALGORITHM` |
| `Schema_Version` | document | `Utils::PHYSICAL_CONFIG_SCHEMA_VERSION` |
| `Scope` | document | Always the literal string `storage-subsystem-parameter-set` |
| `ONFI_Revision`, `ONFI_Interface_Family`, `ONFI_Protocol_Mode`, `ONFI_Timing_Mode`, `ONFI_Resolved_Rate_MTps` | document | **Only present when `Flash_Comm_Protocol=NVLPDDR4`.** A legacy (`NVDDR2`) run emits exactly the four attributes above and nothing more — several existing tests (`test_t3_physical_config_digest.py`) match this element expecting that exact legacy shape, so this is a load-bearing compatibility contract, not an arbitrary omission |

### `Digest` semantics: seed isolation and historical-value compatibility

`Digest` is computed over the resolved physical configuration,
including the configured random seed. As of this release, construction
no longer mutates any shared static seed state: the value folded into
`Digest` is the literal configured seed, isolated from any
construction-local RNG consumption that happens afterward. This has
two consequences worth knowing before comparing digests across runs or
across releases:

- **Equality and sensitivity semantics are unaffected and are what you
  should rely on**: two runs with an identical effective configuration
  always produce an identical `Digest`, and any configuration
  difference that is in scope for the digest always produces a
  different one. This holds both before and after the seed-isolation
  change described below.
- **Literal digest *values* are not guaranteed stable across this
  change.** A `Digest` recorded by a build predating this release's
  seed-isolation correction is not comparable, byte-for-byte, to a
  `Digest` recorded by the current build for what is otherwise the
  same configuration — the earlier value reflected a post-consumption
  residual (the configured seed plus however many devices' worth of
  RNG draws had already occurred by the time it was read), not the
  configured seed itself. A functional-behavior difference should
  never be inferred from a digest-value difference alone across that
  boundary; compare named functional fields (bytes transferred,
  commands, request counts, etc.) directly instead, or regenerate the
  historical baseline against the current build before comparing
  digests literally.

### `pSLC_Configuration_Provenance` (nested child, only when `pSLC_Enabled=true`)

| Attribute | Unit | Meaning |
|---|---|---|
| `Reservation_Percent` | % | As configured |
| `Resolved_Blocks_Per_Plane` | blocks | Computed pSLC pool size for this geometry |
| `Read_Latency_ns`, `Program_Latency_ns`, `Erase_Latency_ns` | ns | As configured |
| `Max_Erase_Count` | erase cycles | As configured — **disclosed here but not enforced as a runtime wear ceiling**, see `docs/SUPPORT_AND_LIMITATIONS.md` |
| `Fold_High_Watermark_Percent`, `Fold_Low_Watermark_Percent` | % | As configured |
| `Foldback_Reserve_Blocks_Per_Plane` | blocks | As configured |
| `Host_Visible_Capacity_Pages` | pages | The logical capacity actually visible to the host after reserving the pSLC pool |

## Host I/O statistics (per I/O flow)

Written by `IOFlowBase::ReportResultsInXML` as **child elements** of one
`<Host.IO_Flow>` container per flow (confirmed: `Name` is the flow's
own identifier string, e.g. `Host.IO_Flow.Synth.No_0`, written as
`<Name>Host.IO_Flow.Synth.No_0</Name>`, not an attribute value). Every
row below is a child-element tag name, e.g. `workload_scenario_1.xml`'s
`//Host.IO_Flow/Request_Count`, not `//Host.IO_Flow/@Request_Count`.

| Element (child of `<Host.IO_Flow>`) | Unit | Scope | Cumulative/avg/min/max | Meaning |
|---|---|---|---|---|
| `Name` | — | flow | — | The flow's own identifier |
| `Request_Count` | requests | flow | cumulative | Total requests from this flow, including TRIM (deallocate) requests |
| `Read_Request_Count`, `Write_Request_Count` | requests | flow | cumulative | A TRIM request is counted in neither — putting it in either would corrupt that direction's own byte/bandwidth/latency statistics |
| `IOPS`, `IOPS_Read`, `IOPS_Write` | ops/s | flow | average (over the full run) | |
| `Bytes_Transferred`, `..._Read`, `..._Write` | bytes | flow | cumulative | Excludes deallocated (TRIM) ranges — a TRIM moves no data |
| `Bandwidth`, `Bandwidth_Read`, `Bandwidth_Write` | bytes/s | flow | average | |
| `Device_Response_Time`, `..._Read`, `..._Write` | **microseconds** (confirmed from `IOFlowBase.h`'s own `GetDeviceResponseTime()`/`GetDeviceResponseTimeRead()`/`GetDeviceResponseTimeWrite()` declarations — an earlier draft of this document incorrectly stated nanoseconds; this is the one exception to this simulator's otherwise-universal nanosecond convention) | flow | average | Time from I/O-submission-queue enqueue to I/O-completion-queue removal |
| `Min_Device_Response_Time`, `Max_Device_Response_Time` | microseconds (same getters' declared unit) | flow | min/max | |
| `End_to_End_Request_Delay`, `..._Read`, `..._Write` | microseconds (`GetEndToEndRequestDelay()` and siblings, same header) | flow | average | Request-arrival to completion-queue removal (differs from device response time when NVMe multi-queue submission adds its own delay) |
| `Min_End_to_End_Request_Delay`, `Max_End_to_End_Request_Delay` | microseconds | flow | min/max | |
| `Lifetime_Seconds` | s | flow | — | How long this flow was actually active |
| `Workload_Window_Start`, `Workload_Window_End`, `Workload_Window_Seconds`, `Workload_Window_Observed` | ns/ns/s/bool | flow | — | The windowed-measurement sub-interval this flow's own `*_Workload_Window_*` figures below cover |
| `IOPS_Workload_Window`, `..._Read`, `..._Write`; `Bandwidth_Workload_Window`, `..._Read`, `..._Write` | ops/s, bytes/s | flow | average, windowed | Same meaning as their un-windowed counterparts, restricted to the workload window above |

## FTL / device-level statistics

Written by `FTL::ReportResultsInXML` under the `<*.FTL>` element.
Attribute names below are exactly as the source emits them (note the
inconsistent `Flash_Program_CMD_For_Mapping`/`Flash_Read_CMD_For_Mapping`
vs. `..._Flash_Program_Transaction`/`..._Flash_Read_Transaction` naming
— both pre-existing, not introduced or corrected this pass, since
renaming an output field is exactly the kind of change that breaks a
user's existing parsing script).

### Transaction-level counts (by origin)

| Attribute | Meaning |
|---|---|
| `Issued_UserIO_Flash_Read_Transaction`, `Issued_Mapping_Flash_Read_Transaction`, `Issued_GC_Flash_Read_Transaction` | Flash read transactions issued, by what caused them |
| `Issued_UserIO_Flash_Program_Transaction`, `Issued_Mapping_Flash_Program_Transaction`, `Issued_GC_Flash_Program_Transaction` | Same, for program transactions |

### Command-level counts (by physical command shape)

| Attribute | Meaning |
|---|---|
| `Issued_Single_Flash_Read_CMD`, `Issued_Flash_Interleaved_Read_CMD`, `Issued_Flash_Multiplane_Read_CMD`, `Issued_Flash_Copyback_Read_CMD`, `Issued_Flash_Multiplane_Copyback_Read_CMD` | Read command variants actually dispatched to flash |
| `Issued_Single_Flash_Program_CMD`, `Issued_Flash_Interleaved_Program_CMD`, `Issued_Flash_Multiplane_Program_CMD`, `Issued_Flash_Interleaved_Multiplane_Program_CMD`, `Issued_Flash_Copyback_Program_CMD`, `Issued_Flash_Multiplane_Copyback_Program_CMD` | Program command variants. The single-vs-multiplane one-shot split is scheduling-dependent — see `docs/SUPPORT_AND_LIMITATIONS.md` item 5 (resolved: a previously-stale pinned test expectation, not an accounting defect). |
| `Issued_Single_Plane_One_Shot_Program_CMD`, `Issued_Multiplane_One_Shot_Program_CMD` | One-shot (full-sequence) program commands specifically, placed at the end of the program-command group so every pre-existing field keeps its original position |
| `Issued_Flash_Erase_CMD`, `Issued_Flash_Interleaved_Erase_CMD`, `Issued_Flash_Multiplane_Erase_CMD`, `Issued_Flash_Interleaved_Multiplane_Erase_CMD` | Erase command variants |
| `Issued_Flash_Suspend_Program_CMD`, `Issued_Flash_Suspend_Erase_CMD` | Suspend commands issued |
| `Issued_Flash_Read_CMD_For_Mapping`, `Issued_Flash_Program_CMD_For_Mapping` | Flash commands issued specifically to service address-translation (mapping-table) reads/writes |

### CMT (cached mapping table) statistics

| Attribute | Meaning |
|---|---|
| `CMT_Hits`, `CMT_Misses` | Aggregate hit/miss count |
| `CMT_Hits_For_Read`, `CMT_Hits_For_Write`, `CMT_Misses_For_Read`, `CMT_Misses_For_Write` | Split by the triggering request type |
| `Total_CMT_Queries`, `Total_CMT_Queries_For_Reads`, `Total_CMT_Queries_For_Writes` | Denominator for the above hit rates |

### GC and wear-leveling

| Attribute | Meaning |
|---|---|
| `Total_GC_Executions` | GC invocation count |
| `Average_Page_Movement_For_GC` | Mean valid pages relocated per GC execution |
| `Total_WL_Executions` | Static wear-leveling invocation count — increments correctly |
| `Average_Page_Movement_For_WL` | The WL analogue of `Average_Page_Movement_For_GC`: `Total_page_movements_for_wl / Total_WL_Executions`, guarded to a true `0.000000` when `Total_WL_Executions` is zero. **Fixed**: `GCAndWLUnitBase::runStaticWearleveling`'s per-page migration loop now increments `Total_page_movements_for_wl` once per valid page actually migrated, at the same point (immediately inside the `IsPageValid` guard) that the analogous GC loop's own `RecordGcPageCopy` call sits — see `src/ssd/GCAndWLUnitBase.cpp`'s own comment at that site. Verified against a real, end-to-end static wear-levelling migration with an independently-known expected count (`tests/unit/test_n03_wl_page_movement_count.cpp`). Isolated to this one field: no write-amplification calculation and no other GC/WL accounting reads `Total_page_movements_for_wl` |
| `GC_Copies_RUH_<k>` | Per-Reclaim-Unit-Handle GC page-copy count (FDP configurations). **`k` ranges `0..10`** — bounded by `FDPPlacementIdentifierType::HANDLE_COUNT=11`, not `MAX_SUPPORT_STREAMS`; emitted sparsely (only handles with a nonzero count appear). Handles `0..9` are host-nameable RUHs; handle `10` is the internal default/fallback RUH used for writes with no placement identifier, so `GC_Copies_RUH_10` specifically means copies out of blocks written via that internal fallback, not a host-specified handle |
| `GC_Copies_No_RUH`, `GC_Copies_Unknown_RUH` | GC page copies not attributable to any specific RUH (`handle==INVALID_VALUE`), or to a handle `>=11` (an unidentifiable one) |

**Collected internally but not surfaced in any output** (found while
completing this reference, not previously disclosed): a full
per-(channel,chip,die,plane,erase-count) block-erase histogram is
actively maintained (`DeviceStats::BlockEraseHistogram`, updated on
every block erase) but has no reader anywhere outside `Stats.cpp`
itself — never written to the result document, never logged. Four
per-stream GC/WL counters (`Total_gc_executions_per_stream`,
`Total_gc_page_movements_per_stream`, `Total_wl_executions_per_stream`,
`Total_wl_page_movements_per_stream`, all `Stats.h`) are declared,
zeroed at reset, and **never incremented or read anywhere** — dead
fields, not a reporting gap. Neither is a regression in this release;
both are pre-existing and recorded here because Task 4 of this pass
asked GC output coverage to be checked against the source directly
rather than against what was previously documented.

### pSLC (per-device, at end of run — complements the provenance block above)

| Attribute | Meaning |
|---|---|
| `PSLC_Host_Writes`, `PSLC_Native_Bypass_Writes` | Host writes routed into the pSLC pool vs. writes that bypassed it directly to native-mode capacity |
| `PSLC_Max_Occupancy_Percent` | High-water mark of pSLC pool occupancy observed during the run |
| `Foldback_Victims`, `Foldback_Pages_Read`, `Foldback_Pages_Written` | Fold-back reclamation activity |
| `PSLC_Blocks_Reclaimed`, `PSLC_Erase_Count`, `PSLC_Blocks_Retired` | pSLC-pool block lifecycle counters |
| `Foldback_Max_Pages_In_Flight`, `Foldback_Reservation_Denied` | Fold-back concurrency/backpressure counters |

### Logical capacity and occupancy (FDP/preconditioning-related)

| Attribute | Meaning |
|---|---|
| `Usable_Logical_Page_Capacity`, `Mapped_Pages` | |
| `Requested_Total_Occupancy_Percent`, `Staged_Application_Occupancy_Percent`, `Background_Occupancy_Percent` | Occupancy figures used by the preconditioning selector |
| `Selected_Pages`, `Target_Pages` | Preconditioning page-selection bookkeeping |
| `Stream_ID` | Which I/O stream this occupancy figure belongs to, where applicable |

## Host interface statistics (`HostInterfaceNVMe` / `HostInterfaceSATA`)

Also written as **child elements**, not attributes (both use
`WriteAttributeString`, confirmed). The two differ in nesting:

- **NVMe**: `<SSDDevice.HostInterface>` carries one child `<Name>`,
  then one `<SSDDevice.IO_Stream>` child element **per registered
  stream**, each itself containing `<Stream_ID>` plus every metric row
  below.
- **SATA**: no per-stream nesting at all — every metric row below is
  written directly as a child of `<SSDDevice.HostInterface>` itself
  (one implicit stream, `SATA_STREAM_ID`), and there is no
  `<Stream_ID>` element in SATA's output.

| Element | Unit | Meaning |
|---|---|---|
| `Name` | — | The host interface's own identifier (direct child of `<SSDDevice.HostInterface>` in both) |
| `Stream_ID` | — | **NVMe only**, inside each `<SSDDevice.IO_Stream>` |
| `Physical_Commands_Submitted_Read`, `..._Write` | commands | |
| `Physical_Commands_Completed_Read`, `..._Write` | commands | |
| `Physical_Bytes_Serviced_Read`, `..._Write` | bytes | |
| `Average_Read_Transaction_Waiting_Time`, `..._Execution_Time`, `..._Transfer_Time`, `..._Turnaround_Time` | **microseconds** (confirmed: `HostInterfaceBase.h`'s own getter declarations) | Per-transaction latency breakdown, read side |
| `Average_Write_Transaction_Waiting_Time`, `..._Execution_Time`, `..._Transfer_Time`, `..._Turnaround_Time` | microseconds | Same, write side |

## Queue-probe statistics (every `*_TR_Queue` element under `<*.TSU>`)

Written once per queue instance (one instance per channel × chip,
replicated per queue kind — `User_Read_TR_Queue`, `User_Write_TR_Queue`,
`Mapping_Read_TR_Queue`, `Mapping_Write_TR_Queue`, `GC_Read_TR_Queue`,
`GC_Write_TR_Queue`, `GC_Erase_TR_Queue`; `TSUPriorityOutOfOrder` additionally
splits `User_Read_TR_Queue`/`User_Write_TR_Queue` per NVMe priority class).
The three `GC_*_TR_Queue` elements carry **both GC and static-WL**
traffic — there is no separate WL queue, and (unlike the user queues
under `TSUPriorityOutOfOrder`) they are never split by priority class
either. `TSUBase::ReportResultsInXML` itself is an empty no-op; all of
this comes from the two concrete TSU subclasses.

| Attribute | Unit | Meaning |
|---|---|---|
| `Name` | — | The queue instance's own identifier (encodes channel/chip/priority) |
| `No_Of_Transactions_Enqueued`, `No_Of_Transactions_Dequeued` | transactions | |
| `Avg_Queue_Length`, `Max_Queue_Length`, `STDev_Queue_Length` | transactions | |
| `Avg_Transaction_Waiting_Time`, `Max_Transaction_Waiting_Time` | ns | |

## ZNS statistics (`ZoneManager`, only when `BlockManagementMode=ZNS`)

| Attribute | Unit | Meaning |
|---|---|---|
| `Total_Zones` | zones | |
| `Zone_Size_Sectors`, `Zone_Capacity_Sectors` | sectors | |
| `Max_Open_Resources`, `Max_Active_Resources` | zones | As configured (MOR/MAR) |
| `Zone_Append_Size_Limit_KB`, `Zone_Append_Size_Limit_Sectors` | KiB / sectors | ZASL, both units |
| `Zone_Opens`, `Zone_Closes`, `Zone_Finishes`, `Total_Zone_Resets`, `Total_Zone_Appends` | count | Zone lifecycle operation counts |
| `Total_Implicit_Closes`, `Implicit_Open_Closures` | count | Implicit-open (MOR-triggered) closure counts |
| `EMPTY`, `IMP_OPEN`, `EXP_OPEN`, `CLOSED`, `FULL`, `READ_ONLY`, `OFFLINE` | zones | Current zone-state census, one attribute per NVMe ZNS zone-state name |
| `Max_Concurrent_Open_Zones_Observed`, `Max_Concurrent_Active_Zones_Observed` | zones | High-water marks |
| `MAR_Violations`, `ZASL_Violations`, `Zone_Boundary_Violations`, `Sequential_Write_Violations` | count | Each a distinct class of rejected/invalid zone operation attempted during the run |
| `Total_Report_Zones_Commands` | count | |
| `Write_Amplification_Factor_Times_1000` | WAF × 1000 (integer-scaled to avoid floating-point string formatting) | Reports `1000` (WAF 1.000) as a placeholder, not a measurement, when this device issued zero user-write program transactions — check `Write_Amplification_Valid` before treating this field as a real result |
| `Write_Amplification_Valid` | `true`/`false` | `false` exactly when `Write_Amplification_Factor_Times_1000` is a placeholder (zero user-write program transactions this run), `true` otherwise. Added so a consumer can distinguish "WAF measured as exactly 1.000" from "no user writes occurred, so WAF is undefined" without having to separately check `Issued_UserIO_Flash_Program_Transaction` itself |
| `Max_Erase_Count_Difference_Across_Blocks` | erase cycles | Wear-leveling spread indicator |
| `Flow_Zone_Crosstalk` | — | Multi-flow zone-isolation diagnostic (see `tests/zns/H01_multi_flow_disjoint_subsets`) |

## FDP and pSLC fold-back — cross-reference

FDP's own GC-attribution output is the `GC_Copies_RUH_*` family above
(now with its exact bound and per-handle semantics documented inline);
broader per-RUH placement statistics are exercised by
`tests/storage/test_fdp_preconditioning.py` and
`test_fdp_pslc_multi_ruh_production.py`. pSLC fold-back's provenance
block and FTL-level counters are both tabulated above in full;
`docs/feature-guides/PSLC.md` has worked examples of their actual
values for QLC/TLC fixtures. Nothing further to add for either.

## DPU / JBOF / SplitFTL output

Written by `DPUDevice::ReportResultsInXML` (confirmed reachable in
every real run: `main.cpp` calls `ReportResultsInXML` on whatever
`StorageSubsystem*` the builder returned, which is a `DPUDevice*` for
JBOF/SplitFTLSimple). Structure:

```
<DPUDevice>
  <DPUDevice.HostInterface>                 (child elements, WriteAttributeString)
    <Name>...</Name>
    <Queue_Fetch_Size>...</Queue_Fetch_Size>
    <DPUDevice.IO_Stream>                   (one per registered host stream)
      <Stream_ID>...</Stream_ID>
      <Average_Read_Transaction_Turnaround_Time>...</...>  (+ Execution/Transfer/Waiting, read and write)
    </DPUDevice.IO_Stream>
  </DPUDevice.HostInterface>
  <DPU.RequestEngine Policy="..." Blocks_Per_Page="..." [Stripe_Unit_Sectors="..."]
                      Host_Requests="..." Fragments="..."
                      Parent_Completions="..." DPU_Core_Count="..."
                      Fragments_Queued_For_Core="..." />   (self-closing, REAL attributes)
  <SSDDevice_0> ... </SSDDevice_0>          (one standard per-backend SSDDevice block per backend SSD)
  ...
</DPUDevice>
```

| Attribute/element | Attribute vs. child element | Unit | Scope | Meaning |
|---|---|---|---|---|
| `Name` (in `DPUDevice.HostInterface`) | Child element | — | Per-device | The DPU host interface's simulation-object ID |
| `Queue_Fetch_Size` (in `DPUDevice.HostInterface`) | Child element | commands | Per-device | The DPU's own effective host-facing fetch window, read back from the live object — the output-side confirmation that the frontend uses the DPU's `Queue_Fetch_Size` and the backends use their own, separate one (the Q-03 fix) |
| `DPUDevice.IO_Stream` (one per stream) → `Stream_ID`, `Average_Read/Write_Transaction_Turnaround_Time`, `..._Execution_Time`, `..._Transfer_Time`, `..._Waiting_Time` | Child elements | microseconds (same getters as `HostInterfaceBase`'s own per-stream statistics) | Per-stream | Per-stream latency breakdown, same meaning as the equivalent NVMe/SATA host-interface fields documented above |
| `DPU.RequestEngine` | **Self-closing element, real inline attributes** | — | Per-device (one engine regardless of backend count) | Emitted only when the DPU firmware object is non-null |
| → `Policy` | Real attribute | — | Per-device | Display name only — `"JBOF"` or `"SplitFTLSimple"`; both select the literal same `StripePlacementPolicy` class. The only field `test_jbof_splitftl_parity.py` strips before diffing the two modes' result documents byte-for-byte |
| → `Blocks_Per_Page` | Real attribute | logical blocks (sectors) per page | Per-device | Resolved from `JBOF_Logical_Page_Size` / backend `Page_Capacity` |
| → `Stripe_Unit_Sectors` | Real attribute, **conditional** | logical blocks (sectors) | Per-device | The stripe unit across the backends, from `DPU_Parameter_Set/Stripe_Unit_Sectors`. Emitted only when the unit spans more than one page |
| → `Host_Requests` | Real attribute | count, cumulative | Per-device | Host requests the engine received |
| → `Fragments` | Real attribute | count, cumulative | Per-device | Page-fragments the splitter produced across all host requests |
| → `Parent_Completions` | Real attribute | count, cumulative | Per-device | Host-level completions emitted (one per host request, on its last fragment) |
| → `DPU_Core_Count` | Real attribute | cores | Per-device | Echo of the configured value (a config echo, not a counter) |
| → `Fragments_Queued_For_Core` | Real attribute | count, cumulative | Per-device | Incremented only when a fragment's assigned core was not already free — direct, observable evidence of core contention; zero whenever `DPU_Core_Count==0` |
| `SSDDevice_<i>` (and its nested `.FTL`/`.TSU`/channel/chip tags) | Standard per-backend output | mixed | Per-backend SSD | Identical in shape to a standalone single-SSD run's own output — each backend reports independently, confirming the DPU holds no mapping and does no address translation of its own |

**No output at all** (confirmed by grep, not assumed): `DeviceManager`
(the backend transport/queueing layer — no visibility into per-backend
SQ/CQ head-tail, pending backlog, or command-ID pool exhaustion
anywhere in the result document) and `DataCache` (the DPU's own DRAM
staging model — `Data_Cache_Capacity`, the DRAM timing fields, and
`Data_Cache_Mode` are configured and have real runtime effect, but
none of `in_flight_bytes_`, DRAM-delay statistics, or even the
resolved cache mode are ever written to the result document; the
mode's effect is only indirectly visible via timing differences and a
stdout banner, not XML).

Every `DPU_Parameter_Set` field, even ones named above as "not
independently qualified," still has one universal observable effect:
all of them participate in the `Physical_Configuration_Provenance`
digest (`src/utils/PhysicalConfigDigest.h`'s own scope comment names
"the DPU, SplitFTL and fabric parameters" explicitly), so a
configuration difference anywhere in `DPU_Parameter_Set` is at minimum
visible as a digest change even where no other field is.

## KV and MoE workload output

**Structural asymmetry, confirmed by reading the code rather than
assumed**: all three KV/MoE flow types first write the generic
`Host.IO_Flow` base block (`Name`, `Request_Count`,
`Read/Write_Request_Count`, `IOPS*`, `Bytes_Transferred*`,
`Bandwidth*`, `Device_Response_Time*`, `End_to_End_Request_Delay*`,
etc. — the same fields the Host I/O statistics table above documents
for every flow type), then:

- **KvGen** writes its own ~29 fields as **direct, unwrapped siblings
  of `Host.IO_Flow`** under the host tag — no wrapping tag, no `Name`
  element identifying which flow they belong to. Harmless with exactly
  one KvGen flow per scenario (every shipped example/test), but a
  scenario with two KvGen flows would produce two sets of
  identically-named elements with nothing to tell them apart.
- **MoE** wraps its own ~23 fields in a sibling tag,
  `Host.IO_Flow.Moe` — still a sibling of `Host.IO_Flow`, not nested
  inside it, but at least grouped. The same multi-flow ambiguity
  applies if a scenario ever configures two MoE flows.
- **KV_Session has no `ReportResultsInXML` override at all** — it
  produces nothing beyond the generic base block; all of its own
  statistics go to CSV/trace side files instead (below).

### KvGen-specific fields (unwrapped siblings of `Host.IO_Flow`)

| Element | Unit | Meaning |
|---|---|---|
| `Requests_Replayed` | count | Requests the engine actually issued from the trace |
| `Block_Refs`, `Block_Hits` | count | Prefix-block lookups, and how many hit a resident block |
| `Blocks_Written`, `Blocks_Evicted` | count | Cache-block lifecycle |
| `Ops_Generated`, `Ops_Pending_At_End`, `Ops_Submitted`, `Ops_Completed` | count | I/O-op lifecycle; `Ops_Pending_At_End` should be 0 on a clean run (asserted by `tests/kv/run_tests.py`). `Ops_Submitted`/`Ops_Completed` count data ops (reads and writes) only; `Ops_Generated == Ops_Submitted + Trim_Requested + Ops_Pending_At_End` |
| `Trim_Requested` | count | Deallocate ops the engine produced for evicted chunks (`Trim_On_Evict`, default `true`) and the flow submitted |
| `Trim_Issued` | count | NVMe deallocate (TRIM) commands those ops became. Each command names at most 65,535 sectors (the NLB limit), so this exceeds `Trim_Requested` only when an evicted extent is longer. Counted in `Request_Count`, in neither `Read_Request_Count` nor `Write_Request_Count` |
| `Trim_Split`, `Trim_Completed` | count | Trim ops that needed more than one command, and device completions of the issued commands (`Trim_Completed == Trim_Issued` on a clean run). Written only when `Trim_Requested > 0` |
| `Restore_Reads_Completed`, `Avg_Restore_Latency_ns`, `Max_Restore_Latency_ns` | count/ns/ns | Reads that restore previously-evicted data, and their latency |
| `Miss_Absent`, `Miss_Deficit_Max_ns`, `Miss_Never_Completed`, `Miss_Unreadable` | count/ns/count/count | Breakdown of why a prefix-walk lookup missed |
| `CompleteWrite_Applied`, `..._FirstPerBlock`, `..._Missed`, `..._Stale`, `..._Failed` | count | Write-completion bookkeeping outcomes |
| `Blocks_Awaiting_Write_Completion` | count, end of run | Outstanding write completions |
| `CompleteRead_Missed`, `CompleteRead_Failed` | count | Read-completion bookkeeping outcomes |
| `Requests_Awaiting_Reads_At_End` | count, end of run | Requests still holding an outstanding restore read |
| `Clock_Skew_Max_ns`, `Clock_Skew_Avg_ns` | ns | Worst-case / mean `(simulator time − stamped op time)` at completion |
| `Sched_Passes`, `Sched_Admitted`, `Sched_Preemptions`, `Sched_Requests_With_TTFT`, `Sched_Requests_Without_TTFT` | count | **Only emitted when `Gpu_Sched=true`** — scheduler forward-pass bookkeeping; `..._Without_TTFT` is explicitly surfaced rather than silently absent |

**Separate file** (only when `Gpu_Sched=true` and `Latency_Out` is
non-empty): one CSV row per scheduled request —
`idx,input_tokens,computed_tokens,restored_chunks,ttft_sched_ms,tpot_sched_ms,tpot_n,tpot_mean_ms,load_ms,preemptions`.

### MoE-specific fields (wrapped in `Host.IO_Flow.Moe`)

| Element | Unit | Meaning |
|---|---|---|
| `Steps_Executed` | count | Forward passes completed |
| `Expert_Demands`, `Layer_Demands` | count | Expert/layer-level demand events |
| `GPU_Hits`, `Host_Hits`, `SSD_Loads` | count | Cache-tier hit/miss breakdown across GPU/host/SSD |
| `GPU_Evictions`, `Host_Evictions` | count | Per-tier eviction counts |
| `Staged_Experts` | count | Experts written during initial staging |
| `Device_Commands_Submitted`, `Device_Commands_Completed` | count | This flow's own device-command counters |
| `Expert_Fetches`, `Fetches_Generated` | count | Logical expert fetches completed / queued |
| `Commands_Generated`, `Commands_Pending_At_End`, `Commands_Outstanding_At_End` | count | Device-command lifecycle from those fetches |
| `Fetches_Pending_At_End`, `Fetches_Outstanding_At_End` | count, end of run | Un-issued / still-in-flight fetches |
| `Engine_Device_Reads`, `Engine_Device_Writes`, `Engine_Read_Bytes`, `Engine_Write_Bytes`, `Engine_Steps` | count/bytes/count | The engine's own independent accounting of the same activity (distinct counters from the flow's `Device_Commands_*`, since one is the adapter's view and the other the engine's) |
| `Mean_Fetch_ns`, `Max_Fetch_ns` | ns | Fetch-duration statistics |

**Separate files**: `Steps_Out` (one row per forward pass —
`step,phase,request_id,batch_tokens,start_ns,end_ns,step_ns,loads,device_ns`,
flushed after every row so a hung run still has partial data) and
`Fetches_Out` (one row per completed expert fetch —
`step,layer,expert,commands,start_ns,end_ns,device_ns,issue`; row order
is completion order, not issue order, once experts complete
out-of-order).

### KV_Session output

No XML fields beyond the generic base block. When `Record_Path_Prefix`
is non-empty (the single knob gating all of the below — `""` disables
everything), it writes:

| File | Columns |
|---|---|
| `<prefix>.requests.csv` | `slot,wave_id,logical_session_id,prefix_base_lba,layer_id,request_id,lba,size_bytes,issue_time_ns,completion_time_ns` |
| `<prefix>.layers.csv` | `slot,wave_id,logical_session_id,layer_id,layer_issue_time_ns,first_completion_ns,last_completion_ns,layer_service_time_ns,compute_start_ns,compute_end_ns` |
| `<prefix>.sessions.csv` | `slot,wave_id,logical_session_id,address_layout_seed,prefix_base_lba,arrival_time_ns,final_layer_completion_ns,ttft_ns` |
| `<prefix>.trace` | MQSim's generic 5-column ASCII trace format (`time device address size type`) — a direct replay input for `IOFlowTraceBased`, by design |
| `<prefix>.sidecar.csv` | `line_no,slot,wave_id,logical_session_id,layer_id,request_id,absolute_issue_time_ns,relative_issue_time_ns,session_arrival_ns,lba,size_sectors` — carries identity info the `.trace` format has no room for |

`Record_Path_Prefix` is reused verbatim for both the `.requests/.layers/.sessions.csv`
records and the `.trace`/`.sidecar.csv` capture — there is no separate
XML knob to point the two at different locations.

## Known output-accounting characteristic (resolved test expectation)

As stated above under command-level counts: the single- vs. multiplane
split reported by `Issued_Single_Flash_Program_CMD` and
`Issued_Flash_Multiplane_Program_CMD` depends on transaction scheduling
and GC victim selection at dispatch time, not a fixed property of a
workload (`tests/storage/test_q12_one_shot_program_commands.py`, 23/23
PASS against the current, re-pinned expectation). Every host request
completes correctly in every case. See `docs/SUPPORT_AND_LIMITATIONS.md`
item 5 for the full writeup.
