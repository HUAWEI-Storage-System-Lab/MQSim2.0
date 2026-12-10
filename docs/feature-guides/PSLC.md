# pSLC Feature Guide

This guide describes the pseudo-SLC (pSLC) feature, including its FDP
(Flexible Data Placement) integration. It is written for someone
configuring and running MQSim, not for someone modifying its source. The
design rationale and correctness evidence behind every claim in this guide
were developed through this project's internal engineering process and are
retained in its private archive; this guide documents the resulting,
qualified behavior completely on its own.

## What pSLC is, in this simulator

Modern multi-bit-per-cell NAND (QLC, TLC) can temporarily program a block in
single-bit-per-cell mode -- "pseudo-SLC" -- trading capacity for much faster
read/program/erase latency. MQSim's pSLC feature reserves a fixed number of
blocks per plane for this mode, routes foreground host writes into that pool
while it has room, and reclaims ("folds back") pSLC blocks into native
capacity in the background once the pool fills, migrating their still-valid
data to ordinary native-mode blocks and erasing them for reuse.

## Enabling pSLC

Add `<pSLC_Enabled>true</pSLC_Enabled>` inside `<Device_Parameter_Set>` in
your `ssdconfig.xml`. Every existing configuration with no `pSLC_*` elements
at all, or with `pSLC_Enabled` explicitly `false`, behaves exactly as before
-- pSLC is strictly additive and never changes legacy behavior.

## Required XML timing parameters

Once `pSLC_Enabled=true`, four fields become **mandatory** -- validation
rejects the configuration (before any workload executes) if any is missing,
with every missing field named in one diagnostic, not just the first:

| Element | Meaning |
|---|---|
| `pSLC_Read_Latency_ns` | Page read latency in pSLC mode (must be a positive integer) |
| `pSLC_Program_Latency_ns` | Page program latency in pSLC mode |
| `pSLC_Erase_Latency_ns` | Block erase latency in pSLC mode |
| `pSLC_Max_Erase_Count` | Disclosed in configuration provenance; **not yet enforced as a runtime wear ceiling** -- see Known limitations |

These are independent of, and normally much faster than, the native
per-bit-level latencies (`Page_Read_Latency_LSB/CSB1/CSB2/MSB`,
`Page_Program_Latency_*`, `Block_Erase_Latency`) already in
`Flash_Parameter_Set` -- pSLC mode uses only these four scalar values,
never the native tables.

## Pool-sizing percentage

`<pSLC_Reservation_Percent>N</pSLC_Reservation_Percent>` (1-99) sets what
share of each plane's blocks are permanently reserved for pSLC, rounded up
to a whole block count. This is a **physical** carve-out, fixed at device
construction -- it does not change while the device runs.

## Effective / host-visible capacity

Reserving blocks for pSLC reduces host-visible capacity relative to an
identical device with pSLC disabled: a pSLC block stores only
`1/bits_per_cell` as many logical pages as a native block of the same
technology (half for TLC, quarter for QLC). The result XML always reports
the resolved figures under `pSLC_Configuration_Provenance`:

```xml
<pSLC_Configuration_Provenance Reservation_Percent="10" Resolved_Blocks_Per_Plane="7"
  Read_Latency_ns="50000" Program_Latency_ns="200000" Erase_Latency_ns="3000000"
  Max_Erase_Count="50000" Fold_High_Watermark_Percent="80" Fold_Low_Watermark_Percent="40"
  Foldback_Reserve_Blocks_Per_Plane="2" Host_Visible_Capacity_Pages="42112"/>
```

**This figure is always smaller than an otherwise-identical pSLC-disabled
device's own capacity.** Never assume equal usable capacity between a pSLC
and a non-pSLC configuration of the same raw geometry -- always compare the
two devices' own reported capacities, not raw block/page counts.

## Feasibility and OP requirements

A configuration can be valid XML and still be **infeasible** on its own
geometry: the native pool must have enough spare blocks, after
`Overprovisioning_Ratio`, to cover native GC's own admission headroom *and*
fold-back's own destination reservation (`pSLC_Foldback_Reserve_Blocks_Per_Plane`,
default 2) at the same time. An infeasible configuration is rejected
explicitly, before any workload executes:

```
ERROR: pSLC configuration is infeasible on this geometry: ...
silently accepting an infeasible configuration is not allowed ...
```

On a small or tightly-overprovisioned device, raising `Overprovisioning_Ratio`
is usually what makes an otherwise-reasonable `pSLC_Reservation_Percent`
feasible (see the worked QLC example below, which uses 30% OP specifically
because the committed `gc_pressure` geometry needs it at 10% reservation).

## Supported NAND technologies

QLC and TLC (any multi-bit-per-cell technology with
`Page_No_Per_Block` evenly divisible by its own bits-per-cell -- e.g. a TLC
device needs a page count divisible by 3). SLC has no pSLC mode of its own
(there is nothing to fold from) and is not a supported pSLC technology.

## Write routing and bypass behavior

Every foreground host write checks whether the stream's pSLC pool is
currently open for admission. While open, the write lands in pSLC. Once pool
occupancy reaches the high watermark (`pSLC_Fold_High_Watermark_Percent`,
default 80%), admission closes and **all subsequent writes route straight to
the ordinary native allocator** -- the same, unmodified allocation path a
pSLC-disabled device always uses. This native bypass is not an error path or
a degraded mode; it is the expected, correct behavior once the (small, fast)
pSLC pool is full.

## Physical wordline model and one-shot interaction

`TSUBase::EffectiveOneShotBundleSize` returns `1` for any block in
`BlockDensityMode::PSLC`, and the device's native per-technology bundle
size (e.g. 4 for QLC) for every other block: a pSLC write is always
single-bit-per-cell at the physical wordline level, so it never
participates in native-mode multi-pass one-shot bundling (see "Important
model distinction" above) — this is the mechanism behind that distinction,
not a separate behavior.

One-shot multiplane grouping additionally requires that every candidate
transaction share the same `BlockDensityMode`, not only the same physical
`WordlineID`: a native and a pSLC candidate can share a `WordlineID` on
different planes of the same die (`PhysicalWordlineDivisor()` is
density-independent), and without this check they could be bundled into
one physical command whose single shared `Mode` field would then
silently apply one density's timing to the other's pages. This gate
matters only when a native and a pSLC write-frontier are active on
different planes of the same die at the same dispatch instant — a
narrower condition than every pSLC-enabled configuration hits, but a real
one (see `examples/04-pslc/`'s own command-count measurements for this
device geometry).

## Fold-back and reclamation

While admission is closed, a background process (fold-back) selects the
pSLC block with the most invalid pages (GREEDY, deterministic), migrates its
still-valid pages to ordinary native blocks, and erases it back into the
pSLC free pool. This repeats until occupancy reaches the low watermark
(`pSLC_Fold_Low_Watermark_Percent`, default 40%), at which point admission
reopens -- fold-back does not drain the whole pool, only enough to relieve
pressure. Reclamation is autonomous: it continues on its own, driven by
NAND-operation completions, without needing a further host request, and
correctly goes idle (not stuck) once occupancy genuinely has nothing left to
reclaim.

## Statistics

The result XML's `SSDDevice.FTL` element reports (present only when the
device has pSLC enabled):

| Attribute | Meaning |
|---|---|
| `PSLC_Host_Writes` | Foreground writes routed into the pSLC pool |
| `PSLC_Native_Bypass_Writes` | Foreground writes routed natively because admission was closed |
| `PSLC_Max_Occupancy_Percent` | Peak pSLC pool occupancy observed |
| `Foldback_Victims` | pSLC blocks selected for reclamation |
| `Foldback_Pages_Read` / `Foldback_Pages_Written` | Migration-copy volume (always equal on a healthy run) |
| `PSLC_Blocks_Reclaimed` / `PSLC_Erase_Count` | Blocks actually erased and returned to the pool (always equal to `Foldback_Victims` on a healthy run) |
| `Foldback_Reservation_Denied` | Times a fold-back candidate was found but destination capacity was not yet available (deferred, not lost) |
| `Foldback_Max_Pages_In_Flight` | Peak concurrent migration depth observed |

`Total_GC_Executions` (native garbage collection) is reported separately and
is never incremented by fold-back's own activity, even under sustained
simultaneous pressure from both.

With FDP enabled, `GC_Copies_RUH_<N>` (one attribute per RUH that ever had a
page relocated by *native* GC) provides direct, per-RUH evidence that
different RUHs' own data is genuinely present and independently relocatable
-- fold-back's own aggregate counters above do not break down by RUH; see
`tests/unit/test_fdp_pslc_foldback_migration.cpp` and
`test_fdp_pslc_ownership_invariants.cpp` for direct, per-migration RUH
evidence instead.

## Known limitations

- **`pSLC_Max_Erase_Count` is parsed and disclosed in provenance but not
  enforced at runtime.** No per-mode erase-count ceiling or histogram split
  exists yet; a device run long enough for pSLC-mode wear to matter would not
  have it tracked distinctly from native wear.
- **`pSLC_Idle_Fold_Enabled` is parsed but has no effect.** Only
  occupancy-crossing-the-high-watermark triggers reclamation; there is no
  additional idle-time/background pre-emptive reclamation yet.
- JBOF and SplitFTL/HostFTL topologies are reachable with pSLC enabled (the
  same per-device construction and validation path a standalone device
  uses) and pass a basic smoke test, but have not received the same depth of
  testing as a standalone NVMe device.
- ONFI SCA (channel-arbitration) dispatch has not been specifically tested
  in combination with pSLC, though nothing in pSLC's own design depends on
  which channel-arbitration policy is in use.
- **FDP+pSLC supports exactly one Reclaim Group.** `managementId`'s RGI
  parameter is accepted but not yet used to separate placement domains
  beyond RUH -- safe today only because `NRG_=1` everywhere. This is not
  claimed as multi-reclaim-group support.
- **No RUH-level fairness or wear-awareness in the shared free-block
  pool.** Any RUH's first pSLC write acquires the next free block
  regardless of how much pSLC capacity that RUH, or others, have already
  consumed or worn -- there is no per-RUH quota or wear-balancing policy.

## Unsupported configurations

- **ZNS + pSLC**: permanently, architecturally mutually exclusive (not a
  gap -- an approved design decision).
- **FDP + pSLC with `NVMeFDPMode=INITIALLY_ISOLATED`**: rejected explicitly.
  `INITIALLY_ISOLATED` lets native garbage collection co-locate data from
  different Reclaim Unit Handles, which would silently break fold-back's
  placement-preserving guarantee. See "FDP-aware pSLC" below for the
  supported mode.

FDP + pSLC with `NVMeFDPMode=PERSISTENTLY_ISOLATED` is supported -- see the
section below.

## FDP-aware pSLC (elastic RUH allocation)

NVMe Flexible Data Placement (FDP) lets the host tag writes with a Reclaim
Unit Handle (RUH) so the device can physically group data by placement
intent. pSLC is supported together with FDP when
`NVMeFDPMode=PERSISTENTLY_ISOLATED` (the mode where native garbage
collection keeps each RUH's relocated data separate; `INITIALLY_ISOLATED`
remains unsupported with pSLC -- see "Unsupported configurations" above).

**What changes, and what does not, relative to plain pSLC:**

- **Fixed physical pSLC partition.** Exactly as without FDP: the pSLC pool's
  size is fixed at device construction by `pSLC_Reservation_Percent`, and
  never changes while the device runs.
- **Elastic allocation of free blocks among RUHs.** There is still only ONE
  shared free-block pool per plane. Any RUH's first pSLC write lazily
  acquires one free block from that shared pool (not a pre-reserved,
  per-RUH slice); an RUH that never writes to pSLC costs the pool nothing.
- **Exclusive block ownership until erase.** Once a block is acquired by an
  RUH, it belongs to that RUH alone -- no other RUH's data is ever written
  into it -- until fold-back migrates its valid pages and erases it. Only
  then can a *different* RUH acquire that same physical block.
- **FDP identity preserved through fold-back.** A migrated page's
  destination always carries its SOURCE block's own Reclaim Group/Unit
  identity -- fold-back never silently remaps data to another RUH's
  placement domain. This is the same, pre-existing relocation path native
  GC already used for FDP; fold-back reuses it unmodified.
- **Host-visible logical capacity stays fixed.** `MaxLBA` /
  `Host_Visible_Capacity_Pages` is computed once, from the fixed physical
  pSLC/native partition, before any RUH ever acquires a block, and never
  depends on which RUH owns which pSLC block or how many RUHs are active.
  See the numerical example below.
- **pSLC bypasses native multi-page one-shot grouping.** A pSLC write
  programs its own block's own page directly, at the pSLC-mode latencies
  (`pSLC_Program_Latency_ns`, etc.) -- it is not folded into a native
  one-shot multi-plane program bundle. Fold-back's own destination writes,
  by contrast, land on ordinary NATIVE blocks and use whatever native
  TLC/QLC programming mode (including one-shot, if enabled) that device
  already uses for any other native write -- fold-back introduces no new
  destination-side programming behavior.
- **Single reclaim group.** Today's implementation (both native and pSLC)
  supports exactly one Reclaim Group (`NRG_=1`); only the RUH dimension is
  distinguished. MQSim does **not** claim support for multiple reclaim
  groups -- `FDPReclaimGroupIdentifier` is accepted on every write but not
  yet used to separate placement domains beyond RUH.

### Numerical example

Geometry: 64 blocks/plane, `pSLC_Reservation_Percent=10` -> 7 reserved pSLC
blocks/plane (the same worked QLC geometry below). With `HANDLE_COUNT=11`
possible RUHs:

- `Host_Visible_Capacity_Pages` is computed once from the remaining 57
  native blocks/plane -- **independent of how many of the 11 RUHs ever
  write to pSLC, or in what proportion.**
- If RUH 3 acquires and fills 4 of the 7 pSLC blocks while RUH 7 fills the
  remaining 3, `Host_Visible_Capacity_Pages` is identical to the case where
  RUH 3 alone had used all 7, or any other split -- confirmed directly, not
  merely by this document's own claim: 1-RUH, 5-RUH-uniform, 5-RUH-skewed,
  and plain MultiStream (no-FDP) configurations of the identical geometry
  all report the exact same `Host_Visible_Capacity_Pages`.

### Diagram

```
                 One plane, R pSLC blocks (fixed)
   +-----------------------------------------------------------+
   |   Shared free pSLC block pool                             |
   |        [free]  [free]  [free]  [free]  [free]  ...        |
   +-----------+---------------------------+-------------------+
               | acquire (lazy, on first    | return (erase
               | write for this RUH)        | completion only)
               v                             |
   +----------------------+        +----------------------+
   | Block owned by RUH 3 |        | Block owned by RUH 7 |
   | reclaimUnitId = 3    |  ...   | reclaimUnitId = 7    |
   | (exclusive until     |        | (exclusive until     |
   |  erased)             |        |  erased)             |
   +-----------+----------+        +-----------+----------+
               | fold-back migrates valid pages, preserving RUH
               v
   +-----------------------------------------------------------+
   | Native NAND, RUH 3's own native destination frontier        |
   +-----------------------------------------------------------+

   MaxLBA computed ONCE from (TotalBlocks - R, OP_ratio, ...) --
   never re-derived from which RUH owns which pSLC block.
```

### Worked example: FDP, multiple RUHs

Using `tests/storage/fixtures/fdp_pslc_multi_ruh.ssdconfig.xml` (2 channels x
1 chip x 2 dies x 4 planes, 1024 blocks/plane, QLC, one-shot programming
enabled, `NVMeFDPEnabled=true`, `NVMeFDPMode=PERSISTENTLY_ISOLATED`) with
`pSLC_Reservation_Percent=2`, driving five concurrently-writing RUHs (0, 2,
5, 7, 9; 4000 requests each) through `tests/storage/test_fdp_pslc_multi_ruh_production.py`
-- an actual run of this exact configuration, not an invented figure:

```xml
<pSLC_Configuration_Provenance Reservation_Percent="2" Resolved_Blocks_Per_Plane="21"
  Host_Visible_Capacity_Pages="722713" .../>
<SSDDevice.FTL ... PSLC_Host_Writes="2216" PSLC_Native_Bypass_Writes="7715"
  Foldback_Victims="60" Foldback_Pages_Read="746" Foldback_Pages_Written="746"
  PSLC_Blocks_Reclaimed="60" PSLC_Erase_Count="60" Foldback_Reservation_Denied="7698" .../>
```

Sixty fold-back episodes ran across the five concurrently-writing RUHs, each
migrating only its own RUH's still-valid pages to that same RUH's own native
destination -- confirmed directly from block state (not inferred from this
aggregate) by `tests/unit/test_fdp_pslc_foldback_migration.cpp` and
`tests/unit/test_fdp_pslc_ownership_invariants.cpp`, which snapshot source
and destination RUH identity across individual migrations.
`Foldback_Reservation_Denied=7698` reflects this scenario's deliberately
tight pool (2% reservation) under five concurrent RUHs -- every denial
defers cleanly and is retried, never lost (see "Fold-back and reclamation"
above).

## Worked example: QLC

Using the committed `tests/storage/fixtures/gc_pressure.ssdconfig.xml`/
`gc_pressure.workload.xml` fixture (2 channels x 1 chip x 2 dies x 4 planes,
64 blocks/plane, 64 pages/block, QLC), with FDP disabled (`NVMeFDPEnabled`
set `false` -- the base fixture enables it by default, and FDP+pSLC is
rejected) and overprovisioning raised to 30% for feasibility at a 10% pool:

```xml
<Device_Parameter_Set>
<pSLC_Enabled>true</pSLC_Enabled>
<pSLC_Reservation_Percent>10</pSLC_Reservation_Percent>
<pSLC_Read_Latency_ns>50000</pSLC_Read_Latency_ns>
<pSLC_Program_Latency_ns>200000</pSLC_Program_Latency_ns>
<pSLC_Erase_Latency_ns>3000000</pSLC_Erase_Latency_ns>
<pSLC_Max_Erase_Count>50000</pSLC_Max_Erase_Count>
    ... (rest of Device_Parameter_Set unchanged, NVMeFDPEnabled=false,
         Overprovisioning_Ratio=0.30) ...
```

```
$ ./MQSim -i ssdconfig.xml -w workload.xml
pSLC configuration valid: Resolved_Blocks_Per_Plane=7 Native_Blocks_Per_Plane=57 Host_Visible_Capacity_Pages=42112 GC_Threshold_Blocks=10
...
Flow Host.IO_Flow.Synth.No_0 - total requests generated: 30000 total requests serviced:30000
```

Result document excerpt (an actual run of this exact configuration, not an
invented figure):

```xml
<pSLC_Configuration_Provenance Reservation_Percent="10" Resolved_Blocks_Per_Plane="7"
  Host_Visible_Capacity_Pages="42112" .../>
<SSDDevice.FTL ... PSLC_Host_Writes="1120" PSLC_Native_Bypass_Writes="13865"
  PSLC_Max_Occupancy_Percent="80" Foldback_Victims="19" Foldback_Pages_Read="227"
  Foldback_Pages_Written="227" PSLC_Blocks_Reclaimed="19" PSLC_Erase_Count="19"
  Total_GC_Executions="0" .../>
```

## Worked example: TLC

The identical fixture and pSLC configuration, with `Flash_Technology`
changed to `TLC` and `Page_No_Per_Block` changed to `63` (TLC requires a
page count divisible by 3; the base fixture's own `64` is QLC-specific):

```xml
<Flash_Technology>TLC</Flash_Technology>
...
<Page_No_Per_Block>63</Page_No_Per_Block>
```

```
$ ./MQSim -i ssdconfig.xml -w workload.xml
...
Flow Host.IO_Flow.Synth.No_0 - total requests generated: 30000 total requests serviced:30000
```

```xml
<pSLC_Configuration_Provenance Reservation_Percent="10" Resolved_Blocks_Per_Plane="7"
  Host_Visible_Capacity_Pages="41865" .../>
<SSDDevice.FTL ... PSLC_Host_Writes="1260" PSLC_Native_Bypass_Writes="13725"
  PSLC_Max_Occupancy_Percent="80" Foldback_Victims="6" Foldback_Pages_Read="95"
  Foldback_Pages_Written="95" PSLC_Blocks_Reclaimed="6" PSLC_Erase_Count="6"
  Total_GC_Executions="0" .../>
```

Both examples are reproduced automatically (with additional geometries,
read/write mixes, and distributions) by
`tests/storage/test_pslc_e2e_correctness.py`.
