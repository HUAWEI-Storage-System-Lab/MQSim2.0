# Example 13: Write Amplification Under a Sequential/Random Write Mix (WARP Figure 4(b-d) Analog)

## Research question and mechanism

This example is inspired by Figure 4(b-d) of the WARP paper (Song et al.,
FAST 2026). It uses MQSim 2.0's multi-producer FDP mechanism to ask the
same question that figure asks of a real device: when two independent
write streams — one sequential, one random — share a drive, how much
does giving the device an explicit hint about which writes belong to
which stream reduce the extra copying garbage collection has to do? This
example contains two related but distinct studies of that question, each
varying a different quantity while holding the other fixed.

A flash block holds many pages, and a page cannot be rewritten in place —
once written, it can only be marked invalid and reclaimed later by
garbage collection, which copies any still-valid pages out of a block
before erasing it. How much copying that takes depends on how the
block's pages age: if everything in a block was written around the same
time by requests with similar lifetimes, the whole block tends to become
invalid together, and little or nothing needs to be copied out of it. If
a block instead contains a mix of long-lived sequential data and
short-lived random overwrites, every reclaimed block in that mix still
has live pages to copy. Two streams with very different write patterns
sharing physical blocks is exactly this problem.

NVMe Flexible Data Placement lets the host attach a reclaim unit handle
(RUH) to each write, telling the device which physical group of blocks
that write's data belongs with. If the sequential stream and the random
stream are given different handles, the device keeps their writes in
separate blocks: a block being reclaimed holds only one stream's data, so
it tends to be either entirely valid or entirely invalid, and garbage
collection has far less to copy. Without any hint, a device still has to
put writes somewhere, and in MQSim this means every unhinted write
resolves to one internal default handle — the two streams end up sharing
physical blocks exactly as if no placement information existed at all.
The paper's own Figure 4 reports this directly: under a two-stream setup,
"NoFDP yields ~1.1 WAF due to misaligned progress... FDP eliminates this
interference, holding WAF near 1.0. Without FDP, WAF rises steeply,
exceeding 2.3 even at a 90:10 split and peaking at 2.4 under 50:50. In
contrast, FDP sustains near-ideal WAF across all mixes" (§3.2).

This example uses MQSim's multi-producer generator
(`IOFlowMultiProducerSynthetic`), which represents multiple independent
write streams inside a single physical device stream rather than one
generator stream each — necessary because MQSim gives each generator
object its own physical partition of the device independently of any FDP
placement handle, which would otherwise separate the two streams by
construction before FDP ever entered the picture.

## Experimental setup

### Logical address ranges vs. physical reclaim units

The sequential and random producers in both studies below are given
disjoint, non-overlapping ranges of logical block addresses — matching
the paper's own two-stream methodology, which tests physical placement
interference, not an address-aliasing effect. What changes between the
FDP and NoFDP conditions is which physical reclaim-unit management domain
each producer's writes are filed under: two producers given the *same*
handle (or no hint, which resolves to the same default handle) end up
filed under the same domain and genuinely share physical blocks; two
producers given *different* handles end up filed under different domains
and never do — regardless of how disjoint or overlapping their logical
addresses are. Logical address separation and physical placement
separation are independent knobs in this model.

### Confirming the mechanism before trusting any measurement

Two kinds of evidence confirm placement handles actually produce
physically separated blocks, not just differently labeled requests:

- Two unit tests, `test_fdp_multi_producer_placement` and
  `test_fdp_multi_producer_placement_configs`, drive real write
  transactions through the real dispatch path and inspect the block
  manager's own private write-frontier state directly, confirming that
  two producers sharing a handle land in the same physical block, and two
  producers on different handles land in distinct ones. See
  `PROVENANCE.md` for how to run them.
- Both studies' own run-matrix scripts read MQSim's per-handle count of
  garbage-collected page copies directly out of the result document for
  every run, and refuse to write a result row unless that count confirms
  the expected physical separation: every FDP run's copies must land only
  under its own two producers' handles, and every NoFDP run's copies must
  land entirely under the device's one default handle. A run that shows
  anything else aborts the whole script.

### Two studies, two different questions

Both studies use the same two-producer mechanism, the same device
geometry, and the same FDP/NoFDP conditions. They differ in which
variable is swept and which is held fixed:

| | Logical-capacity share (each producer's own region size) | Host-written-byte share (requests each producer contributes) |
|---|---|---|
| **Capacity-proportion study (primary)** | **Swept**: 90:10, 50:50, 10:90 | Held fixed: 50:50, always |
| **Write-volume-mix study (supplementary)** | Held fixed: 50:50, always | **Swept**: 90:10, 50:50, 10:90 |

The paper's own Figure 4(b-d) caption names its swept quantity "capacity
proportion" — a share of device address space, not of write traffic —
which the capacity-proportion study implements directly. The
write-volume-mix study sweeps a different axis (write-volume share at a
fixed, equal capacity split); it remains valid for the question it
actually asks, but is not an implementation of the paper's "capacity
proportion" axis, and the two results should not be read as
interchangeable. A widening WAF gap under one sweep is not evidence about
what the other sweep would show.

**The capacity-proportion study (primary).** Each producer's logical
region is a share of a fixed combined footprint (408 of the device's
1,024 pages; the remaining 60% is left untouched, see "Accounting
safeguards" below):

| Capacity proportion (seq:random) | Sequential pages | Random pages |
|---|---:|---:|
| 90:10 | 367 | 41 |
| 50:50 | 204 | 204 |
| 10:90 | 41 | 367 |

At every configuration, the two producers write the same *total* number
of requests, split 50:50 between them, so the only thing changing between
configurations is each producer's share of physical address space, not
how much each one writes.

**The write-volume-mix study (supplementary).** Each producer's logical
region is the same fixed size at every configuration (204 pages each).
What varies is each producer's share of the total requests: 90:10, 50:50,
or 10:90 sequential:random. Since every request here is exactly one
fixed-size page, a request-count share is the same thing as a
host-written-byte share.

### The FDP and NoFDP conditions

**NoFDP**: both producers write without any placement hint. MQSim
resolves every unhinted write to its one internal default reclaim-unit
handle — the simulator's own documented behavior, not a claim that it
reproduces every aspect of a specific real, physically FDP-disabled
commercial SSD.

**FDP**: the sequential producer is given one placement handle, the
random producer a different one, both in the same, single reclaim group.

Nothing else changes between the two conditions within either study: same
geometry, same proportion, same total write volume, same seeds, same
garbage-collection policy.

### Accounting safeguards

Both studies check, at every run, that `Issued_UserIO_Flash_Program_Transaction`
equals the exact number of requests submitted — guarding against a device
given too little spare logical address space, where host-level request
completion could outrun the device's own physical write progress. Both
studies' combined producer footprint (408 of 1,024 pages, 60% left
untouched) was sized to avoid this, and the capacity-proportion study's
smallest possible region (41 pages, under 4% of the device) was verified
in isolation at both the smallest and largest tested write volumes and
both placement conditions before any of its 72 full-campaign runs were
committed.

The simulated device is a single 128-block plane (1,024 pages total,
16KiB pages); six cumulative-write checkpoints build the "written data
volume" axis, from 1x to 12x the device's own raw capacity — narrower
than the paper's own `x0...x15`, chosen because it already shows the WAF
curves clearly separating. Two independent seed pairs are run at every
point to show the direction of each result is not an artifact of one
draw (shown as a shaded range in each figure, not a statistical
confidence interval).

## Results and technical interpretation

### The quick demonstration

```
$ ./MQSim -i examples/13-warp-fig4/ssdconfig.xml -w examples/13-warp-fig4/workload.xml
```

This runs the capacity-proportion study's FDP condition at a 90:10 split
(sequential region 367 pages, random region 41 pages), 8,192 total
requests split 50:50 between the two producers. It completes in a couple
of seconds and shows, directly in the result document, what "Confirming
the mechanism" above describes: of 76 garbage-collected page copies, 28
are attributed to the sequential producer's own handle and 48 to the
random producer's — two separate physical domains, never mixed, even
though the random producer's region here is less than a ninth the size
of the sequential producer's.

### Reading the capacity-proportion figure and results

![Write amplification vs. capacity proportion, at 12x written volume, with per-handle GC attribution](waf_vs_capacity_proportion.png)

At the smallest tested write volume (1x device capacity), FDP and NoFDP
are close together at every proportion. By the largest tested volume
(12x), a clear, consistently-signed gap has opened at every proportion:

| Capacity proportion (seq:random) | FDP WAF at 12x | NoFDP WAF at 12x | Gap |
|---|---|---|---|
| 90:10 | 1.009 | 1.438 | 0.429 |
| 50:50 | 1.097 | 1.138 | 0.041 |
| 10:90 | 1.223 | 1.414 | 0.191 |

**"Gap" here is the absolute difference, NoFDP WAF − FDP WAF** — not the
relative improvement (NoFDP / FDP − 1) used in "Comparing against the
paper's own Figure 4(b-d) extrema" below; the two are different
quantities.

The gap is largest at 90:10 (random squeezed into the smallest, 41-page
region) and smallest at 50:50, which is the opposite pattern from what
the write-volume-mix study below shows, and for a different mechanistic
reason: here, every configuration writes the same *amount* of random
traffic (50:50 by request count), but at 90:10 that traffic lands in a
region a ninth the size of the sequential producer's. Concentrated into
such a small space, the random stream's data turns over far more rapidly
than the sequential stream's; under NoFDP, that rapid churn is commingled
with the calmer sequential data throughout shared blocks, dragging WAF up
substantially, while under FDP the random stream's churn stays confined
to its own small set of blocks and never touches the sequential
producer's much calmer ones. At 10:90, the same effect runs in reverse
(sequential squeezed into the smaller region), but the resulting gap is
smaller — sequential writes invalidate the region they occupy in address
order rather than scattering invalidations throughout it, which is
inherently less damaging to co-located data than concentrated random
churn is. The per-handle GC attribution (the figure's fourth panel)
confirms this is a real placement effect: every NoFDP run's copies land
entirely under the device's one shared handle, and every FDP run's
copies split between its two producers' own handles.

### Reading the write-volume-mix figure and results (supplementary)

![Write amplification vs. written-volume mix, at 12x written volume, with per-handle GC attribution](waf_vs_written_volume_writemix.png)

At fixed, equal 204-page regions for both producers, varying each one's
share of write *volume* instead of capacity produces a different
pattern:

| Write-volume-mix proportion (seq:random) | FDP WAF at 12x | NoFDP WAF at 12x | Gap |
|---|---|---|---|
| 90:10 | 1.034 | 1.094 | 0.060 |
| 50:50 | 1.097 | 1.138 | 0.041 |
| 10:90 | 1.115 | 1.386 | 0.270 |

**"Gap" here is likewise the absolute difference, NoFDP WAF − FDP WAF.**

Here the gap grows as random writes come to dominate the traffic mix,
because more of the (equally-sized) shared region is being churned by
random overwrites rather than filled once by sequential ones. This is a
different independent variable from the capacity-proportion study above,
and produces a different-shaped result for a different reason.

As an internal consistency check, not independent evidence: the
capacity-proportion study's 50:50 configuration and the write-volume-mix
study's 50:50 configuration are the literal same simulator input (equal
204-page regions, equal 50:50 request split), and their result rows match
exactly for this reason, not by coincidence (both report FDP=1.097,
NoFDP=1.138 at 12x).

### Comparing against the paper's own Figure 4(b-d) extrema

Figure 4's own caption identifies panels (b)-(d) as "Mix of sequential and
random write streams changing capacity proportion" — confirming the
**capacity-proportion study** above is the one whose swept axis actually
matches the paper's; the write-volume-mix study is a different,
MQSim-original question and is not compared against the paper here.

The paper's own prose (§3.2) reports, for this panel: NoFDP WAF
"exceeding 2.3 even at a 90:10 split and peaking at 2.4 under 50:50,"
rising further as "randomness dominates (10:90)"; FDP "sustains
near-ideal WAF across all mixes." The paper's own published text does not
give a full numeric table for this panel — only these prose-reported
values — so the comparison below is to the precision the paper's own
text actually supports.

| Quantity | Paper (Figure 4(b-d), prose-reported) | MQSim capacity-proportion study (this example) |
|---|---|---|
| Max NoFDP WAF | ≥2.4 ("peaking... under 50:50"; exact 10:90 value not given) | 1.438 (at 90:10) |
| Max FDP WAF | ~1.0 ("near-ideal... across all mixes") | 1.223 (at 10:90) |
| Max absolute WAF difference (NoFDP − FDP) | ≳1.4 (the paper's own 50:50 point, 2.4 − ~1.0) | 0.429 (at 90:10) |
| Max relative improvement (NoFDP / FDP − 1) | ≳140% (2.4 / ~1.0, at 50:50) | 42.5% (1.438 / 1.009 − 1, at 90:10) |

**Confirmed disagreements, reported rather than resolved:**

1. **Absolute magnitude.** MQSim's own maximum NoFDP WAF (1.438) is well
   under a third of the paper's reported maximum (≥2.4), and MQSim's FDP
   WAF does not stay as close to 1.0 as the paper's "near-ideal across all
   mixes" describes — it reaches 1.223 at 10:90, a measurable climb, not a
   flat near-1.0 line.
2. **Shape across splits — the 50:50-vs-extremes discrepancy.** The
   paper's text describes NoFDP WAF *rising* from 90:10 (>2.3) to 50:50
   (2.4, its own stated peak) and higher still at 10:90. MQSim's
   capacity-proportion study measures close to the opposite shape: NoFDP
   WAF is *lowest* at 50:50 (1.138) and *highest* at both unequal splits,
   90:10 (1.438) and 10:90 (1.414) — a dip at the even split, not a peak
   there. The mechanism explained above for MQSim's own result
   (concentrating a stream into the smaller of two very unequally sized
   regions drives up churn density specifically in that small region)
   does not predict the paper's reported middle-peak shape, and this
   discrepancy is reported here, not resolved.
3. **Relative improvement.** Even granting the one point of qualitative
   agreement — FDP reduces WAF versus NoFDP at every split tested, in
   both the paper and this simulation — the *degree* of improvement
   disagrees substantially: this simulation's best case is roughly 42.5%
   relative improvement, against the paper's prose implying at least
   ~140% at its own 50:50 point.

**Plausible methodological differences** (candidate explanations, not
confirmed root causes): the paper measures a 7.68TB commercial device
against real GC/wear-leveling firmware whose OP ratio, RU size, and
victim-selection policy are all opaque and vendor-specific (see "Where
MQSim's behavior differs" below); this example's device is a single
1,024-page plane with MQSim's own randomized-greedy GC and a
comparatively large, fixed reservation (33 of 1,024 pages) tested only up
to 12x written volume, versus the paper's own wider axis on a far larger
device. Neither scale difference is expected to reproduce a
multi-terabyte commercial drive's absolute WAF magnitudes. Separately,
the paper's own text does not state which stream — sequential or random
— the "90" in "90:10" refers to for this panel; if its convention differs
from this example's own explicitly declared `seq:random` labeling, part
of the shape disagreement could be an artifact of comparing
differently-labeled splits rather than a genuine mechanism mismatch —
this cannot be resolved from the paper's own published text alone.

### Where MQSim's behavior differs from the paper's commercial hardware

- **Scale.** The simulated device here is 16MiB; the paper's own
  written-volume axis spans up to roughly 15x a 7.68TB device.
- **GC policy.** This device uses MQSim's randomized-greedy GC victim
  selection; the paper's own device manages garbage collection entirely
  internally, with policy details the paper itself describes as opaque.
- **Request size.** The paper's own text does not state the exact
  per-request I/O size used for panels (b)-(d) specifically; both studies
  here use one fixed, page-sized request.
- **Scheduling.** The paper does not fully specify how it schedules the
  two streams relative to each other. Both studies here use MQSim's
  closed-loop `QUEUE_DEPTH` generator (each producer's next request
  issues only once its previous one completes).
- **"NoFDP" is a simulator modeling choice, not a measurement of a real
  device with FDP turned off.** MQSim resolves every unhinted write to
  one internal default handle; a real device's own behavior when a host
  sends no placement hints is proprietary and could differ.

## Reproduction instructions

```
$ ./run_experiment.sh /path/to/MQSim        # primary: capacity-proportion study
$ python3 plot_results.py _regenerated/results.csv

$ ./run_experiment_writemix.sh /path/to/MQSim   # supplementary: write-volume-mix study
$ python3 plot_results_writemix.py _regenerated/results_writemix.csv
```

Both scripts write their fresh output (and its own companion
`ruh_attribution*.csv`) to `_regenerated/` (gitignored, disposable), never
to the committed files above — see
[`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
Each `plot_results*.py` with no argument replots its committed reference;
pass the `_regenerated/` path to plot the run you just produced.

Each campaign is 3 proportions × 2 placement conditions × 6 write-volume
checkpoints × 2 seed pairs — 72 runs, about 150 seconds total — and is its
own complete study. Each writes its own pair of CSV files (`results.csv` /
`ruh_attribution.csv` for the capacity-proportion study,
`results_writemix.csv` / `ruh_attribution_writemix.csv` for the
write-volume-mix study), failing immediately, with every partial result
discarded, if any run errors, writes to stderr, under- or over-counts a
request, shows GC-copy attribution inconsistent with its own placement
condition, or (capacity-proportion study only) shows no GC activity at
all. Running either campaign twice reproduces its own CSV files exactly,
byte for byte.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- Simulation results only; no hardware measurement involved.

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for the
general run/read/units conventions this example follows, and
[`../05-fdp/`](../05-fdp/) for the baseline FDP configuration conventions
(`NVMeFDPEnabled`, `FDPPlacementHandle`, `FDPReclaimGroupIdentifier`,
shared-vs-distinct RUH assignment) this example extends. `PROVENANCE.md`
records exact binary hashes and how to re-run the supporting unit tests.

## Modeling assumptions and limitations

Both studies here are toy-scale simulations of one synthetic two-stream
workload, not a survey of real traffic and not hardware validation. Two
seeds per point show the direction of each result is not a single draw's
artifact, but are not enough to characterize a full distribution. The
written-volume range tested (up to 12x device capacity) is narrower than
the paper's own, for the practical reasons given in "Accounting
safeguards" above. Every number here comes from MQSim's own simulation;
no physical device was measured.

## References

Inho Song, Shoaib Asif Qazi, Javier González, Matias Bjørling, Sam H. Noh,
Huaicheng Li, "Characterizing and Emulating FDP SSDs with WARP," *24th
USENIX Conference on File and Storage Technologies (FAST 2026)*, Feb 24-26
2026, Santa Clara, CA. <https://www.usenix.org/system/files/fast26-song.pdf>
— see Figure 4(b-d) and the "Two-streams" discussion in §3.2.
