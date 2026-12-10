# Example 5 — FDP: Shared Placement vs. Distinct RUH for Hot/Cold Streams

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and conventions shared by every example here.

## Research question and mechanism

Does separating a hot (frequently-overwritten) write stream from a cold
(mostly first-write) stream into distinct FDP reclaim-unit handles (RUHs)
reduce GC page movement and write amplification, compared to placing both
under the same handle? Two write streams with very different overwrite
behavior share a device under two FDP placement policies — sharing one
reclaim-unit handle, or using distinct handles — to measure the effect on
GC page movement, write amplification, and latency.

## Experimental setup

One `ssdconfig.xml`, two workloads differing only in the cold stream's
`FDPPlacementHandle` (`workload_shared.xml`: both streams handle 1;
`workload_distinct.xml`: hot=1, cold=2). Both streams declare the same
channel/chip/die/plane set — they share the full device, as a real
hot/cold mix on one namespace would — so MQSim's address partitioning
unit splits each shared plane's physical pages evenly between the two
concurrent flows (`src/utils/LogicalAddressPartitioningUnit.h`:
`GetShareOfPhyscialPagesInPlane` is "the reciprocal of the number of
flows this device assigned that plane to").

- **Hot stream**: `Working_Set_Percentage=5`, `Seed=6533`, 8,000 requests.
- **Cold stream**: `Working_Set_Percentage=80`, `Seed=9001`, 8,000 requests.
- Both: `Read_Percentage=50`, queue depth 32, `Average_Request_Size=8`
  sectors, `NVMeFDPMode=PERSISTENTLY_ISOLATED`.
- Geometry: `Flash_Channel_Count=1`, `Chip_No_Per_Channel=1`,
  `Die_No_Per_Chip=1`, `Plane_No_Per_Die=2`, `Block_No_Per_Plane=128` —
  found empirically: the base `gc_pressure` fixture's own 64 blocks/plane
  cannot even start this workload (two streams sharing a plane this small
  exhaust the free-block pool outright — `ERROR:Requesting a free block
  from an empty pool!`), while 192 blocks/plane or more never triggers GC
  at this request count (`Total_GC_Executions=0`); 96–128 is the band
  that reaches real GC pressure without running the pool dry.

Held identical between the two runs: geometry, total logical data volume
(8,000 requests/stream, both streams), both streams' seeds, workload
intensity, and `Average_Request_Size`. **Only the cold stream's
`FDPPlacementHandle` differs.**

`Enabled_Preconditioning=true` is **not used** in either config, because
it fails on this exact shape (two concurrent streams declaring the same
channel/chip/die/plane set), reproduced independently of FDP:

```
ERROR:Stream 0 holds 24 valid physical pages after preconditioning, but the
mapping table accounts for only 0 user-data pages plus 12 mapping pages.
```

This reproduces identically with `NVMeFDPEnabled=true` and `=false`, and
even at `Initial_Occupancy_Percentage=0` on both streams — a pre-existing
limitation in multi-stream preconditioning bookkeeping when streams share
physical planes, unrelated to FDP placement or this example's design. It
is worked around (as in Example 4) by building GC pressure from the write
volume itself on an initially-empty device, never from a pre-filled
starting occupancy.

## Results and technical interpretation

GC actually ran in both configurations — the precondition required before
trusting any of the numbers below:

| | Shared placement | Distinct RUH |
|---|---:|---:|
| Requests serviced (hot / cold) | 8,000 / 8,000 | 8,000 / 8,000 |
| `Total_GC_Executions` | 85 | 85 |
| `Issued_UserIO_Flash_Program_Transaction` | 7,976 | 7,976 |
| `Issued_GC_Flash_Program_Transaction` | 1,413 | 1,533 |
| `Issued_Mapping_Flash_Program_Transaction` | 0 | 0 |
| Derived WAF (see formula below) | 1.177 | 1.192 |
| `Device_Response_Time_Write`, hot stream (µs) | 14,906.2 | 16,543.2 |
| `Device_Response_Time_Write`, cold stream (µs) | 13,793.1 | 15,794.2 |

`Issued_UserIO_Flash_Program_Transaction` is identical between the two
runs (7,976 both sides) — the same underlying write volume was needed
either way, so differences below are attributable to placement, not an
accidental workload change.

**Derived WAF formula** (`src/ssd/SSDDevice.cpp`, matching the comment in
`src/ssd/ZoneManager.h`, the same formula Example 6's conventional-side
WAF uses):

```
derived_waf_x1000 = floor(
    (Issued_UserIO_Flash_Program_Transaction
     + Issued_GC_Flash_Program_Transaction
     + Issued_Mapping_Flash_Program_Transaction)
    * 1000 / Issued_UserIO_Flash_Program_Transaction
)
```

The mapping term is 0 in both runs here (`Ideal_Mapping_Table=true` in the
base fixture), so it does not move either number in this configuration —
it is included because the formula must stay correct in general.

![GC movement, WAF, and per-stream write latency](fdp_comparison.png)
![Per-RUH GC-copy attribution](fdp_ruh_attribution.png)

### Shared placement wins on both WAF and latency here, consistently across seeds

**Shared placement shows both lower WAF and lower write latency than
distinct RUH** in the committed run: WAF 1.177 vs. 1.192, and both
streams faster under shared (hot 14,906.2 vs. 16,543.2 µs; cold 13,793.1
vs. 15,794.2 µs). This is the opposite of the directionally-expected
result — separating the frequently-overwritten hot stream from the
cold stream's mostly-fresh writes would be expected to reduce GC page
movement by keeping live cold pages out of hot-stream GC victim blocks —
and it is checked across two additional seed pairs (same 8,000/8,000
split, otherwise identical) to see whether it holds:

| Seeds (hot, cold) | Shared WAF | Distinct WAF | Distinct − Shared |
|---|---:|---:|---:|
| 6533, 9001 (committed) | 1.177 | 1.192 | +0.015 |
| 1, 42 | 1.167 | 1.174 | +0.007 |
| 12345, 98765 | 1.144 | 1.171 | +0.027 |

Distinct RUH shows the higher WAF in all three seed pairs, and distinct
is also the slower side on write latency at all three (not tabulated
above; same sign as the committed pair in every case checked). No seed
or configuration search was performed to find this result — these are
the same three seed pairs an earlier check against a pre-write-staging-fix
binary used, where the direction flipped at (1, 42); against the current
binary all three now agree. The write-staging admission and determinism
fixes made since that earlier check change exactly how transactions are
scheduled and staged, which is consistent with a previously seed-sensitive
effect settling into a consistent direction — but this document does not
claim to have identified the precise causal mechanism linking the two;
it reports what both checks measured, against their respective binaries.

**This example does not conclude distinct RUH placement never helps** —
only that, in this specific geometry, request pattern, and queue depth,
with the current reference binary, shared placement measurably does
better on both axes checked, consistently across every seed pair tested
so far. FDP's per-(reclaim group, handle) write-frontier bookkeeping is
itself per-handle state; splitting one device-write-frontier structure
into two has its own bookkeeping and GC-victim-selection interaction that,
at this scale, does not pay for itself against a single shared frontier —
offered as the plausible mechanism, not an established causal proof.

### Per-RUH counters: explanatory, not proof of isolation

`GC_Copies_RUH_10` — handle 10, the FTL's internal default handle, which
neither stream declares — shows nonzero copies in **both** runs (425
shared, 471 distinct), confirming the per-handle GC-attribution counters
are not a strict partition of GC activity by the two streams' declared
handles alone; some copies land under the internal default rather than
either declared RUH. This is explanatory evidence for *why* GC movement
differs (handle 1 absorbs far more copies under shared placement — 988
vs. 450 under distinct, with handle 2 picking up the 612 that moved to
the cold stream's own RUH under distinct placement) — not proof that FDP
gives the two streams strict placement isolation from each other or from
internal device bookkeeping.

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
`_regenerated/results.csv` to plot your own run.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- `Seed=6533` (hot), `Seed=9001` (cold), identical between the shared and
  distinct runs; additional seed pairs used for the robustness check
  above are listed in that table.
- Simulation results only; no hardware measurement involved.

## Modeling assumptions and limitations

- No claim of security or data isolation between RUHs is made — FDP's
  separation here is a GC-attribution and page-placement property,
  observed through counters, not a verified access-control boundary.
- The WAF/latency direction reported above is consistent across the
  three seed pairs tested here but is not proven to hold for every seed,
  geometry, or request pattern; it is a measured result for this
  configuration against the current reference binary, not a general
  claim about FDP placement policy.
- Geometry (128 blocks/plane, 2-plane single-die device) was chosen to
  make GC reachable within a modest request count on this test machine;
  the magnitude of the effect is not claimed to generalize to a larger,
  production-scale device.
- The multi-stream preconditioning limitation documented above blocks any
  version of this example that starts from a non-zero preconditioned
  occupancy; this example's entire GC pressure comes from write volume on
  an initially empty device instead.
