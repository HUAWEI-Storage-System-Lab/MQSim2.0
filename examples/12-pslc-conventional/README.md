# Example 12: Conventional pSLC Caching and Fold-Back

## Research question and mechanism

This example studies pseudo-SLC (pSLC) caching, inspired by Figure 5(a) of
"In-place Switch: Reprogramming based SLC Cache Design for Hybrid 3D SSDs"
(Yang et al., IEEE NAS 2024). That figure motivates the paper's own
contribution by showing how a *conventional* SLC-cache design behaves
under sustained write pressure. This example reproduces that conventional
baseline's qualitative mechanism using MQSim's real pSLC implementation.

**This example does not implement, and does not claim to reproduce, the
paper's own contribution.** IPS's actual mechanism reprograms SLC-mode
cells into TLC mode *in place*, avoiding the data-movement step that
conventional designs need. MQSim has no such mechanism; what it models is
exactly the conventional design IPS contrasts itself against.

Flash memory that stores multiple bits per cell (TLC, QLC) is cheaper per
gigabyte than single-bit-per-cell (SLC) flash, but also slower to program
and less durable. A common design compromise lets the same physical NAND
operate in either mode: a block can be temporarily programmed in SLC mode
(fast and durable) and later reprogrammed in native TLC/QLC mode (slower
but denser). A drive built this way reserves some of its blocks as a
pseudo-SLC (pSLC) pool and routes incoming writes there first. That speed
is temporary by construction: the pSLC pool is small relative to the
drive's full capacity, and its data still has to end up in native-density
storage eventually. Once the pool fills, the drive has two options for an
incoming write: send it to native capacity directly (bypass), or first
reclaim space in the pool by moving ("folding back") some of its
already-written pages into native storage, then erasing the freed pSLC
blocks for reuse. MQSim's pSLC feature models exactly this: a fixed-size
pSLC pool, write admission into it while space remains, and fold-back
once it doesn't.

Figure 5(a) asks what fraction of a workload's writes a conventional
SLC-cache design can actually absorb into its cache once writes keep
coming, and how much of the resulting traffic becomes fold-back overhead
rather than useful host data. The paper studies this across eleven real
block-I/O traces (MSR Cambridge) replayed in a sustained, bursty pattern
that gives the cache no idle time to reclaim space gracefully.

This example cannot replay those specific traces — MQSim does not ship
them, and substituting an unrelated trace while calling it the same
comparison would be misleading. Instead, it varies write volume directly:
a synthetic, uniformly random write workload is run at five increasing
request counts (1,200 through 30,000), each at two random seeds. Write
volume is the variable that drives the same underlying effect the
paper's eleven traces differ by — how much sustained write pressure the
cache sees before it fills and fold-back has to start moving pages back
to native capacity.

| IPS Figure 5(a) category | What it counts | MQSim counter |
|---|---|---|
| SLC Writes | Host writes serviced directly from the SLC cache | `PSLC_Host_Writes` |
| SLC2TLC | Pages migrated out of the cache during reclamation | `Foldback_Pages_Written` |
| TLC Writes | Host writes that bypass the cache, landing directly in native capacity | `PSLC_Native_Bypass_Writes` |

## Experimental setup

Every host write transaction in this workload takes exactly one of two
paths: into the pSLC pool, while the pool still has room, or directly
into native capacity once it doesn't. These two outcomes come from the
same branch of the same decision in the block manager
(`AllocateBlockPagePslcUserWrite` versus `AllocateBlockPageUserWrite` in
`AddressMappingUnitPageLevel.cpp`), so a write is counted as exactly one
of `PSLC_Host_Writes` or `PSLC_Native_Bypass_Writes`, never both or
neither. Fold-back is a separate code path: once the pool's occupancy
crosses its threshold, the GC/wear-leveling unit selects a pSLC block,
reads its still-valid pages, and reprograms them into native capacity,
erasing the pSLC block afterward for reuse. `Foldback_Pages_Written` only
increments once a migrated page's program operation has actually
completed, not when it is issued. `Foldback_Pages_Read` increments at
issuance; the two are equal in every run reported here, meaning no
fold-back copy was left with its read issued but its write never
completing — consistent with MQSim's discrete-event main loop
(`Engine::StartSimulation`, `src/sim/Engine.cpp`) only ending once the
event queue is completely empty. `run_experiment.sh` checks the
read/write equality directly rather than assuming it.

Fold-back's own internal transactions (read, destination write, erase)
reuse the same `Transaction_Source_Type::GC_WL` tag and queueing/dispatch
machinery as conventional GC and wear-leveling. What keeps them
distinguished is the completion handler, which attributes each finished
`GC_WL`-tagged transaction to one of two disjoint sets of counters
depending on the *source block's* own mode: a pSLC block's work goes to
the fold-back counters above, a native block's work goes to
`Total_GC_Executions`/`Total_WL_Executions`. In this example, both of the
latter are `0` in every run — this device configuration's write volumes
and geometry never reach the thresholds that would trigger conventional
block-level GC or wear-leveling. With no conventional GC or WL activity
in this regime, `GC_WL`-tagged physical program transactions have only
one possible source left, so `Issued_GC_Flash_Program_Transaction` equals
`Foldback_Pages_Written` exactly in every row of `results.csv` as a
consequence, not because that counter is itself defined as
fold-back-specific.

## Results and technical interpretation

### Running the example

From a clean checkout, from the repository root:

```
$ ./MQSim -i examples/12-pslc-conventional/ssdconfig.xml -w examples/12-pslc-conventional/workload.xml
```

This single run (6,000 write/read requests, one fixed seed) already shows
all three mechanisms this example is about: 2,974 writes serviced from
the cache, 2 bypassing it directly to native capacity, and 148 fold-back
reclamations moving 1,794 pages out of the cache.

### Reading the sweep results

```
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

![Conventional pSLC/TLC write breakdown and fold-back program-command overhead](pslc_writebreakdown_overhead.png)

The cache's own **occupancy** (`PSLC_Max_Occupancy_Percent`) climbs
quickly and holds essentially flat at 77–80% of the pool from the
6,000-request point onward, for both seeds — consistent with the pool
reaching and holding its fold-back trigger threshold once write pressure
is sustained.

**At every tested write volume, almost every write is served by the pSLC
cache; bypass to native capacity is negligible.** `PSLC_Native_Bypass_
Writes` stays at 0–2 writes across the entire sweep, for both seeds, from
1,200 requests up through 30,000 — `PSLC_Host_Writes` tracks write volume
almost exactly instead (588 → 2,974 → 5,966 → 9,957 → 14,983 for seed
6533; 608 → 3,033 → 6,064 → 10,102 → 15,106 for seed 9001), essentially
49.7–49.9% of total requests at every point (consistent with this
workload's 50% read fraction), for both seeds. Sustained write pressure
in this configuration does not push the device into bypassing the cache
at any volume tested here: fold-back keeps reclaiming pool space fast
enough to keep admitting new writes into the cache instead.

This is a different quantitative shape than an earlier version of this
sweep measured against a previous simulator binary (preserved in
[`reference_campaign/`](reference_campaign/) — see its own
`PROVENANCE.md`), which showed bypass writes overtaking and eventually
dominating cache-routed writes at the larger volumes, with a
seed-dependent crossover point. That shape is no longer what the current
reference binary produces on the same configuration: the write-staging
admission and dispatch-ordering fixes made since that snapshot change how
quickly incoming writes are serviced relative to fold-back's own progress,
and the net effect on this workload is that the cache + fold-back path
now keeps up with sustained pressure well enough that bypass essentially
never triggers in the volume range tested. This document reports the
current measurement as what it is, not retrofitted to match the earlier
shape.

The right-hand panel reports
`Issued_GC_Flash_Program_Transaction / Issued_UserIO_Flash_Program_Transaction`
— an **internal write-overhead ratio** (extra physical NAND program
operations per host-write program transaction), not a conventional
device-level write-amplification factor (WAF): a WAF would include host
writes in its own numerator and would be at least 1.0; this ratio reports
only the overhead term, which is why the values below are under 1.0.
Mapping-table program transactions are zero in every row
(`Issued_Mapping_Flash_Program_Transaction=0` throughout), so they do not
move these numbers. With bypass now negligible, this ratio's denominator
(`Issued_UserIO_Flash_Program_Transaction`) is effectively just
cache-routed host writes, and the ratio **rises** with write volume
rather than falling — 0.60–0.61 at 6,000 requests, climbing to 0.73 at
30,000, for both seeds — consistent with fold-back's own share of total
physical programming approaching a steady-state balance with host-write
volume as the run sustains longer, rather than being diluted by a
separately-growing bypass-write count the way it was in the earlier,
pre-fix measurement.

## Reproduction instructions

```
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

`run_experiment.sh` runs the pSLC parameters, device geometry, five write
volumes, and two seeds described above as ten independent simulations,
about 10–15 seconds total, and writes `_regenerated/results.csv`
(gitignored, disposable) — never the committed `results.csv` above; see
[`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
`plot_results.py` with no argument replots the committed reference; pass
`_regenerated/results.csv` to plot your own run. It fails immediately on
any simulator error, non-empty stderr, a generated/serviced request-count
mismatch, any fold-back work still pending at run end, or an unexpected
conventional-GC or wear-leveling execution. Running the sweep twice in a
row reproduces `results.csv` byte-for-byte: this is a deterministic
simulation with fixed seeds, not a statistical sample to average over.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- Simulation results only; no hardware measurement involved.

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for the
general run/read/units conventions this example follows.

## Modeling assumptions and limitations

This packages the conventional SLC-cache baseline only — it says nothing
about IPS's own in-place reprogramming, which MQSim does not implement
and which this example does not attempt to approximate. The workload is a
synthetic, uniformly random write stream at one fixed device geometry and
pSLC reservation size (10% of capacity), not a replay of the eleven real
MSR Cambridge traces the published figure uses; only the qualitative
write-routing mechanism is compared, never absolute magnitudes or a
specific trace-shaped trajectory. Two random seeds per point are enough
to show the measured trend is not an artifact of one draw, but not enough
to characterize its full distribution. No conventional block-level
garbage collection or wear-leveling occurs anywhere in this sweep, so the
overhead measured here is fold-back-specific, not a general statement
about GC overhead at other configurations.

The bypass-write result above is specific to this geometry, pSLC
reservation size, and write-volume range — it is not claimed to
generalize to a configuration where write pressure outpaces fold-back's
own reclamation rate; such a configuration was not found within the
volumes tested here (up to 30,000 requests at this geometry) but is not
ruled out at a larger scale.

Every number in this example comes from MQSim's simulation. No physical
storage device was measured, and no comparison to a specific commercial
SSD's pSLC implementation, or to IPS's own reported results, is made or
implied.

## References

Xufeng Yang, Jiancong Zheng, Cheng Ji, Congming Gao, "In-place Switch:
Reprogramming based SLC Cache Design for Hybrid 3D SSDs," *IEEE NAS 2024*.
<https://arxiv.org/abs/2409.14360> — see Figure 5(a) and the surrounding
discussion in Section III (Motivation and Problem Statement).

See also [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) and
[`../04-pslc/`](../04-pslc/) for the baseline pSLC configuration
conventions this example builds on.
