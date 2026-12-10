# Example 6 — ZNS: Sequential Zone-Managed Writes vs. Conventional Overwrites

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and conventions shared by every example here.

## Research question and mechanism

What changes, in write amplification and in what actually counts as a
reclamation event, when writes are sequential and zone-managed (ZNS, with
the host responsible for explicit zone resets) versus conventional random
overwrites that rely on the device's own garbage collection? And since a
conventional baseline's measured GC pressure is itself a function of which
block-management policy runs underneath it, how much of any difference is
attributable to ZNS specifically, versus to which conventional block
manager it happens to be compared against?

A ZNS device is written sequentially across one reused zone with explicit
host-issued zone resets, and compared against two conventional (non-ZNS)
baselines taking the same logical write volume as random overwrites — one
with FDP-enabled block management, one without.

## Experimental setup

All three runs use the same raw flash geometry: the shared `gc_pressure`
fixture's 2 channels × 1 chip × 2 dies × 4 planes × 64 blocks/plane × 64
pages/block QLC geometry, 16,384-byte (32-sector) pages.

- **Conventional, FDP-enabled block management**:
  `tests/storage/fixtures/gc_pressure.{ssdconfig,workload}.xml`, unmodified
  — `NVMeFDPEnabled=true` (its own default), 30,000 requests, 50% read,
  `Initial_Occupancy_Percentage=85` reached through write volume (not
  preconditioning), `Seed=6533`.
- **Conventional, non-FDP (bare `MultiStream`) block management**: the
  identical fixture and workload, with only `NVMeFDPEnabled` toggled to
  `false` — isolates FDP's own contribution to GC pressure (see below)
  from anything ZNS-specific.
- **ZNS**: the same geometry, `BlockManagementMode=ZNS`, `NVMeFDPEnabled=
  false` (ZNS and FDP are mutually exclusive by design —
  `docs/FEATURES.md`, `tests/zns/A02_mode_exclusivity_fdp_zns`),
  `ZNS_Stripe_Channels=2`/`Chips=1`/`Dies=2`/`Planes=4` (the stripe spans
  the whole device), `ZNS_Blocks_Per_Zone=1` → 64 zones of 32,768 sectors
  × 512 bytes/sector = 16 MiB each. `Zone_Mgmt_Script_Physical_Writes=
  true`, with a script that reuses a single zone (zone 0) across repeated
  fill/reset/refill cycles — fill, reset, refill, reset, refill, reset,
  final partial fill — rather than writing once each to several different
  zones: 3 × 32,768 + 21,576 = 119,880 sectors, the conventional runs' own
  logical write volume (`Write_Request_Count=14,985` ×
  `Average_Request_Size=8` sectors), with every cycle's writes reaching
  NAND and every reset genuinely freeing a zone that was actually
  physically written. Zone 0 is reused three times, not touched once —
  this is a sustained-write, repeated-reclamation-and-reuse comparison,
  not a one-shot fill of empty capacity. `ZNS_Active_Zones=1` (only zone 0
  is ever touched — a ZNS stream's writes are rejected outside its
  configured active-zone range).

### Why the conventional baselines differ

`NVMeFDPEnabled` is not a free choice for either conventional baseline,
and the difference between the two conventional rows below is not itself
a ZNS-related finding. On the conventional side, `NVMeFDPEnabled=true`
routes block management through `FlashBlockManagerFDP`, not through the
plain `MultiStream` manager
(`src/storage_subsystem/StorageSubsystemBuilder.cpp:320-396`). These two
managers reserve very different amounts of native free capacity on this
geometry:

- `FlashBlockManagerMultiStream` (`src/ssd/FlashBlockManagerMultiStream.cpp:118-131`):
  one allocation group **per stream**. This fixture's workload has 1
  stream, so 3 blocks/plane are committed to write frontiers up front.
- `FlashBlockManagerFDP` (`src/ssd/FlashBlockManagerFDP.cpp:118-137`): one
  allocation group **per (reclaim group × reclaim-unit handle)** — fixed
  at `NRG_=1` and `NRUH_=11` on this build, so all 11 handles reserve
  their own 3-block frontier set at construction regardless of whether
  the workload ever writes under that handle — `11 × 3 = 33`
  blocks/plane, against MultiStream's 3.

On this fixture's 64-block/plane geometry, that leaves MultiStream 61
free blocks/plane at start and FDP only 31. GC admits once a plane's free
pool drops below `GC_Exec_Threshold × block_no_per_plane = 0.05 × 64 = 3`
(`src/ssd/GCAndWLUnitBase.cpp:60-61`, identical for both managers). The
identical 14,985-write workload pushes FDP's much smaller pool below that
line; MultiStream's roughly double-sized pool never gets close. Zero GC
executions under non-FDP `MultiStream` on this geometry/workload is the
correct, expected consequence of its larger native headroom, not a
missing trigger or a defect — **this is FDP's reclaim-unit-handle frontier
reservation shrinking native free space, not a general property of FDP
placement isolation**, and it means the FDP-enabled column below is not a
representative "conventional random-overwrite WAF" figure in general.

A separate, smaller point: the workload-level `<ZNS_Reset_When_Full>` and
`<ZNS_Use_Zone_Append>` elements parse successfully but are never read
anywhere else in the codebase (confirmed by an exhaustive grep across
`src/` for both identifiers outside their own parse site in
`IOFlowParameterSet.cpp`). They have no effect on simulated behavior
regardless of value; this example drives every reset explicitly via
`Zone_Mgmt_Script` instead, the only mechanism confirmed to actually
issue one.

## Results and technical interpretation

| | Conventional, FDP-enabled | Conventional, non-FDP | ZNS |
|---|---:|---:|---:|
| Logical sectors written | 119,880 | 119,880 | 119,880 |
| `Total_GC_Executions` | 87 | 0 | 0 |
| Total GC page movement | 335 | 0 | 0 (no GC subsystem involvement) |
| `Total_Zone_Resets` (logical resets) | n/a | n/a | 3 |
| `Issued_Flash_Erase_CMD` (single-plane) | 87 | 0 | 0 |
| `Issued_Flash_Multiplane_Erase_CMD` | 0 | 0 | 12 |
| Issued erase commands (combined) | 87 | 0 | 12 |
| `Issued_UserIO_Flash_Program_Transaction` | 14,985 | 14,985 | 3,747 |
| `Issued_GC_Flash_Program_Transaction` | 335 | 0 | 0 |
| `Issued_Mapping_Flash_Program_Transaction` | 0 | 0 | 0 |
| Derived WAF (transaction-based) | 1.022 | 1.000 | 1.000 |
| `Device_Response_Time_Write` (µs) | 45,983.3 | 24,729.2 | n/a (see Limitations) |

Every figure above comes directly from `results.csv`, written only after
`run_experiment.sh` verifies (against the simulator's own output, not the
workload's configuration) that each run exited 0, printed nothing to
stderr, serviced the expected number of requests, raised zero ZNS
violations, and has a nonzero `Issued_UserIO_Flash_Program_Transaction` —
the WAF denominator. A run that fails any of these checks is refused
outright rather than producing a placeholder WAF of 1.000.

![Conventional (FDP-enabled / non-FDP) vs. ZNS](zns_vs_conventional.png)

**WAF formula, identical in basis for all three configurations**
(`src/ssd/SSDDevice.cpp`, matching `src/ssd/ZoneManager.h`'s own comment
— the same formula Example 5 uses):

```
waf_x1000 = (Issued_UserIO_Flash_Program_Transaction
             + Issued_GC_Flash_Program_Transaction
             + Issued_Mapping_Flash_Program_Transaction)
            * 1000 / Issued_UserIO_Flash_Program_Transaction
```

`SSDDevice::ReportResultsInXML` computes this the same way for every
`BlockManagementMode`, with one caveat: **the denominator defaults to a
*reported* WAF of 1.000 when `Issued_UserIO_Flash_Program_Transaction` is
0**, rather than an undefined value. This is not a silent trap here:
`SSDDevice::ReportResultsInXML`/`ZoneManager::ReportResultsInXML` also
emit a companion `Write_Amplification_Valid` attribute (`"true"`/
`"false"`), `false` exactly when the WAF value is this zero-denominator
placeholder. `run_experiment.sh` independently verifies
`Issued_UserIO_Flash_Program_Transaction > 0` for every run before
accepting any WAF value, and cross-checks that `Write_Amplification_Valid`
agrees.

**Conventional, FDP-enabled vs. non-FDP**: identical geometry, workload,
and seed, with only `NVMeFDPEnabled` toggled, produces a WAF of 1.022 (87
GC executions, 335 page movements, 87 single-plane erase commands) under
FDP versus an exact 1.000 under bare MultiStream — entirely explained by
FDP's narrower free-block headroom on this geometry, not by anything
ZNS-related. The same toggle also produces a large device-response-time
difference (45,983.3 µs vs. 24,729.2 µs, roughly 1.9×), consistent with
FDP's GC activity adding queueing/service time on top of the same user
writes, though this example does not decompose that latency difference
further.

**ZNS**: the measured result is a final aggregate, transaction-based WAF
of exactly 1.000 — zero GC-program transactions and zero mapping-program
transactions across the entire run, because `FlashBlockManagerZNS` never
routes through the GC subsystem at all for a ZNS device (structural, not
merely "didn't trigger this run" — see Limitations). This holds despite
genuine sustained reuse pressure: zone 0 is filled, reset, and refilled
three separate times (`Total_Zone_Resets=3`), because a reset eliminates
the zone's stale data *before* the refill rather than leaving it for a
device-side reclamation pass to find later. The zone census at the end of
the run — `IMP_OPEN=1` (zone 0, left open mid-way through its fourth,
partial fill), `EMPTY=63` (zone 0 was reset three times but ends open,
not reset again; the other 63 zones were never touched this run),
`FULL=0` — is exactly consistent with the script.

**ZNS zone reset erases physically.** Each of the three resets above
detaches that zone's backing blocks immediately (the logical reset itself
does not wait) and submits a real `NVMTransactionFlashER` per block
through the same TSU/PHY scheduling and NAND timing infrastructure
conventional GC's own erases use. This run's 12
`Issued_Flash_Multiplane_Erase_CMD` (0 single-plane) is the direct,
measured evidence: 3 logical resets × 4 physical erase commands each,
consistent with this device's 2-channel/1-chip/2-die/4-plane stripe
grouping the blocks a single zone owns across multiple physical planes
per command. `Issued_GC_Flash_Program_Transaction` and
`Issued_Mapping_Flash_Program_Transaction` remain exactly 0 throughout —
the erase transactions these commands carry are not conventional GC page
movement (no page is ever read or copied; a reset zone's data is
discarded, not relocated), which is why the transaction-based WAF above
is still exactly 1.000. A pending-erase block cannot be reallocated
before its own physical erase completes
(`tests/unit/test_zns_deferred_physical_erase.cpp`); the logical reset's
own completion is still reported before every one of its blocks' physical
erases has necessarily finished (the same host-visible-immediacy property
real ZNS devices' own asynchronous erase has), so a reset's reported time
is not itself proof every associated erase has completed at that instant.

Wear also spreads across physical blocks despite reusing one logical zone
repeatedly: `Max_Erase_Count_Difference_Across_Blocks=1` (not 3, which a
naive same-physical-blocks-every-time implementation would show). This
single number, from one run, is not treated as proof that wear leveling
is correct — the dedicated unit test `tests/zns/G02_wear_leveling_at_reset`
is the actual evidence for that, verifying the block manager's
coldest-block-first allocation at zone open in isolation; this run's
`Max_Erase_Count_Difference_Across_Blocks=1` is reported here only as a
result consistent with that already-verified mechanism under this
example's own sustained-reuse workload. Both flash chips are 99.6135%
idle over the run (`Fraction_of_Time_Idle=0.996135`), reflecting that
this is four short write bursts plus three resets, not a sustained
throughput workload — this run demonstrates the reclamation mechanism,
not a throughput measurement (see Example 14 for a concurrency/
throughput-focused ZNS experiment).

**This comparison does not isolate "ZNS's architecture" against
"conventional architecture" on equal footing.** The FDP-enabled
conventional column's 1.022 WAF is specific to an FDP-enabled block
manager on this exact 64-block/plane geometry; the non-FDP column shows
that the same conventional architecture, under a different (and on this
geometry, more generous) block-management policy, already reaches WAF
1.000 without any zone management at all. What this experiment actually
demonstrates is narrower and still real: under host-managed sequential
writes with explicit resets, there is no stale data for a GC subsystem to
ever relocate, so none moves — a structural property of the write
pattern, confirmed by `Total_GC_Executions=0`, not a general claim that
ZNS is faster or architecturally superior to conventional block
management, and not evidence of placement isolation between zones in the
sense Example 5's RUH comparison tests.

## Reproduction instructions

```
$ python3 generate_configs.py   # only needed if you change the base fixture
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

`run_experiment.sh` writes its fresh output to `_regenerated/results.csv`
(gitignored, disposable), never to the committed `results.csv` above —
see [`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
`plot_results.py` with no argument replots the committed reference; pass
`_regenerated/results.csv` to plot your own run. It also preserves each of
the three canonical runs' own raw `ssdconfig.xml`, `workload.xml`,
`workload_scenario_1.xml`, `stdout.log`, and `stderr.log` under
`_regenerated/canonical_run_evidence/{conv_fdp,conv_nonfdp,zns}/`, written
only once every acceptance check above has passed.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- Conventional: `Seed=6533` (the fixture's own, used by both FDP and
  non-FDP conventional runs). ZNS: `Seed=1` (unused — this workload is a
  deterministic `Zone_Mgmt_Script`, no RNG draw occurs on this path).
- Simulation results only; no hardware measurement involved.

## Modeling assumptions and limitations

- **`Device_Response_Time_Write` is not reported for ZNS and is not
  comparable to the conventional figures even where it exists.** The ZNS
  workload here is a deterministic `Zone_Mgmt_Script` (four isolated write
  bursts plus resets, chips 99.6% idle overall), not the conventional
  runs' sustained `QUEUE_DEPTH`-generator stream at queue depth 32 — the
  three were never run under comparable queueing/concurrency conditions,
  so no latency number is reported for ZNS rather than publishing a
  misleading one. ZNS writes do flow through the same finite
  write-staging admission path as every other `TURNED_OFF` write, and
  `Device_Response_Time_Write` does report a real, nonzero figure for this
  run if read directly from the result document; it is omitted from the
  table above for the comparability reason just given, not because the
  simulator fails to produce a value.
- **Zone resets have no conventional-side analog and are not charged
  against conventional's WAF or vice versa.** A zone reset is a real,
  explicit management operation that conventional block management never
  issues; conventional's own management operation (GC) has no ZNS-side
  equivalent either. Each side's distinct management-cost class is
  reported on its own terms, not folded into a single number.
- **No generalization to a universal ZNS performance advantage is made.**
  This result demonstrates one specific, structural property (no
  stale-data relocation under host-managed sequential writes) on one
  geometry and one matched write volume; it says nothing about ZNS's
  relative performance under read-heavy, highly-concurrent, or
  long-running workloads not tested here.
- `SSDDevice::ReportResultsInXML` still reports a WAF of 1.000 by default
  when a device has zero user-write program transactions, rather than an
  undefined value — the companion `Write_Amplification_Valid` attribute
  lets any consumer detect this case explicitly, and this example's own
  harness checks it.
- `ZNS_Reset_When_Full`/`ZNS_Use_Zone_Append` are dead configuration
  fields (confirmed by exhaustive grep across `src/`), flagged here for
  the maintainer's attention, not fixed.
