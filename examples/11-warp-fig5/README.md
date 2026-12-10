# Example 11: FDP Placement Under Invalidation Stress (WARP Figure 5 Analog)

## Research question and mechanism

This example is inspired by Figure 5 of the WARP paper (Song et al., FAST
2026), which reports a **negative result**: under a uniform-random
invalidation pattern, the paper finds FDP's placement benefit largely
collapses, with FDP, a partially-collapsed handle assignment, and no
placement hints at all converging toward similar, elevated write
amplification on both devices it tested. This example first reproduces
that same qualitative finding in simulation, using MQSim's own native FDP
mechanism under the same style of adversarial, uniform-random
invalidation — FDP's measured advantage here is genuinely small
throughout, not a success story. A second, broader campaign (MQSim's own,
not a reproduction of anything in the paper) then asks a related but
distinct question the paper's Figure 5 does not itself address: at a
fixed written-volume ratio, does this already-small advantage change as
the device's own total capacity grows relative to a fixed physical
reservation? This is a simulation study inspired by a research question,
not a hardware reproduction — no quantitative correspondence to any
commercial SSD is claimed.

An SSD's flash translation layer writes data wherever it has free space,
and later reclaims that space with garbage collection: when a block being
reclaimed still holds some valid data, that data has to be copied
elsewhere before the block can be erased and reused. The amount of this
extra copying, relative to the data the host actually asked to write, is
the write amplification factor (WAF). How much copying GC has to do
depends heavily on how data with different lifetimes ends up arranged on
the device — NVMe FDP lets the host tell the device, at write time, which
data belongs to which logical group (a "reclaim unit handle," or RUH) by
attaching a placement hint to each write, so blocks with similar
lifetimes tend to become uniformly dead together, reducing what GC has to
copy.

WARP's Figure 5 asks how much of FDP's placement benefit survives when
the overwrite stream is replaced by worst-case uniform-random
invalidation, as written data volume climbs relative to each device's own
capacity. **The paper does not vary device capacity in this figure** — it
reports two real, fixed-capacity commercial devices (7.68TB and 3.84TB),
each swept over written volume from 0x to 4x its own capacity. The
paper's own finding: on its first tested device, FDP, MixedFDP (a
partially-collapsed handle assignment), and NoFDP all rise together under
uniform-random invalidation, reaching roughly 2.6–2.9 by 4x written
volume, with FDP offering only marginal improvement; on its second device
the effect is more severe, with WAF climbing to 4.5 despite FDP — a
negative/null result for RUH separation under this adversarial condition,
at fixed device capacity.

This example's quick demonstration reproduces that same qualitative
comparison — FDP, MixedFDP, and NoFDP under uniform-random invalidation —
using MQSim's own native FDP mechanism at one fixed, small device
geometry, swept over written volume exactly as the paper's own figure is.
The larger reference campaign then asks a question Figure 5 does not
itself test: holding the written-volume ratio fixed, does this same
small advantage change as the device's own total capacity grows relative
to a fixed physical reservation? That capacity axis is this example's own
addition, not a reproduction of anything in WARP's own Figure 5.

## Experimental setup

### The workload and the three placement conditions

The workload has three concurrent sources of writes to the same device:

- **SEQ** fills a region of the device sequentially, once, bringing the
  device to a fixed starting occupancy (25% of capacity in this example).
- **INV** then issues uniform-random overwrites back into that same
  region — these are the invalidating writes, turning SEQ's data into
  garbage a page at a time.
- **RND** simultaneously issues uniform-random writes into a separate
  region, standing in for ordinary unrelated write traffic.

The ratio of how much INV+RND have written so far to the device's raw
capacity is called `r_HMW` in this example (and in WARP's own figure); it
is the x-axis of every plot here.

Three conditions differ only in which RUH each producer's writes carry —
everything else (GC policy, write-admission policy, physical reservation)
is identical across all three:

| Condition | SEQ's handle | INV's handle | RND's handle |
|---|---|---|---|
| **WARP-NoFDP** | none | none | none |
| **MixedFDP** | 1 | 1 (shared with SEQ) | 2 |
| **FDP** | 1 | 2 | 3 (fully separated) |

**WARP-NoFDP is not the same thing as "FDP disabled."** FDP is enabled at
the device in all three conditions; in WARP-NoFDP, every write simply
carries no placement hint, and MQSim resolves each of those unhinted
writes internally to the device's own default reclaim-unit handle. This
is a modeling assumption this simulator makes for "no useful placement
information was given," not a measurement of how any particular real
FDP-capable SSD's firmware behaves when a host chooses not to supply
hints.

### What MQSim models here

Giving SEQ and INV the same handle in MixedFDP, and giving every producer
its own handle in FDP, means the device's block manager keeps each
handle's writes in a distinct set of physical blocks. When one of those
blocks is later selected for garbage collection, MQSim records which
reclaim-unit handle it belonged to, so the resulting GC page-copy counts
are attributable back to the handle that caused them. The quick
demonstration below reads that per-handle attribution directly out of
MQSim's own result document — as direct evidence that the three
conditions produce physically different block layouts, not just
different configuration labels.

## Results and technical interpretation

### The quick demonstration

This runs the real multi-producer FDP mechanism at the smallest geometry
tested (128 blocks/plane) for all three placement conditions, at two
overwrite multiples (`M=1` and `M=6`). `run_experiment.sh` fails
immediately on any simulator error, non-empty stderr, an accounting
mismatch (every producer's generated and serviced request counts must
match exactly, and the device must end the run fully quiesced), or a
written-volume fraction that doesn't match what was configured. It writes
`results.csv` (WAF and accounting per condition and `M`) and
`ruh_attribution.csv` (GC page copies attributed to each reclaim-unit
handle); `plot_results.py` draws `quick_demo.png` from both.

![Quick demonstration: WAF and per-handle GC attribution at M=1 and M=6](quick_demo.png)

At `M=1`, all three conditions measure essentially the same WAF
(1.033–1.039) — at this low a write volume, the device hasn't yet
accumulated enough invalidation for placement to matter much. By `M=6`, a
clear separation has opened up: WARP-NoFDP reaches WAF 1.771, MixedFDP
1.736, and full FDP separation 1.721 — the same ordering (NoFDP highest,
full separation lowest) as the historical 128-block reference curve
below, though not numerically identical to it: that curve was produced
by an earlier simulator binary (see "The full reference campaign"
below), and this quick demonstration runs against the current reference
binary.

The right-hand panel is the direct evidence that this separation comes
from real physical placement, not just a label in a config file: at
`M=6`, every GC page copy in the WARP-NoFDP run is attributed to a single
handle (RUH 10, the device's own default, 2,567 copies), because every
write was unhinted and resolved to the same place internally. In
MixedFDP, copies split between RUH 1 (1,284, where SEQ and INV's data
both live) and RUH 2 (1,165, RND's own data). In FDP, they split three
ways (RUH 1: 147, RUH 2: 1,119, RUH 3: 1,134), one handle per producer.
This is exactly the placement behavior the three conditions are supposed
to produce, confirmed from the simulator's own internal accounting.

This quick run is a single-seed, two-point sample, meant to demonstrate
the mechanism quickly and correctly — it is not the statistically
replicated result. For that, see the next section.

### The full reference campaign (historical results)

[`reference_campaign/`](reference_campaign/) contains the full,
statistically replicated WARP Figure 5 analog, produced from a much
larger campaign than the quick demo above runs (see
`reference_campaign/PROVENANCE.md` for exactly what each file is and its
hash). **These are historical results, not something this example's own
`run_experiment.sh` reproduces or this repository's test tooling
re-verifies on every change**: they were produced by an earlier simulator
binary (`d2f60661ef5159d5bc9f79415dad1227326fa3ad26223afeda9087703e832556`,
see `PROVENANCE.md`), not the current reference binary used elsewhere in
this repository, and no new simulation is run to produce this directory's
files — they are an unmodified copy of that past campaign's own output.
Only the quick demonstration above is independently reproducible from
this repository's current reference binary.

![WAF vs. written volume at 128 and 256 blocks/plane, and the 512-block paired-difference panel](reference_campaign/warp_figure5_analog_compact.png)

- **Panels A and B** show the complete WAF-vs-`r_HMW` curve at 128 and
  256 blocks/plane. The curve is drawn through a single reference-seed
  run at eleven `r_HMW` values (open markers); at four of those values,
  an independent four-seed replicate is overlaid (filled markers, with a
  95% confidence interval for the mean WAF of that condition alone — not
  a difference between conditions). Panels A and B intentionally use
  different y-axis ranges, since 128 and 256 blocks reach very different
  absolute WAF scales.
- **Panel C** covers 512 blocks/plane, where the placement advantage has
  become small enough that twelve matched seeds were run at two `r_HMW`
  values specifically to tell whether it is still there at all. Each of
  the twelve points is the WAF difference between two conditions *for the
  same seed*, so this panel's confidence interval is a paired-difference
  interval, not the same kind of interval as panels A and B.
- [`reference_campaign/supplementary_512block.png`](reference_campaign/supplementary_512block.png)
  shows those same four 512-block measurement points on their own,
  without the connecting lines panels A/B use, since there is no full
  eleven-point curve at this geometry.
- `reference_campaign/plotted_data.json` is the exact numeric data behind
  every point in both figures, and
  `reference_campaign/supplementary_512block_table.csv` tabulates the
  512-block panel's own values.

The headline result: the placement advantage is clearly visible at 128
blocks/plane (full FDP separation reduces WAF by roughly 5% relative to
no hints at all), drops to roughly 0.4–0.6% at 256 blocks, and becomes a
small (0.17–0.21%), seed-dependent effect at 512 blocks whose sign is no
longer the same for every seed tested — a minority of the twelve matched
seeds (2 of 12 at the higher `r_HMW` endpoint, 4 of 12 at the lower one)
actually show the no-hint condition outperforming full separation. **This
capacity sweep is MQSim's own addition, not a reproduction of WARP's
Figure 5** — the paper does not vary device capacity in that figure at
all. The connection to the paper is thematic, not a shared axis: both
studies find FDP's RUH-separation benefit is small and fragile under
adversarial uniform-random invalidation — the paper shows it collapsing
as written volume grows at fixed capacity; this campaign shows the same
already-small benefit shrinking further, and eventually losing a
consistent sign across seeds, as a fixed physical reservation becomes a
smaller share of a growing device. Neither result should be read as
evidence about the other's untested axis. A fixed 33-block-per-plane
reservation used throughout becomes a steadily smaller fraction of total
capacity as the geometry grows (25.8% at 128 blocks, 12.9% at 256, 6.45%
at 512) — a plausible contributor to the shrinking effect measured here,
though this study does not isolate how much of it that reservation alone
explains.

## Reproduction instructions

The quick demonstration above is fully self-contained and reproduces
`results.csv`, `ruh_attribution.csv`, and `quick_demo.png` from scratch in
a few seconds:

```
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

`run_experiment.sh` writes its fresh output to `_regenerated/results.csv`
and `_regenerated/ruh_attribution.csv` (gitignored, disposable), never to
the committed files above — see
[`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
`plot_results.py` with no argument replots the committed reference; pass
`_regenerated/results.csv` to plot your own run. This is a deterministic
simulation with fixed seeds, so rerunning reproduces both CSVs exactly.

The figures in `reference_campaign/` were produced by a larger campaign
that this example does not duplicate here, since the full campaign's raw
per-run data runs to tens of megabytes across several seeds and
geometries. This example is deliberately self-contained so it does not
depend on that larger campaign's raw data being present; see
`reference_campaign/PROVENANCE.md` for exactly what is and is not
included here, and each file's SHA-256.

- `./MQSim` SHA-256 (quick demonstration only): `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- Simulation results only; no hardware measurement involved.

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how
a result is produced, units, and the seed/repeatability conventions every
example here follows.

## Modeling assumptions and limitations

This is a toy-scale simulation study (128–512 blocks/plane), not a
representative multi-terabyte device, and it tests exactly one synthetic
invalidation pattern, not a survey of real workloads. No steady-state WAF
is reached or claimed at any measured point — every point is its own
independent run from an empty device to its own target write volume.
WARP-NoFDP's single default-handle behavior is this simulator's own
modeling choice for what happens when no placement hint is given, not a
verified property of any real SSD's firmware. The 512-block result is
itself a limitation worth restating: at that geometry the placement
effect is small enough, and inconsistent enough across seeds, that this
study cannot claim an unambiguous advantage for any one condition there —
only that one exists clearly at the smallest geometry tested and shrinks
as geometry grows.

The quick demonstration (current reference binary) and the historical
reference campaign (an earlier binary, see "The full reference campaign"
above) agree in direction but not in exact magnitude; they are not
claimed to be numerically interchangeable.

Every number in this example, in both the quick demonstration and the
full reference campaign, comes from MQSim's simulation. No physical
storage device was measured, and no comparison to a specific commercial
SSD's FDP implementation is made or implied.

## References

Inho Song, Shoaib Asif Qazi, Javier González, Matias Bjørling, Sam H. Noh,
Huaicheng Li, "Characterizing and Emulating FDP SSDs with WARP," *24th
USENIX Conference on File and Storage Technologies (FAST 2026)*, Feb 24-26
2026, Santa Clara, CA. <https://www.usenix.org/system/files/fast26-song.pdf>
— see Figure 5 and the surrounding "Three-stream with overwrites" /
"worst-case stress" discussion in §3.2.

See also [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) and
[`../05-fdp/`](../05-fdp/) for the baseline FDP configuration conventions
this example builds on.
